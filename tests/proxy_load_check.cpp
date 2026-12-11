#include "db/database.h"
#include "http/proxy_pool.h"

#include <chrono>
#include <iostream>
#include <unordered_set>
#include <vector>

int main() {
    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory("testdata", accounts, proxies);
    if (!loaded) {
        std::cerr << loaded.error() << '\n';
        return 1;
    }
    std::cout << "accounts=" << accounts.size() << " proxies=" << proxies.size()
              << " available=" << proxies.available() << '\n';
    std::vector<ProxyLease> leases;
    std::unordered_set<std::uint16_t> ports;
    for (int i = 0; i < 100; ++i) {
        auto lease = proxies.acquire_for("u" + std::to_string(i), std::chrono::seconds(2));
        if (!lease) {
            std::cerr << "acquire fail at " << i << " " << proxy_acquire_error_name(lease.error()) << '\n';
            return 2;
        }
        ports.insert(lease->proxy().port);
        leases.push_back(std::move(*lease));
    }
    std::cout << "held=100 unique_ports=" << ports.size() << '\n';
    return ports.size() == 100 ? 0 : 3;
}
