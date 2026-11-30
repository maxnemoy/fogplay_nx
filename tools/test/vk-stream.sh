#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.."
output="$(mktemp -d /tmp/fog-vk-stream-XXXXXX)"
rejection_pid=""
trap 'if [[ -n "$rejection_pid" ]]; then kill "$rejection_pid" 2>/dev/null || true; fi; rm -rf -- "$output"' EXIT
flags=(-std=c++17 -Wall -Wextra -Werror -pthread -Isrc -Ithird_party)
g++ "${flags[@]}" tests/vk_stream_protocol_tests.cpp -o "$output/protocol"
"$output/protocol"
g++ "${flags[@]}" tests/vk_tls_diagnostics_tests.cpp -o "$output/tls-diagnostics"
"$output/tls-diagnostics"
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$output/key.pem" -out "$output/cert.pem" \
    -days 1 -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost' >/dev/null 2>&1
flags+=(-DVK_STREAM_TESTING -DRTC_ENABLE_MEDIA=1 -DRTC_ENABLE_WEBSOCKET=1 -Ithird_party/rtc/host/include)
libs=(-Lthird_party/rtc/host/lib -Wl,--start-group -ldatachannel -ljuice -lusrsctp -lsrtp2 -lmbedtls -lmbedx509 -lmbedcrypto -leverest -lp256m -Wl,--end-group)
g++ "${flags[@]}" src/features/vkplay/infrastructure/vk_stream.cpp src/features/streaming/infrastructure/stream_protocol.cpp tests/vk_stream_integration_tests.cpp "${libs[@]}" -o "$output/integration"
python3 tools/rtc/tls-rejection-server.py "$output/cert.pem" "$output/key.pem" "$output/tls-port" > "$output/tls-server.log" 2>&1 &
rejection_pid=$!
for _ in {1..100}; do [[ -s "$output/tls-port" ]] && break; sleep 0.01; done
[[ -s "$output/tls-port" ]]
rejection_port=$(cat "$output/tls-port")
timeout 30 "$output/integration" "$output/cert.pem" "$output/key.pem" "$rejection_port"
wait "$rejection_pid"
rejection_pid=""
