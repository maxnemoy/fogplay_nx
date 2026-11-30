#include "features/vkplay/infrastructure/vk_api.hpp"
#include <chrono>
#include <csignal>
#include <iostream>
#include <thread>

namespace {
volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }
}

// Manual phone confirmation only. This probe never queues or launches a game.
int main(int argc, char** argv) {
    if (argc != 3 || (std::string(argv[1]) != "login" && std::string(argv[1]) != "restore")) {
        std::cerr << "Usage vk_api_probe login|restore <state-file>\n";
        return 2;
    }
    std::signal(SIGINT, interrupt);
    std::signal(SIGTERM, interrupt);
    try {
        fog::vkplay::Api api(argv[2]);
        if (std::string(argv[1]) == "login") {
            const auto challenge = api.beginLogin();
            std::cout << "code=" << challenge.code << '\n' << "url=" << challenge.url << std::endl;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(30);
            bool authenticated = false;
            while (!interrupted && std::chrono::steady_clock::now() < deadline) {
                if (api.pollLogin(challenge)) { authenticated = true; break; }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            if (!authenticated) {
                std::cout << (interrupted ? "login=cancelled\n" : "login=expired\n");
                return interrupted ? 130 : 3;
            }
            std::cout << "login=ok" << std::endl;
        } else {
            if (!api.restore()) { std::cout << "restore=no_saved_login\n"; return 3; }
            std::cout << "restore=ok" << std::endl;
        }
        api.refresh();
        std::cout << "refresh=ok" << std::endl;
        if (!api.restore()) return 4;
        std::cout << "profile=ok" << std::endl;
        const auto catalog = api.games();
        std::cout << "catalog_count=" << catalog.count << '\n';
        return 0;
    } catch (const fog::vkplay::ApiError& error) {
        std::cerr << "probe=failed http_status=" << error.status() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "probe=failed\n";
        return 1;
    }
}
