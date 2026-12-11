#include "db/database.h"
#include "http/proxy_pool.h"
#include "market/market.h"

#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    const std::string root = argc >= 2 ? argv[1] : "testdata";
    const std::string name = argc >= 3 ? argv[2] : "Kilowatt Case";

    ProxyPool proxies;
    auto loaded = Database::load_proxies(root + "/proxies.csv", proxies);
    if (!loaded) {
        std::cerr << "proxies: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    ProxyLease lease;
    for (int i = 0; i < 30; ++i) {
        auto next = proxies.acquire(std::chrono::seconds(1));
        if (!next) {
            std::cerr << "no proxy: " << proxy_acquire_error_name(next.error()) << '\n';
            return EXIT_FAILURE;
        }
        if (next->proxy().check()) {
            lease = std::move(*next);
            break;
        }
        next->mark_dead();
    }
    if (!lease) {
        std::cerr << "no live proxy\n";
        return EXIT_FAILURE;
    }

    Market market;
    std::cout << std::fixed << std::setprecision(2);
    for (const char* iso : {"USD", "EUR", "UAH", "RUB"}) {
        auto price = market.sell_price_iso(lease.proxy(), name, iso, 730);
        if (!price) {
            std::cerr << iso << ": " << price.error() << '\n';
            return EXIT_FAILURE;
        }
        std::cout << price->market_hash_name << " [" << price->currency_iso << "] "
                  << "lowest=" << price->lowest << " median=" << price->median
                  << " (minor " << price->lowest_minor << "/" << price->median_minor << ")\n";
    }
    return EXIT_SUCCESS;
}
