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
    // tf2_keys_tradable_test <work_dir> [--jobs N]
    fs::path work = argc >= 2 ? fs::path(argv[1]) : fs::path("pack_import/work/tf2_keys_check");
    int jobs = 12;
    for (int i = 2; i < argc; ++i) {
        if (std::string(argv[i]) == "--jobs" && i + 1 < argc) jobs = std::atoi(argv[++i]);
    }

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(work, accounts, proxies);
    if (!loaded) {
        std::cerr << "import: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    std::vector<std::string> logins;
    {
        std::ifstream in(work / "accounts.csv");
        std::string line;
        std::getline(in, line);
        while (std::getline(in, line)) {
            const auto comma = line.find(',');
            if (comma == std::string::npos || comma == 0) continue;
            logins.push_back(line.substr(0, comma));
        }
    }
    if (jobs < 1) jobs = 1;
    if (static_cast<std::size_t>(jobs) > logins.size()) jobs = static_cast<int>(logins.size());
    std::cout << "accounts=" << logins.size() << " jobs=" << jobs << '\n';

    std::atomic<std::size_t> next{0};
    std::atomic<int> ok{0};
    std::atomic<int> fail{0};
    std::atomic<int> keys_total{0};
    std::atomic<int> keys_tradable{0};
    std::atomic<int> keys_marketable{0};
    std::mutex log_mutex;

    std::vector<std::thread> workers;
    for (int w = 0; w < jobs; ++w) {
        workers.emplace_back([&] {
            for (;;) {
                const auto i = next.fetch_add(1);
                if (i >= logins.size()) return;
                const std::string& login = logins[i];
                auto work_lease = acquire_work_for(accounts, proxies, login, std::chrono::seconds(20));
                if (!work_lease) {
                    std::lock_guard lock(log_mutex);
                    std::cout << login << ": lease failed\n";
                    ++fail;
                    continue;
                }
                if (auto signed_in = authorize(*work_lease, proxies, 4, std::chrono::seconds(15)); !signed_in) {
                    std::lock_guard lock(log_mutex);
                    std::cout << login << ": sign_in [" << signed_in.error().step << "] "
                              << signed_in.error().message << '\n';
                    ++fail;
                    continue;
                }
                auto inv = work_lease->session().fetch_inventory(work_lease->proxy_value(), 440, "2",
                                                                /*include_trade_protected=*/true);
                if (!inv) {
                    std::lock_guard lock(log_mutex);
                    std::cout << login << ": inventory [" << inv.error().step << "] " << inv.error().message
                              << '\n';
                    ++fail;
                    continue;
                }
                int keys = 0, tradable = 0, marketable = 0, hold = 0;
                for (const auto& item : inv->items) {
                    if (item.market_hash_name != "Mann Co. Supply Crate Key") continue;
                    const int amt = item.amount > 0 ? static_cast<int>(item.amount) : 1;
                    keys += amt;
                    if (item.tradable && !item.trade_protected) tradable += amt;
                    else hold += amt;
                    if (item.marketable) marketable += amt;
                }
                keys_total.fetch_add(keys);
                keys_tradable.fetch_add(tradable);
                keys_marketable.fetch_add(marketable);
                ++ok;
                std::lock_guard lock(log_mutex);
                std::cout << login << ": keys=" << keys << " tradable=" << tradable << " hold=" << hold
                          << " marketable=" << marketable << " inv_items=" << inv->items.size() << '\n';
            }
        });
    }
    for (auto& t : workers) t.join();
    std::cout << "TOTAL ok=" << ok.load() << " fail=" << fail.load() << " keys=" << keys_total.load()
              << " tradable=" << keys_tradable.load() << " marketable=" << keys_marketable.load() << '\n';
    return ok.load() > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
