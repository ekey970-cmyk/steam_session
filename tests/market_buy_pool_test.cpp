#include "db/database.h"
#include "market/market.h"
#include "session/work_lease.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

std::vector<std::string> load_logins_file(const std::string& path) {
    std::vector<std::string> logins;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        logins.push_back(line);
    }
    return logins;
}

std::vector<std::string> all_account_logins(const std::string& accounts_csv) {
    std::vector<std::string> logins;
    std::ifstream in(accounts_csv);
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (first) {
            first = false;
            if (line.find("login") != std::string::npos) continue;
        }
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty()) continue;
        const auto comma = line.find(',');
        logins.push_back(comma == std::string::npos ? line : line.substr(0, comma));
    }
    return logins;
}

}  // namespace

int main(int argc, char** argv) {
    // market_buy_pool_test <root> [--file logins.txt] [--jobs N] [--max-per N] [--keys-only] [--tickets-too]
    // --jobs 0 (default) = по потоку на каждый login
    const std::string root = argc >= 2 ? argv[1] : "testdata";
    std::vector<std::string> logins;
    int max_workers = 0;  // 0 = all logins
    int max_per = 1;
    enum class TargetMode { KeysOnly, TicketsOnly, KeysThenTickets };
    TargetMode mode = TargetMode::KeysOnly;
    std::int64_t bid_premium = 1500;  // +15.00 в минорах для валют с decimals
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--file" && i + 1 < argc) {
            logins = load_logins_file(argv[++i]);
            continue;
        }
        if (arg == "--jobs" && i + 1 < argc) {
            max_workers = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--max-per" && i + 1 < argc) {
            max_per = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--premium" && i + 1 < argc) {
            bid_premium = std::stoll(argv[++i]);
            continue;
        }
        if (arg == "--keys-only") {
            mode = TargetMode::KeysOnly;
            continue;
        }
        if (arg == "--tickets-only") {
            mode = TargetMode::TicketsOnly;
            continue;
        }
        if (arg == "--tickets-too") {
            mode = TargetMode::KeysThenTickets;
            continue;
        }
        logins.emplace_back(arg);
    }
    if (logins.empty()) logins = all_account_logins(root + "/accounts.csv");
    if (logins.empty()) {
        std::cerr << "no logins\n";
        return EXIT_FAILURE;
    }
    if (max_workers <= 0) max_workers = static_cast<int>(logins.size());

    (void)market_load_item_nameids(root + "/cs2_item_names.json");
    (void)market_load_item_nameids(root + "/tf2_item_names.json");
    market_set_item_nameid("Mann Co. Supply Crate Key", "1");
    market_set_item_nameid("Tour of Duty Ticket", "20");

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    std::vector<AffordableBuyItem> targets;
    if (mode == TargetMode::TicketsOnly) {
        targets.push_back({"Tour of Duty Ticket", 440});
    } else if (mode == TargetMode::KeysThenTickets) {
        targets.push_back({"Mann Co. Supply Crate Key", 440});
        targets.push_back({"Tour of Duty Ticket", 440});
    } else {
        targets.push_back({"Mann Co. Supply Crate Key", 440});
    }

    DistributeBuyOptions options;
    options.buy.purchase_gap = std::chrono::milliseconds(400);
    options.buy.bid_premium_minor = bid_premium;
    options.buy.fill_wait = std::chrono::seconds(120);
    options.authorize_attempts = 4;
    options.max_workers = max_workers;
    options.max_per_item_per_account = max_per;

    std::cout << "pool buy accounts=" << logins.size() << " jobs=" << max_workers << " max_per=" << max_per
              << " premium=" << bid_premium << " targets=";
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (i) std::cout << ',';
        std::cout << targets[i].market_hash_name;
    }
    std::cout << " proxies=" << proxies.size() << '\n';

    auto results = distribute_buy_affordable(accounts, proxies, logins, targets, options);

    int purchased = 0;
    int failed = 0;
    int skipped = 0;
    int account_errors = 0;
    for (const auto& batch : results) {
        std::cout << "---- " << batch.login << " ----\n";
        if (!batch.error.empty()) {
            std::cout << "error: " << batch.error << '\n';
            ++account_errors;
        }
        for (const auto& line : batch.lines) std::cout << "  " << line << '\n';
        std::cout << "summary ok=" << batch.purchased_ok << " failed=" << batch.failed
                  << " skipped=" << batch.skipped << '\n';
        purchased += batch.purchased_ok;
        failed += batch.failed;
        skipped += batch.skipped;
    }
    std::cout << "TOTAL purchased_ok=" << purchased << " failed=" << failed << " skipped=" << skipped
              << " account_errors=" << account_errors << '\n';
    return purchased > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
