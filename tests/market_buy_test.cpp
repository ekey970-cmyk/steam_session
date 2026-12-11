#include "db/database.h"
#include "market/market.h"
#include "session/work_lease.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    // market_buy_test <root> <login> [hash] [appid] [qty]
    const std::string root = argc >= 2 ? argv[1] : "testdata";
    const std::string login = argc >= 3 ? argv[2] : "";
    const std::string hash = argc >= 4 ? argv[3] : "Mann Co. Supply Crate Key";
    const std::uint32_t app_id = argc >= 5 ? static_cast<std::uint32_t>(std::stoul(argv[4])) : 440u;
    const std::int64_t qty = argc >= 6 ? std::stoll(argv[5]) : 1;

    if (login.empty()) {
        std::cerr << "usage: market_buy_test <root> <login> [hash] [appid] [qty]\n";
        return EXIT_FAILURE;
    }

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

    auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(10));
    if (!work) {
        std::cerr << login << ": lease failed\n";
        return EXIT_FAILURE;
    }
    auto signed_in = authorize(*work, proxies, 4, std::chrono::seconds(10));
    if (!signed_in) {
        std::cerr << login << ": sign_in [" << signed_in.error().step << "] " << signed_in.error().message << '\n';
        return EXIT_FAILURE;
    }

    auto wallet = work->session().fetch_wallet(work->proxy_value());
    if (!wallet) {
        std::cerr << login << ": wallet [" << wallet.error().step << "] " << wallet.error().message << '\n';
        return EXIT_FAILURE;
    }
    std::cout << login << ": wallet currency=" << wallet->currency_iso << " balance_minor=" << wallet->balance_minor
              << '\n';

    Market market;
    auto ask = market.price_by_listing_ask(work->proxy_value(), hash, app_id, wallet->currency,
                                           work->session().region.empty() ? "RU" : work->session().region,
                                           work->session().login_result->cookies);
    if (ask) {
        std::cout << login << ": pre-ask=" << ask->buyer_pays_minor << " source=" << ask->source << '\n';
    } else {
        std::cout << login << ": pre-ask err=" << ask.error() << '\n';
    }

    auto bought =
        work->session().buy_item_at_ask(work->proxy_value(), hash, app_id, qty, BuyAtAskOptions{});
    if (!bought) {
        std::cerr << login << ": buy [" << bought.error().step << "] " << bought.error().message << '\n';
        return EXIT_FAILURE;
    }

    std::cout << login << ": purchased hash=[" << bought->market_hash_name << "] app=" << bought->app_id
              << " order=" << (bought->buy_order_id.empty() ? "?" : bought->buy_order_id)
              << " ask=" << bought->unit_ask_minor << " total=" << bought->price_total_minor
              << " qty_req=" << bought->quantity_requested << " qty_got=" << bought->quantity_purchased
              << " source=" << bought->source << " confirmed=" << (bought->confirmed ? "yes" : "no") << '\n';

    // dump order status + wallet after
    auto wallet2 = work->session().fetch_wallet(work->proxy_value());
    if (wallet2) {
        std::cout << login << ": wallet_after balance_minor=" << wallet2->balance_minor << '\n';
    }

    // TF2 inventory check
    auto inv = work->session().fetch_inventory(work->proxy_value(), 440, "2", false);
    if (inv) {
        int keys = 0;
        for (const auto& it : inv->items) {
            if (it.market_hash_name == hash) ++keys;
        }
        std::cout << login << ": inv440 keys_named=" << keys << " total_items=" << inv->items.size() << '\n';
    } else {
        std::cout << login << ": inv440 [" << inv.error().step << "] " << inv.error().message << '\n';
    }
    const bool have_key = bought->quantity_purchased > 0 ||
                          (inv && std::any_of(inv->items.begin(), inv->items.end(),
                                              [&](const auto& it) { return it.market_hash_name == hash; }));
    return have_key ? EXIT_SUCCESS : EXIT_FAILURE;
}
