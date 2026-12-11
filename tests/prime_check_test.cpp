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
    const std::size_t count = argc >= 3 ? static_cast<std::size_t>(std::stoul(argv[2])) : 5;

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
        while (std::getline(file, line) && logins.size() < count) {
            const auto comma = line.find(',');
            if (comma == std::string::npos || comma == 0) continue;
            logins.push_back(line.substr(0, comma));
        }
    }
    if (logins.empty()) {
        std::cerr << "no accounts\n";
        return EXIT_FAILURE;
    }

    std::atomic<int> ok{0};
    std::atomic<int> failed{0};
    std::atomic<int> prime_yes{0};
    std::atomic<int> prime_no{0};
    std::mutex log_mutex;
    std::vector<std::thread> workers;
    workers.reserve(logins.size());

    for (const auto& login : logins) {
        workers.emplace_back([&, login] {
            auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(5));
            if (!work) {
                std::lock_guard lock(log_mutex);
                std::cout << login << ": lease failed\n";
                ++failed;
                return;
            }
            auto signed_in = authorize(*work, proxies, 4, std::chrono::seconds(8));
            if (!signed_in) {
                std::lock_guard lock(log_mutex);
                std::cout << login << ": sign_in [" << signed_in.error().step << "] " << signed_in.error().message
                          << '\n';
                ++failed;
                return;
            }
            auto licenses = work->session().fetch_licenses(work->proxy_value());
            std::lock_guard lock(log_mutex);
            if (!licenses) {
                std::cout << login << ": licenses [" << licenses.error().step << "] " << licenses.error().message
                          << '\n';
                ++failed;
                return;
            }
            const bool prime = licenses->has_cs2_prime();
            std::cout << login << ": prime=" << (prime ? "yes" : "no")
                      << " packages=" << licenses->package_ids.size() << " apps=" << licenses->app_ids.size()
                      << " has_730=" << (licenses->owns_app(730) ? "yes" : "no") << '\n';
            if (prime) ++prime_yes;
            else ++prime_no;
            ++ok;
        });
    }
    for (auto& worker : workers) worker.join();

    std::cout << "done ok=" << ok.load() << " failed=" << failed.load() << " prime_yes=" << prime_yes.load()
              << " prime_no=" << prime_no.load() << '\n';
    return failed.load() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
