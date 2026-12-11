#include "db/database.h"
#include "market/market.h"
#include "session/work_lease.h"

#include <algorithm>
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

namespace {

struct Hit {
    std::string login;
    std::string steam_id;
    std::string trade_url;
    int tradable = 0;
    int marketable = 0;
    std::int64_t value_usd_minor = 0;  // оценка по overview lowest (USD)
    std::string top_items;            // кратко
};

}  // namespace

int main(int argc, char** argv) {
    // cs2_rich_trade_links <root> [jobs] [min_usd] [limit_accounts] [out_tsv]
    const std::string root = argc >= 2 ? argv[1] : "pack_import/work";
    const int jobs = argc >= 3 ? std::max(1, std::atoi(argv[2])) : 12;
    const double min_usd = argc >= 4 ? std::atof(argv[3]) : 20.0;
    const int limit = argc >= 5 ? std::atoi(argv[4]) : 0;  // 0 = все
    const std::string out_path = argc >= 6 ? argv[5] : (root + "/cs2_rich_trade_links.tsv");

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
            if (limit > 0 && static_cast<int>(logins.size()) >= limit) break;
        }
    }
    std::cout << "accounts=" << logins.size() << " jobs=" << jobs << " min_usd=" << min_usd << '\n';

    std::mutex price_mu;
    std::unordered_map<std::string, std::int64_t> price_cache;  // hash -> USD minor
    Market market;

    auto price_of = [&](const Proxy& proxy, const std::string& hash) -> std::int64_t {
        if (hash.empty()) return 0;
        {
            std::lock_guard lock(price_mu);
            if (auto it = price_cache.find(hash); it != price_cache.end()) return it->second;
        }
        auto q = market.price_by_overview_lowest(proxy, hash, 730, /*USD*/ 1);
        std::int64_t minor = 0;
        if (q && q->buyer_pays_minor > 0) minor = q->buyer_pays_minor;
        {
            std::lock_guard lock(price_mu);
            price_cache[hash] = minor;
        }
        return minor;
    };

    std::mutex out_mu;
    std::vector<Hit> hits;
    std::atomic<int> done{0};
    std::atomic<int> failed{0};
    std::atomic<std::size_t> next{0};

    auto worker = [&] {
        while (true) {
            const auto i = next.fetch_add(1);
            if (i >= logins.size()) break;
            const auto& login = logins[i];

            auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(10));
            if (!work) {
                ++failed;
                continue;
            }
            auto signed_in = authorize(*work, proxies, 4, std::chrono::seconds(10));
            if (!signed_in) {
                std::lock_guard lock(out_mu);
                std::cerr << login << ": sign_in [" << signed_in.error().step << "] "
                          << signed_in.error().message << '\n';
                ++failed;
                continue;
            }

            auto inv = work->session().fetch_inventory(work->proxy_value(), 730, "2", false);
            if (!inv) {
                std::lock_guard lock(out_mu);
                std::cerr << login << ": inv [" << inv.error().step << "] " << inv.error().message << '\n';
                ++failed;
                continue;
            }

            Hit hit;
            hit.login = login;
            hit.steam_id = work->session().login_result ? work->session().login_result->steam_id : "";

            struct Agg {
                std::int64_t unit = 0;
                int qty = 0;
            };
            std::unordered_map<std::string, Agg> by_hash;
            for (const auto& it : inv->items) {
                if (!it.tradable || it.trade_protected) continue;
                ++hit.tradable;
                if (!it.marketable) continue;
                ++hit.marketable;
                const auto amt = static_cast<int>(std::max<std::uint64_t>(it.amount, 1));
                auto& a = by_hash[it.market_hash_name];
                a.qty += amt;
            }

            // цену берём только если есть смысл (есть marketable)
            if (hit.marketable > 0) {
                for (auto& [hash, a] : by_hash) {
                    a.unit = price_of(work->proxy_value(), hash);
                    hit.value_usd_minor += a.unit * a.qty;
                }
                std::vector<std::pair<std::int64_t, std::string>> tops;
                tops.reserve(by_hash.size());
                for (const auto& [hash, a] : by_hash) {
                    tops.emplace_back(a.unit * a.qty, hash + " x" + std::to_string(a.qty));
                }
                std::sort(tops.begin(), tops.end(),
                          [](const auto& x, const auto& y) { return x.first > y.first; });
                for (std::size_t t = 0; t < tops.size() && t < 3; ++t) {
                    if (!hit.top_items.empty()) hit.top_items += "; ";
                    hit.top_items += tops[t].second;
                }
            }

            const double usd = hit.value_usd_minor / 100.0;
            // В hit попадают: сумма >= min_usd ИЛИ просто много tradable (даже без цены).
            if (usd < min_usd && hit.tradable == 0) {
                const int d = ++done;
                if (d % 25 == 0) {
                    std::lock_guard lock(out_mu);
                    std::cerr << "progress " << d << "/" << logins.size() << " hits=" << hits.size()
                              << " fail=" << failed.load() << '\n';
                }
                continue;
            }
            if (usd < min_usd && hit.tradable > 0 && hit.tradable < 3 && usd < 1.0) {
                // мелочь пропускаем, если порог высокий
                if (min_usd >= 5.0) {
                    const int d = ++done;
                    if (d % 25 == 0) {
                        std::lock_guard lock(out_mu);
                        std::cerr << "progress " << d << "/" << logins.size() << " hits=" << hits.size()
                                  << " fail=" << failed.load() << '\n';
                    }
                    continue;
                }
            }

            auto url = work->session().fetch_trade_offer_url(work->proxy_value());
            if (!url) {
                std::lock_guard lock(out_mu);
                std::cerr << login << ": trade_url [" << url.error().step << "] " << url.error().message
                          << " (value~$" << usd << " tradable=" << hit.tradable << ")\n";
                // всё равно сохраним без url если сумма большая
            } else {
                hit.trade_url = *url;
            }

            {
                std::lock_guard lock(out_mu);
                std::cout << login << "\t$" << usd << "\ttradable=" << hit.tradable
                          << "\tmarketable=" << hit.marketable << "\t" << hit.trade_url << "\t"
                          << hit.top_items << '\n';
                hits.push_back(std::move(hit));
            }
            const int d = ++done;
            if (d % 25 == 0) {
                std::lock_guard lock(out_mu);
                std::cerr << "progress " << d << "/" << logins.size() << " hits=" << hits.size()
                          << " fail=" << failed.load() << '\n';
            }
        }
    };

    std::vector<std::thread> pool;
    for (int i = 0; i < jobs; ++i) pool.emplace_back(worker);
    for (auto& t : pool) t.join();

    std::sort(hits.begin(), hits.end(),
              [](const Hit& a, const Hit& b) { return a.value_usd_minor > b.value_usd_minor; });

    std::ofstream out(out_path);
    out << "login\tsteam_id\tvalue_usd\ttradable\tmarketable\ttrade_url\ttop_items\n";
    for (const auto& h : hits) {
        out << h.login << '\t' << h.steam_id << '\t' << (h.value_usd_minor / 100.0) << '\t' << h.tradable
            << '\t' << h.marketable << '\t' << h.trade_url << '\t' << h.top_items << '\n';
    }
    std::cerr << "done hits=" << hits.size() << " failed=" << failed.load() << " -> " << out_path << '\n';
    for (std::size_t i = 0; i < hits.size() && i < 30; ++i) {
        const auto& h = hits[i];
        std::cout << (i + 1) << ". " << h.login << " ~$" << (h.value_usd_minor / 100.0) << " "
                  << h.trade_url << '\n';
    }
    return EXIT_SUCCESS;
}
