#include "db/database.h"
#include "market/market.h"
#include "session/work_lease.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

int main(int argc, char** argv) {
    // cs2_inventory_value_scan <root> [jobs] [out_tsv]
    const std::string root = argc >= 2 ? argv[1] : "pack_import/work/prime_all_scan";
    const int jobs = argc >= 3 ? std::max(1, std::atoi(argv[2])) : 20;
    const std::string out_path = argc >= 4 ? argv[3] : (root + "/inventory_value.tsv");

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    std::vector<std::string> logins;
    {
        std::ifstream in(root + "/accounts.csv");
        std::string line;
        std::getline(in, line);
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto comma = line.find(',');
            if (comma == std::string::npos || comma == 0) continue;
            logins.push_back(line.substr(0, comma));
        }
    }
    std::cout << "accounts=" << logins.size() << " jobs=" << jobs << '\n';

    std::mutex price_mu;
    std::unordered_map<std::string, std::int64_t> price_cache;
    Market market;
    auto price_of = [&](const Proxy& proxy, const std::string& hash) -> std::int64_t {
        if (hash.empty()) return 0;
        {
            std::lock_guard lock(price_mu);
            if (auto it = price_cache.find(hash); it != price_cache.end()) return it->second;
        }
        auto q = market.price_by_overview_lowest(proxy, hash, 730, 1);
        const std::int64_t minor = (q && q->buyer_pays_minor > 0) ? q->buyer_pays_minor : 0;
        std::lock_guard lock(price_mu);
        price_cache[hash] = minor;
        return minor;
    };

    struct Row {
        std::string login;
        std::string steam_id;
        int items = 0;
        int priced = 0;
        int unpriced = 0;
        int tradable = 0;
        std::int64_t value_usd_minor = 0;
        std::string status;  // ok / sign_in / inv
        std::string err;
    };

    std::mutex out_mu;
    std::vector<Row> rows;
    rows.reserve(logins.size());
    std::atomic<std::size_t> next{0};
    std::atomic<int> done{0};

    auto worker = [&] {
        while (true) {
            const auto i = next.fetch_add(1);
            if (i >= logins.size()) break;
            const auto& login = logins[i];
            Row row;
            row.login = login;

            auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(12));
            if (!work) {
                row.status = "lease";
                row.err = "lease failed";
                std::lock_guard lock(out_mu);
                rows.push_back(std::move(row));
                const int d = ++done;
                if (d % 25 == 0) std::cerr << "progress " << d << "/" << logins.size() << '\n';
                continue;
            }
            auto signed_in = authorize(*work, proxies, 5, std::chrono::seconds(12));
            if (!signed_in) {
                row.status = "sign_in";
                row.err = signed_in.error().step + ": " + signed_in.error().message;
                std::lock_guard lock(out_mu);
                rows.push_back(std::move(row));
                const int d = ++done;
                if (d % 25 == 0) std::cerr << "progress " << d << "/" << logins.size() << '\n';
                continue;
            }
            row.steam_id = work->session().login_result ? work->session().login_result->steam_id : "";

            // context 2 + trade-protected 16
            std::unordered_map<std::string, int> qty;
            for (const auto& ctx : {std::string("2"), std::string("16")}) {
                const bool protected_ctx = (ctx == "16");
                auto inv = work->session().fetch_inventory(work->proxy_value(), 730, ctx, false);
                if (!inv) {
                    if (ctx == "2") {
                        row.status = "inv";
                        row.err = inv.error().step + ": " + inv.error().message;
                        break;
                    }
                    continue;  // 16 может отсутствовать
                }
                for (const auto& it : inv->items) {
                    const int amt = static_cast<int>(std::max<std::uint64_t>(it.amount, 1));
                    row.items += amt;
                    if (it.tradable && !it.trade_protected && !protected_ctx) row.tradable += amt;
                    if (!it.market_hash_name.empty()) qty[it.market_hash_name] += amt;
                }
            }
            if (row.status == "inv") {
                std::lock_guard lock(out_mu);
                rows.push_back(std::move(row));
                const int d = ++done;
                if (d % 25 == 0) std::cerr << "progress " << d << "/" << logins.size() << '\n';
                continue;
            }

            for (const auto& [hash, q] : qty) {
                const auto unit = price_of(work->proxy_value(), hash);
                if (unit > 0) {
                    row.priced += q;
                    row.value_usd_minor += unit * q;
                } else {
                    row.unpriced += q;
                }
            }
            row.status = "ok";
            {
                std::lock_guard lock(out_mu);
                std::cout << login << "\t$" << (row.value_usd_minor / 100.0) << "\titems=" << row.items
                          << "\tpriced=" << row.priced << "\tunpriced=" << row.unpriced
                          << "\ttradable=" << row.tradable << '\n';
                rows.push_back(std::move(row));
            }
            const int d = ++done;
            if (d % 25 == 0) std::cerr << "progress " << d << "/" << logins.size() << '\n';
        }
    };

    std::vector<std::thread> pool;
    for (int i = 0; i < jobs; ++i) pool.emplace_back(worker);
    for (auto& t : pool) t.join();

    std::int64_t total = 0;
    int ok = 0, fail = 0, items = 0, unpriced = 0;
    std::ofstream out(out_path);
    out << "login\tsteam_id\tstatus\tvalue_usd\titems\tpriced\tunpriced\ttradable\terr\n";
    for (const auto& r : rows) {
        out << r.login << '\t' << r.steam_id << '\t' << r.status << '\t' << (r.value_usd_minor / 100.0) << '\t'
            << r.items << '\t' << r.priced << '\t' << r.unpriced << '\t' << r.tradable << '\t' << r.err << '\n';
        if (r.status == "ok") {
            ++ok;
            total += r.value_usd_minor;
            items += r.items;
            unpriced += r.unpriced;
        } else {
            ++fail;
        }
    }
    std::cerr << "DONE ok=" << ok << " fail=" << fail << " items=" << items << " unpriced=" << unpriced
              << " TOTAL_USD=" << (total / 100.0) << " -> " << out_path << '\n';
    return fail > ok ? EXIT_FAILURE : EXIT_SUCCESS;
}
