#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.."
mkdir -p work/logs
g++ -std=c++17 -Wall -Wextra -Werror -pthread -Isrc -Ithird_party $(pkg-config --cflags libcurl) \
    src/features/vkplay/infrastructure/vk_api.cpp src/features/vkplay/infrastructure/vk_storage.cpp \
    src/core/storage/storage.cpp tests/vk_api_tests.cpp $(pkg-config --libs libcurl) -o work/vk_api_tests
timeout 30 ./work/vk_api_tests "$@" | tee work/logs/vk-api-tests.log
