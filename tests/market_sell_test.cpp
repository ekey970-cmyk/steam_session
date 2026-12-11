#include "db/database.h"
#include "market/market.h"
#include "session/work_lease.h"

#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

std::vector<std::string> listing_ids_matching(std::string_view body, std::string_view needle) {
    std::vector<std::string> ids;
    if (needle.empty()) return ids;
    constexpr std::string_view marker = "mylisting_";
    std::size_t pos = 0;
    while ((pos = body.find(marker, pos)) != std::string_view::npos) {
        const auto id_start = pos + marker.size();
        auto id_end = id_start;
        while (id_end < body.size() && std::isdigit(static_cast<unsigned char>(body[id_end])) != 0) ++id_end;
        if (id_end == id_start) {
            pos = id_start;
            continue;
        }
        const auto window = body.substr(id_start, std::min<std::size_t>(500, body.size() - id_start));
        if (window.find(needle) != std::string_view::npos) {
            ids.emplace_back(body.substr(id_start, id_end - id_start));
        }
        pos = id_end;
    }
    return ids;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string root = argc >= 2 ? argv[1] : "testdata";
    const std::string login = argc >= 3 ? argv[2] : "abeu96nivbl";
    const std::string want_name = argc >= 4 ? argv[3] : "";
    // overview | buy | sell | buybook | relink (снять совпадающие лоты → buybook)
    const std::string mode = argc >= 5 ? argv[4] : "overview";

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

    if (mode == "relink") {
        auto listings = work->session().fetch_my_listings_render(work->proxy_value());
        if (!listings) {
            std::cerr << login << ": mylistings [" << listings.error().step << "] " << listings.error().message
                      << '\n';
            return EXIT_FAILURE;
        }
        const auto ids = listing_ids_matching(*listings, want_name.empty() ? std::string_view("Breakthrough")
                                                                           : std::string_view(want_name));
        std::cout << login << ": mylistings matches=" << ids.size() << '\n';
        for (const auto& id : ids) {
            auto removed = work->session().remove_market_listing(work->proxy_value(), id);
            if (!removed) {
                std::cerr << login << ": removelisting " << id << " [" << removed.error().step << "] "
                          << removed.error().message << '\n';
                return EXIT_FAILURE;
            }
            std::cout << login << ": removed listing=" << id << '\n';
            std::this_thread::sleep_for(std::chrono::seconds(2));
        }
        if (!ids.empty()) std::this_thread::sleep_for(std::chrono::seconds(3));
    }

    auto inv = work->session().fetch_inventory(work->proxy_value());
    if (!inv) {
        std::cerr << login << ": inventory [" << inv.error().step << "] " << inv.error().message << '\n';
        return EXIT_FAILURE;
    }

    const InventoryItem* target = nullptr;
    for (const auto& item : inv->items) {
        if (!item.marketable || item.market_hash_name.empty() || item.context_id == "16") continue;
        if (!want_name.empty() && item.market_hash_name.find(want_name) == std::string::npos &&
            item.name.find(want_name) == std::string::npos) {
            continue;
        }
        target = &item;
        break;
    }
    if (!target) {
        std::cerr << login << ": нет marketable предмета";
        if (!want_name.empty()) std::cerr << " по фильтру [" << want_name << "]";
        std::cerr << " (items=" << inv->items.size() << ")\n";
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

    Market market;
    std::int64_t buyer_ceiling = 0;
    std::string source;
    const std::string price_mode = (mode == "relink") ? "buybook" : mode;

    if (price_mode == "buybook") {
        std::vector<MarketItemQuantity> items{{target->market_hash_name, 1, target->app_id}};
        auto books = market.buy_books_for_quantities(work->proxy_value(), items, wallet->currency, country, cookies);
        if (!books) {
            std::cerr << login << ": buy_books: " << books.error() << '\n';
            return EXIT_FAILURE;
        }
        if (books->empty() || books->front().levels.empty()) {
            std::cerr << login << ": buy_books: пустой верх стакана"
                      << " covered=" << (books->empty() ? 0 : books->front().covered_quantity)
                      << " nameid=" << market_lookup_item_nameid(target->market_hash_name).value_or("-") << '\n';
            return EXIT_FAILURE;
        }
        const auto& slice = books->front();
        std::cout << login << ": buybook " << slice.market_hash_name << " requested=" << slice.requested_quantity
                  << " covered=" << slice.covered_quantity << " levels=" << slice.levels.size()
                  << " nameid=" << market_lookup_item_nameid(target->market_hash_name).value_or("-") << '\n';
        for (const auto& level : slice.levels) {
            std::cout << "  level buyer_minor=" << level.buyer_pays_minor << " qty=" << level.quantity << '\n';
        }
        buyer_ceiling = slice.levels.front().buyer_pays_minor;
        source = "buybook_highest";
    } else {
        std::expected<MarketQuote, std::string> quote;
        if (price_mode == "buy") {
            quote = market.price_by_highest_buy(work->proxy_value(), target->market_hash_name, target->app_id,
                                                wallet->currency, country, cookies);
        } else if (price_mode == "sell") {
            quote = market.price_by_lowest_sell(work->proxy_value(), target->market_hash_name, target->app_id,
                                                wallet->currency, country, cookies);
        } else {
            quote = market.price_by_overview_lowest(work->proxy_value(), target->market_hash_name, target->app_id,
                                                    wallet->currency);
        }
        if (!quote) {
            std::cerr << login << ": quote [" << price_mode << "]: " << quote.error() << '\n';
            return EXIT_FAILURE;
        }
        buyer_ceiling = quote->buyer_pays_minor;
        source = quote->source;
    }

    auto fees = market.proceeds_at_or_below(buyer_ceiling, wallet->fees);
    if (!fees) {
        std::cerr << login << ": fees: " << fees.error() << '\n';
        return EXIT_FAILURE;
    }

    std::cout << login << ": sell " << target->market_hash_name << " asset=" << target->asset_id
              << " source=" << source << " buyer_minor=" << buyer_ceiling
              << " receive_minor=" << fees->receive_minor << " fee_min=" << wallet->fees.fee_minimum << '\n';

    auto sold = work->session().sell_item(work->proxy_value(), *target, buyer_ceiling, wallet->fees);
    if (!sold) {
        std::cerr << login << ": sell [" << sold.error().step << "] " << sold.error().message << '\n';
        return EXIT_FAILURE;
    }

    std::cout << login << ": listed id=" << (sold->listing_id.empty() ? "?" : sold->listing_id)
              << " buyer=" << sold->buyer_pays_minor << " receive=" << sold->receive_minor
              << " confirmed=" << (sold->confirmed ? "yes" : "no")
              << " needed_guard=" << (sold->needs_mobile_confirmation ? "yes" : "no") << '\n';
    return EXIT_SUCCESS;
}
