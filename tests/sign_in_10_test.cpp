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
    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }
    if (accounts.size() < 10 || proxies.size() < 10) {
        std::cerr << "need at least 10 accounts and 10 proxies, got " << accounts.size() << " / " << proxies.size()
                  << '\n';
        return EXIT_FAILURE;
    }

    std::vector<std::string> logins;
    {
        std::ifstream file(root / "accounts.csv");
        std::string line;
        std::getline(file, line);  // header
        while (std::getline(file, line) && logins.size() < 10) {
            const auto comma = line.find(',');
            if (comma == std::string::npos || comma == 0) continue;
            logins.push_back(line.substr(0, comma));
        }
    }

    std::atomic<int> ok{0};
    std::atomic<int> failed{0};
    std::mutex log_mutex;
    std::vector<std::thread> workers;
    workers.reserve(logins.size());

    for (const auto& login : logins) {
        workers.emplace_back([&, login] {
            auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(5));
            if (!work) {
                std::lock_guard lock(log_mutex);
                std::cout << login << ": lease failed (no live proxy after checks)\n";
                ++failed;
                return;
            }
            const auto started = std::chrono::steady_clock::now();
            auto signed_in = authorize(*work, proxies, 4, std::chrono::seconds(8));
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                  started)
                                .count();
            std::lock_guard lock(log_mutex);
            if (!signed_in) {
                std::cout << login << ": sign_in failed at [" << signed_in.error().step << "] "
                          << signed_in.error().message << " (" << ms << " ms)\n";
                ++failed;
                return;
            }
            std::cout << login << ": signed_in steam_id_len=" << work->session().steam_id.size()
                      << " session_id_len=" << work->session().login_result->session_id.size() << " (" << ms
                      << " ms)\n";
            ++ok;
        });
    }
    for (auto& worker : workers) worker.join();

    std::cout << "done ok=" << ok.load() << " failed=" << failed.load() << '\n';
    return failed.load() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
