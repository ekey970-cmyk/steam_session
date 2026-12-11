#include "db/database.h"
#include "market/market.h"
#include "session/work_lease.h"
#include "tf2/team_fortress2.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

namespace {

bool is_tf2_key(const InventoryItem& it) {
    return it.app_id == 440 && it.marketable && it.context_id != "16" &&
           (it.market_hash_name == "Mann Co. Supply Crate Key" || it.name.find("Supply Crate Key") != std::string::npos);
}

bool is_ticket(const InventoryItem& it) {
    return it.app_id == 440 &&
           (it.market_hash_name == "Tour of Duty Ticket" || it.name.find("Tour of Duty") != std::string::npos);
}

bool looks_like_crate(const Tf2EconItem& it) {
    // Распространённые crate defindex (неполный список; для логов).
    switch (it.def_index) {
        case 5041:  // Mann Co. Supply Crate
        case 5022:
        case 5045:
        case 5068:
        case 5070:
        case 5080:
        case 5627:
        case 5628:
        case 5635:
        case 5640:
        case 5645:
        case 5655:
        case 5660:
        case 5665:
        case 5670:
        case 5675:
        case 5680:
        case 5685:
        case 5690:
        case 5695:
        case 5700:
        case 5705:
        case 5710:
        case 5715:
        case 5720:
        case 5734:
        case 5735:
        case 5752:
        case 5753:
        case 5754:
        case 5755:
        case 5756:
        case 5757:
        case 5758:
        case 5760:
        case 5783:
        case 5784:
        case 5785:
        case 5786:
        case 5787:
        case 5788:
        case 5789:
        case 5790:
            return true;
        default:
            return it.origin == 0 || it.origin == 2;  // drop-ish; логируем всё acquired
    }
}

}  // namespace

