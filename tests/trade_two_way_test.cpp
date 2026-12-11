#include "db/database.h"
#include "session/work_lease.h"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

const InventoryItem* first_tradable(const InventorySnapshot& inv) {
    for (const auto& item : inv.items) {
        if (item.tradable && !item.trade_protected && !item.asset_id.empty() && item.app_id != 0 &&
            !item.context_id.empty()) {
            return &item;
        }
    }
    return nullptr;
}

void print_item(const char* label, const InventoryItem& item) {
    std::cout << label << " hash=[" << item.market_hash_name << "] app=" << item.app_id
              << " ctx=" << item.context_id << " asset=" << item.asset_id
              << " tradable=" << (item.tradable ? "yes" : "no")
              << " protected=" << (item.trade_protected ? "yes" : "no") << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    // trade_two_way_test <root> <login_abeu> <login_partner>
    const std::string root = argc >= 2 ? argv[1] : "testdata";
    const std::string login_abeu = argc >= 3 ? argv[2] : "abeu96nivbl";
    const std::string login_partner = argc >= 4 ? argv[3] : "";

    if (login_partner.empty()) {
        std::cerr << "usage: trade_two_way_test <root> <abeu_login> <partner_login>\n";
        return EXIT_FAILURE;
    }

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    auto work_abeu = acquire_work_for(accounts, proxies, login_abeu, std::chrono::seconds(12));
    if (!work_abeu) {
        std::cerr << login_abeu << ": lease failed\n";
        return EXIT_FAILURE;
    }
    auto work_partner = acquire_work_for(accounts, proxies, login_partner, std::chrono::seconds(12));
    if (!work_partner) {
        std::cerr << login_partner << ": lease failed\n";
        return EXIT_FAILURE;
    }

    if (auto ok = authorize(*work_abeu, proxies, 4, std::chrono::seconds(10)); !ok) {
        std::cerr << login_abeu << ": sign_in [" << ok.error().step << "] " << ok.error().message << '\n';
        return EXIT_FAILURE;
    }
    if (auto ok = authorize(*work_partner, proxies, 4, std::chrono::seconds(10)); !ok) {
        std::cerr << login_partner << ": sign_in [" << ok.error().step << "] " << ok.error().message << '\n';
        return EXIT_FAILURE;
    }

    auto& abeu = work_abeu->session();
    auto& partner = work_partner->session();
    const auto& proxy_abeu = work_abeu->proxy_value();
    const auto& proxy_partner = work_partner->proxy_value();

    // Снимаем TF2 и CS2 инвентари — ищем любой tradable без hold.
    auto load_inv = [&](SteamSession& session, const Proxy& proxy, const char* who) -> bool {
        InventorySnapshot merged;
        for (const auto& [app, ctx] : {std::pair{440u, std::string{"2"}}, {730u, std::string{"2"}}}) {
            auto inv = session.fetch_inventory(proxy, app, ctx, false);
            if (!inv) {
                std::cout << who << ": inv " << app << " [" << inv.error().step << "] " << inv.error().message
                          << '\n';
                continue;
            }
            std::cout << who << ": inv app=" << app << " items=" << inv->items.size() << '\n';
            for (auto& item : inv->items) merged.items.push_back(std::move(item));
        }
        session.inventory = std::move(merged);
        return session.inventory && !session.inventory->items.empty();
    };

    (void)load_inv(abeu, proxy_abeu, login_abeu.c_str());
    (void)load_inv(partner, proxy_partner, login_partner.c_str());

    if (!partner.inventory) {
        std::cerr << login_partner << ": нет инвентаря\n";
        return EXIT_FAILURE;
    }
    const InventoryItem* partner_item = first_tradable(*partner.inventory);
    if (!partner_item) {
        std::cerr << login_partner << ": нет tradable предмета (всё под hold?)\n";
        for (const auto& it : partner.inventory->items) {
            if (!it.market_hash_name.empty()) {
                std::cout << "  cand " << it.market_hash_name << " tradable=" << it.tradable
                          << " protected=" << it.trade_protected << '\n';
            }
        }
        return EXIT_FAILURE;
    }
    print_item("partner_item", *partner_item);

    // --- 1) partner → abeu (односторонний give) ---
    std::cout << "\n=== DIR1: " << login_partner << " даёт → " << login_abeu << " ===\n";
    {
        std::vector<InventoryItem> give = {*partner_item};
        auto traded = partner.trade_with(proxy_partner, abeu, proxy_abeu, give, {});
        if (!traded) {
            std::cerr << "DIR1 FAIL [" << traded.error().step << "] " << traded.error().message << '\n';
            return EXIT_FAILURE;
        }
        std::cout << "DIR1 OK offer=" << traded->trade_offer_id << " trade=" << traded->trade_id
                  << " sender_conf=" << (traded->sender_confirmed ? "yes" : "no")
                  << " recv_conf=" << (traded->receiver_confirmed ? "yes" : "no") << '\n';
    }

    // Обновим инвентарь партнёра — нужен другой предмет для dir2 (или тот же аккаунт, другой asset).
    (void)load_inv(partner, proxy_partner, login_partner.c_str());
    const InventoryItem* partner_item2 = first_tradable(*partner.inventory);
    if (!partner_item2) {
        std::cerr << "DIR2 skip: у партнёра больше нет tradable после DIR1\n";
        return EXIT_SUCCESS;
    }
    print_item("partner_item2", *partner_item2);

    // --- 2) abeu запрашивает у partner (receive) ---
    std::cout << "\n=== DIR2: " << login_abeu << " запрашивает у " << login_partner << " ===\n";
    {
        std::vector<InventoryItem> receive = {*partner_item2};
        auto traded = abeu.trade_with(proxy_abeu, partner, proxy_partner, {}, receive);
        if (!traded) {
            std::cerr << "DIR2 FAIL [" << traded.error().step << "] " << traded.error().message << '\n';
            return EXIT_FAILURE;
        }
        std::cout << "DIR2 OK offer=" << traded->trade_offer_id << " trade=" << traded->trade_id
                  << " sender_conf=" << (traded->sender_confirmed ? "yes" : "no")
                  << " recv_conf=" << (traded->receiver_confirmed ? "yes" : "no") << '\n';
    }

    std::cout << "BOTH DIRECTIONS OK\n";
    return EXIT_SUCCESS;
}
