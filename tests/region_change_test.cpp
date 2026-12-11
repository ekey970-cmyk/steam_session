#include "db/database.h"
#include "http/proxy.h"
#include "session/account_pool.h"
#include "session/steam_session.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    // region_change_test <accounts.csv> <proxies.csv|proxy_line> <login> <cc>
    if (argc < 5) {
        std::cerr << "usage: region_change_test <accounts.csv> <proxies.csv|proxy_line> <login> <cc>\n";
        return EXIT_FAILURE;
    }
    const std::string accounts_path = argv[1];
    const std::string proxy_arg = argv[2];
    const std::string login = argv[3];
    const std::string cc = argv[4];

    AccountPool accounts;
    auto loaded = Database::load_accounts(accounts_path, accounts);
    if (!loaded) {
        std::cerr << "accounts: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    Proxy proxy;
    if (proxy_arg.find(".csv") == std::string::npos) {
        auto parsed = Proxy::from_line(proxy_arg);
        if (!parsed) {
            std::cerr << "proxy line: " << parsed.error() << '\n';
            return EXIT_FAILURE;
        }
        proxy = *parsed;
    } else {
        std::ifstream in(proxy_arg);
        std::string line;
        std::getline(in, line);  // header
        const std::string needle = "_c_" + cc + "_";
        bool found = false;
        while (std::getline(in, line)) {
            if (line.find(needle) == std::string::npos) continue;
            auto parsed = Proxy::from_line(line);
            if (!parsed) continue;
            proxy = *parsed;
            found = true;
            break;
        }
        if (!found) {
            std::cerr << "нет прокси с " << needle << " в " << proxy_arg << '\n';
            return EXIT_FAILURE;
        }
    }
    std::cout << login << ": proxy=" << proxy.host << ':' << proxy.port << " user=" << proxy.username << '\n';

    auto lease = accounts.acquire_for(login, std::chrono::seconds(10));
    if (!lease) {
        std::cerr << login << ": lease failed\n";
        return EXIT_FAILURE;
    }
    SteamSession& session = lease->session();

    if (auto ok = session.ensure_signed_in(proxy); !ok) {
        std::cerr << login << ": sign_in [" << ok.error().step << "] " << ok.error().message << '\n';
        return EXIT_FAILURE;
    }

    auto before = session.fetch_wallet(proxy);
    if (!before) {
        std::cerr << login << ": wallet_before [" << before.error().step << "] " << before.error().message << '\n';
        return EXIT_FAILURE;
    }
    std::cout << login << ": before currency=" << before->currency_iso << " balance_minor=" << before->balance_minor
              << " region=" << session.region << '\n';

    auto changed = session.change_wallet_region(proxy, cc);
    if (!changed) {
        std::cerr << login << ": change_wallet_region [" << changed.error().step << "] " << changed.error().message
                  << '\n';
        return EXIT_FAILURE;
    }
    std::cout << login << ": changed region=" << *changed << '\n';

    auto after = session.fetch_wallet(proxy);
    if (!after) {
        std::cerr << login << ": wallet_after [" << after.error().step << "] " << after.error().message << '\n';
        return EXIT_FAILURE;
    }
    std::cout << login << ": after currency=" << after->currency_iso << " balance_minor=" << after->balance_minor
              << " region=" << session.region << '\n';
    return EXIT_SUCCESS;
}