int main(int argc, char** argv) {
    // tf2_premium_farm_run <root> <login> [idle_seconds]
    const std::string root = argc >= 2 ? argv[1] : "pack_import/work/tf2_keys_check";
    const std::string login = argc >= 3 ? argv[2] : "dhywindd64lfu";
    const int idle_seconds = argc >= 4 ? std::atoi(argv[3]) : 120;

    (void)market_load_item_nameids(root + "/tf2_item_names.json");
    (void)market_load_item_nameids(root + "/../tf2_item_names.json");
    market_set_item_nameid("Mann Co. Supply Crate Key", "1");
    market_set_item_nameid("Tour of Duty Ticket", "20");

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(12));
    if (!work) {
        std::cerr << login << ": lease failed\n";
        return EXIT_FAILURE;
    }
    auto signed_in = authorize(*work, proxies, 5, std::chrono::seconds(12));
    if (!signed_in) {
        std::cerr << login << ": sign_in [" << signed_in.error().step << "] " << signed_in.error().message << '\n';
        return EXIT_FAILURE;
    }
    std::cout << login << ": signed_in steam_id="
              << (work->session().login_result ? work->session().login_result->steam_id : "?") << '\n';

    // --- 1) Sell 1 TF2 key ---
    auto inv = work->session().fetch_inventory(work->proxy_value(), 440, "2", false);
    if (!inv) {
        std::cerr << login << ": inv440 [" << inv.error().step << "] " << inv.error().message << '\n';
        return EXIT_FAILURE;
    }
    const InventoryItem* key = nullptr;
    int key_count = 0;
    int ticket_count = 0;
    for (const auto& it : inv->items) {
        if (is_tf2_key(it)) {
            ++key_count;
            if (!key) key = &it;
        }
        if (is_ticket(it)) ++ticket_count;
    }
    std::cout << login << ": inv440 items=" << inv->items.size() << " keys=" << key_count
              << " tickets=" << ticket_count << '\n';

    if (ticket_count == 0) {
        if (!key) {
            std::cerr << login << ": нет ключа и нет билета\n";
            return EXIT_FAILURE;
        }

        auto wallet = work->session().fetch_wallet(work->proxy_value());
        if (!wallet) {
            std::cerr << login << ": wallet [" << wallet.error().step << "] " << wallet.error().message << '\n';
            return EXIT_FAILURE;
        }
        std::cout << login << ": wallet " << wallet->currency_iso << " balance_minor=" << wallet->balance_minor
                  << '\n';

        std::string country = work->session().region;
        if (country.empty()) {
            if (auto r = work->session().fetch_region(work->proxy_value())) country = *r;
            else country = "US";
        }
        const auto& cookies = work->session().login_result->cookies;

        Market market;
        auto quote = market.price_by_highest_buy(work->proxy_value(), key->market_hash_name, 440, wallet->currency,
                                                 country, cookies);
        if (!quote) {
            std::vector<MarketItemQuantity> qty{{key->market_hash_name, 1, 440}};
            auto books =
                market.buy_books_for_quantities(work->proxy_value(), qty, wallet->currency, country, cookies);
            if (!books || books->empty() || books->front().levels.empty()) {
                std::cerr << login << ": quote/buybook fail: " << (quote ? books.error() : quote.error()) << '\n';
                return EXIT_FAILURE;
            }
            MarketQuote q;
            q.buyer_pays_minor = books->front().levels.front().buyer_pays_minor;
            q.source = "buybook";
            quote = std::move(q);
        }
        std::int64_t buyer_pays = quote->buyer_pays_minor;
        if (buyer_pays > 1) --buyer_pays;
        auto fees = market.proceeds_at_or_below(buyer_pays, wallet->fees);
        if (!fees) {
            std::cerr << login << ": fees: " << fees.error() << '\n';
            return EXIT_FAILURE;
        }
        std::cout << login << ": sell key asset=" << key->asset_id << " source=" << quote->source
                  << " buyer_minor=" << buyer_pays << " receive_minor=" << fees->receive_minor << '\n';

        auto sold = work->session().sell_item(work->proxy_value(), *key, buyer_pays, wallet->fees);
        if (!sold) {
            std::cerr << login << ": sell [" << sold.error().step << "] " << sold.error().message << '\n';
            return EXIT_FAILURE;
        }
        std::cout << login << ": listed id=" << (sold->listing_id.empty() ? "?" : sold->listing_id)
                  << " confirmed=" << (sold->confirmed ? "yes" : "no")
                  << " receive=" << sold->receive_minor << '\n';

        const std::int64_t balance_before = wallet->balance_minor;
        std::int64_t balance = balance_before;
        bool sold_filled = false;
        for (int i = 0; i < 40; ++i) {
            std::this_thread::sleep_for(std::chrono::seconds(3));
            auto w = work->session().fetch_wallet(work->proxy_value());
            if (w) {
                balance = w->balance_minor;
                std::cout << login << ": wallet_poll balance=" << balance << " pending=" << w->pending_minor
                          << '\n';
                if (balance > balance_before) {
                    sold_filled = true;
                    break;
                }
            }
        }
        if (!sold_filled && balance <= balance_before) {
            std::cerr << login << ": ключ не продался (balance=" << balance << ")\n";
            return EXIT_FAILURE;
        }

        // Community Market (Mann Co GC store не в MVP). Билет → premium.
        BuyAtAskOptions buy_opts;
        buy_opts.bid_premium_minor = 50;
        buy_opts.fill_wait = std::chrono::seconds(120);
        auto bought =
            work->session().buy_item_at_ask(work->proxy_value(), "Tour of Duty Ticket", 440, 1, buy_opts);
        if (!bought) {
            std::cerr << login << ": buy ticket [" << bought.error().step << "] " << bought.error().message << '\n';
            return EXIT_FAILURE;
        }
        std::cout << login << ": ticket order=" << bought->buy_order_id << " ask=" << bought->unit_ask_minor
                  << " qty_got=" << bought->quantity_purchased
                  << " confirmed=" << (bought->confirmed ? "yes" : "no") << '\n';
        std::this_thread::sleep_for(std::chrono::seconds(5));
    } else {
        std::cout << login << ": билет уже есть — skip sell/buy\n";
    }

    auto inv2 = work->session().fetch_inventory(work->proxy_value(), 440, "2", false);
    if (inv2) {
        int tickets = 0;
        for (const auto& it : inv2->items)
            if (is_ticket(it)) ++tickets;
        std::cout << login << ": inv440 tickets=" << tickets << " items=" << inv2->items.size() << '\n';
    }

    // --- 3) GC idle: gamesPlayed + ClientHello, слушаем itemAcquired ---
    // CM WebSocket через HTTP-прокси часто рвётся — сначала direct, потом proxy.
    std::cout << login << ": connecting TF2 GC (ждём новый Guard-код), idle " << idle_seconds << "s...\n";
    // Один путь: через тот же proxy, что и web (client token + CM).
    auto gc = work->session().connect_tf2(&work->proxy_value());
    if (!gc) {
        std::cerr << login << ": tf2_gc [" << gc.error().step << "] " << gc.error().message << '\n';
        return EXIT_FAILURE;
    }
    std::cout << login << ": GC ready backpack=" << gc->tf2().backpack().size() << '\n';

    int acquired = 0;
    int crate_like = 0;
    gc->tf2().set_on_item_acquired([&](const Tf2EconItem& item) {
        ++acquired;
        const bool crate = looks_like_crate(item);
        if (crate) ++crate_like;
        std::cout << login << ": itemAcquired id=" << item.id << " def=" << item.def_index
                  << " qty=" << item.quantity << " origin=" << item.origin << (crate ? " [crate?]" : "") << '\n';
    });
    gc->tf2().set_on_debug([&](std::string_view msg) { std::cout << login << ": tf2 " << msg << '\n'; });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(idle_seconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto ok = gc->tf2().poll(std::chrono::milliseconds(1000)); !ok) {
            std::cerr << login << ": poll [" << ok.error().step << "] " << ok.error().message << '\n';
            break;
        }
    }
    gc->tf2().stop();
    std::cout << login << ": idle done acquired=" << acquired << " crate_like=" << crate_like << '\n';
    return EXIT_SUCCESS;
}
