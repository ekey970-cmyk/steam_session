#include "db/database.h"
#include "market/market.h"
#include "session/work_lease.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
    const std::string root = argc >= 2 ? argv[1] : "testdata";
    const std::string login = argc >= 3 ? argv[2] : "abeu96nivbl";

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(8));
    if (!work) {
        std::cerr << login << ": lease failed\n";
        return EXIT_FAILURE;
    }
    auto signed_in = authorize(*work, proxies, 4, std::chrono::seconds(8));
    if (!signed_in) {
        std::cerr << login << ": sign_in [" << signed_in.error().step << "] " << signed_in.error().message << '\n';
        return EXIT_FAILURE;
    }

    auto inv = work->session().fetch_inventory(work->proxy_value());
    if (!inv) {
        std::cerr << login << ": inventory [" << inv.error().step << "] " << inv.error().message << '\n';
        return EXIT_FAILURE;
    }

    std::vector<const InventoryItem*> to_sell;
    std::map<std::string, std::int64_t> qty_by_name;
    std::map<std::string, std::uint32_t> app_by_name;
    for (const auto& item : inv->items) {
        if (!item.marketable || item.market_hash_name.empty() || item.context_id == "16") continue;
        to_sell.push_back(&item);
        qty_by_name[item.market_hash_name] += static_cast<std::int64_t>(item.amount == 0 ? 1 : item.amount);
        app_by_name[item.market_hash_name] = item.app_id == 0 ? 730u : item.app_id;
    }
    if (to_sell.empty()) {
        std::cerr << login << ": нет marketable предметов\n";
        return EXIT_FAILURE;
    }

    auto wallet = work->session().fetch_wallet(work->proxy_value());
    if (!wallet) {
        std::cerr << login << ": wallet [" << wallet.error().step << "] " << wallet.error().message << '\n';
        return EXIT_FAILURE;
    }
    std::string country = work->session().region;
    if (country.empty()) {
        if (auto region = work->session().fetch_region(work->proxy_value())) country = *region;
        else country = "US";
    }
    const auto& cookies =
        work->session().login_result ? work->session().login_result->cookies : std::map<std::string, std::string>{};

    std::vector<MarketItemQuantity> request;
    request.reserve(qty_by_name.size());
    for (const auto& [name, qty] : qty_by_name) {
        request.push_back(MarketItemQuantity{name, qty, app_by_name[name]});
    }

    Market market;
    auto books = market.buy_books_for_quantities(work->proxy_value(), request, wallet->currency, country, cookies);
    if (!books) {
        std::cerr << login << ": buy_books: " << books.error() << '\n';
        return EXIT_FAILURE;
    }

    std::map<std::string, std::vector<MarketBuyLevel>> levels_by_name;
    std::map<std::string, std::size_t> level_index;
    std::map<std::string, std::int64_t> level_remaining;
    for (const auto& slice : *books) {
        std::cout << login << ": book " << slice.market_hash_name << " req=" << slice.requested_quantity
                  << " covered=" << slice.covered_quantity << " levels=" << slice.levels.size() << '\n';
        for (const auto& level : slice.levels) {
            std::cout << "  " << level.buyer_pays_minor << " x" << level.quantity << '\n';
        }
        if (slice.levels.empty()) {
            std::cerr << login << ": нет buy для " << slice.market_hash_name << " — пропуск этих предметов\n";
            continue;
        }
        levels_by_name[slice.market_hash_name] = slice.levels;
        level_index[slice.market_hash_name] = 0;
        level_remaining[slice.market_hash_name] = slice.levels.front().quantity;
    }

    int ok = 0;
    int failed = 0;
    int skipped = 0;
    for (const auto* item : to_sell) {
        auto found = levels_by_name.find(item->market_hash_name);
        if (found == levels_by_name.end() || found->second.empty()) {
            std::cout << login << ": skip " << item->market_hash_name << " asset=" << item->asset_id << " (нет buy)\n";
            ++skipped;
            continue;
        }

        auto& idx = level_index[item->market_hash_name];
        auto& rem = level_remaining[item->market_hash_name];
        auto& levels = found->second;
        while (rem <= 0 && idx + 1 < levels.size()) {
            ++idx;
            rem = levels[idx].quantity;
        }
        if (rem <= 0 || idx >= levels.size()) {
            std::cout << login << ": skip " << item->market_hash_name << " asset=" << item->asset_id
                      << " (стакан исчерпан)\n";
            ++skipped;
            continue;
        }

        const auto buyer = levels[idx].buyer_pays_minor;
        --rem;

        auto fees = market.proceeds_at_or_below(buyer, wallet->fees);
        if (!fees) {
            std::cerr << login << ": fees " << item->market_hash_name << ": " << fees.error() << '\n';
            ++failed;
            continue;
        }

        std::cout << login << ": sell " << item->market_hash_name << " asset=" << item->asset_id
                  << " buyer_minor=" << buyer << " receive_minor=" << fees->receive_minor << std::flush;

        auto sold = work->session().sell_item(work->proxy_value(), *item, buyer, wallet->fees);
        if (!sold) {
            std::cout << " FAIL [" << sold.error().step << "] " << sold.error().message << '\n';
            ++failed;
            std::this_thread::sleep_for(std::chrono::seconds(3));
            continue;
        }
        std::cout << " OK listing=" << (sold->listing_id.empty() ? "?" : sold->listing_id)
                  << " confirmed=" << (sold->confirmed ? "yes" : "no") << '\n';
        ++ok;
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }

    std::cout << login << ": done ok=" << ok << " failed=" << failed << " skipped=" << skipped
              << " total_candidates=" << to_sell.size() << '\n';
    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
