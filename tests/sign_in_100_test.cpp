#include "db/database.h"
#include "session/work_lease.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    const fs::path root = argc >= 2 ? fs::path(argv[1]) : fs::path("testdata");
    const std::size_t limit = argc >= 3 ? static_cast<std::size_t>(std::strtoul(argv[2], nullptr, 10)) : 100;

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    std::vector<std::string> logins;
    {
        std::ifstream file(root / "accounts.csv");
        std::string line;
        std::getline(file, line);
        while (std::getline(file, line) && logins.size() < limit) {
            const auto comma = line.find(',');
            if (comma == std::string::npos || comma == 0) continue;
            logins.push_back(line.substr(0, comma));
        }
    }
    if (logins.size() < limit) {
        std::cerr << "need " << limit << " accounts, got " << logins.size() << '\n';
        return EXIT_FAILURE;
    }

    std::atomic<int> ok{0};
    std::atomic<int> failed{0};
    std::atomic<int> transport_retries{0};
    std::atomic<int> proxies_marked_dead_on_auth{0};
    std::mutex log_mutex;
    const auto wall_started = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(logins.size());

    for (const auto& login : logins) {
        workers.emplace_back([&, login] {
            auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(8));
            if (!work) {
                std::lock_guard lock(log_mutex);
                std::cout << login << ": lease failed\n";
                ++failed;
                return;
            }
            AuthorizeStats stats;
            const auto started = std::chrono::steady_clock::now();
            auto signed_in = authorize(*work, proxies, 4, std::chrono::seconds(8), {}, &stats);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                  started)
                                .count();
            transport_retries.fetch_add(stats.transport_retries);
            proxies_marked_dead_on_auth.fetch_add(stats.proxies_marked_dead);
            std::lock_guard lock(log_mutex);
            if (!signed_in) {
                std::cout << login << ": failed [" << signed_in.error().step << "] " << signed_in.error().message
                          << " retries=" << stats.transport_retries << " (" << ms << " ms)\n";
                ++failed;
                return;
            }
            std::cout << login << ": ok retries=" << stats.transport_retries << " (" << ms << " ms)\n";
            ++ok;
        });
    }
    for (auto& worker : workers) worker.join();

    const auto wall_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wall_started).count();
    std::cout << "done threads=" << logins.size() << " ok=" << ok.load() << " failed=" << failed.load()
              << " wall_ms=" << wall_ms << " transport_retries=" << transport_retries.load()
              << " proxies_dead_on_auth=" << proxies_marked_dead_on_auth.load()
              << " proxies_dead_total=" << proxies.dead() << '\n';
    return failed.load() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
