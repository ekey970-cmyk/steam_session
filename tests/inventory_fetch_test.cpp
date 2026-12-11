#include "db/database.h"
#include "session/inventory.h"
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
    const std::size_t count = argc >= 3 ? static_cast<std::size_t>(std::stoul(argv[2])) : 3;
    const fs::path out_json = argc >= 4 ? fs::path(argv[3]) : fs::path("/tmp/inventories.json");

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
            auto inv = work->session().fetch_inventory(work->proxy_value());
            std::lock_guard lock(log_mutex);
            if (!inv) {
                std::cout << login << ": inventory [" << inv.error().step << "] " << inv.error().message << '\n';
                ++failed;
                return;
            }
            std::size_t tradable = 0;
            std::size_t marketable = 0;
            for (const auto& item : inv->items) {
                tradable += item.tradable ? 1 : 0;
                marketable += item.marketable ? 1 : 0;
            }
            std::cout << login << ": region=" << (inv->region.empty() ? "?" : inv->region)
                      << " items=" << inv->items.size() << " tradable=" << tradable
                      << " marketable=" << marketable << '\n';
            ++ok;
        });
    }
    for (auto& worker : workers) worker.join();

    auto written = accounts.write_inventories_json(out_json);
    if (!written) {
        std::cerr << "write_inventories_json: " << written.error() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "done ok=" << ok.load() << " failed=" << failed.load() << " json_accounts=" << *written
              << " path=" << out_json << '\n';
    return failed.load() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
