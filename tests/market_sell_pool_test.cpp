#include "db/database.h"
#include "http/proxy.h"
#include "market/market.h"
#include "session/work_lease.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <optional>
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

}  // namespace

int main(int argc, char** argv) {
    // market_sell_pool_test <root> [--file logins.txt] [--jobs N] [--market-proxy user:pass@host:port] [login...]
    const std::string root = argc >= 2 ? argv[1] : "testdata";
    std::vector<std::string> logins;
    int max_workers = 0;
    std::optional<Proxy> market_proxy;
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
        if (arg == "--market-proxy" && i + 1 < argc) {
            auto px = Proxy::from_line(argv[++i]);
            if (!px) {
                std::cerr << "market-proxy: " << px.error() << '\n';
                return EXIT_FAILURE;
            }
            market_proxy = std::move(*px);
            continue;
        }
        logins.emplace_back(arg);
    }
    if (logins.size() < 1) {
        logins = load_logins_file(root + "/logins.txt");
    }
    if (logins.size() < 1) {
        std::cerr << "no logins\n";
        return EXIT_FAILURE;
    }

    if (!market_load_item_nameids(root + "/cs2_item_names.json")) {
        std::cerr << "warning: cs2_item_names.json not loaded from " << root << '\n';
    }

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    std::cout << "pool sell accounts=" << logins.size()
              << " jobs=" << (max_workers > 0 ? max_workers : static_cast<int>(logins.size()))
              << " session_proxies=" << proxies.size() << " available=" << proxies.available();
    if (market_proxy) {
        std::cout << " market_proxy=" << market_proxy->host << ":" << market_proxy->port;
    }
    std::cout << '\n';

    DistributeSellOptions options;
    // Один market-proxy на всех: не долбим его параллельно и часто.
    const bool dual = market_proxy.has_value();
    options.sell.listing_gap = dual ? std::chrono::seconds(4) : std::chrono::seconds(2);
    if (dual && max_workers <= 0) max_workers = 1;
    if (dual && max_workers > 2) max_workers = 2;
    options.sell.market_proxy = std::move(market_proxy);
    options.authorize_attempts = 4;
    options.max_workers = max_workers;

    auto results = distribute_sell_by_buy_orders(accounts, proxies, logins, options);
    int hard_fail = 0;
    int listed = 0;
    int failed = 0;
    int skipped = 0;
    int candidates = 0;
    for (const auto& batch : results) {
        std::cout << "---- " << batch.login << " ----\n";
        if (!batch.error.empty()) {
            std::cout << "error: " << batch.error << '\n';
            ++hard_fail;
        }
        for (const auto& line : batch.lines) std::cout << "  " << line << '\n';
        std::cout << "summary ok=" << batch.listed_ok << " failed=" << batch.failed
                  << " skipped=" << batch.skipped << " candidates=" << batch.candidates << '\n';
        listed += batch.listed_ok;
        failed += batch.failed;
        skipped += batch.skipped;
        candidates += batch.candidates;
        if (batch.failed > 0) ++hard_fail;
    }
    std::cout << "TOTAL listed_ok=" << listed << " failed=" << failed << " skipped=" << skipped
              << " candidates=" << candidates << " account_errors=" << hard_fail << '\n';
    return hard_fail == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
