
#include "db/database.h"
#include "http/http_client.h"
#include "http/proxy.h"
#include "session/account_pool.h"
#include "session/steam_session.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

// Minimal duplicate of session helpers via public API only — probe raw HttpClient using session cookies.

int main(int argc, char** argv) {
    if (argc < 5) {
        std::cerr << "usage: region_change_probe <accounts.csv> <proxies.csv> <login> <cc>\n";
        return EXIT_FAILURE;
    }
    AccountPool accounts;
    if (auto loaded = Database::load_accounts(argv[1], accounts); !loaded) {
        std::cerr << loaded.error() << '\n';
        return EXIT_FAILURE;
    }
    Proxy proxy;
    {
        std::ifstream in(argv[2]);
        std::string line; std::getline(in, line);
        const std::string needle = std::string("_c_") + argv[4] + "_";
        bool found=false;
        while (std::getline(in, line)) {
            if (line.find(needle)==std::string::npos) continue;
            auto p = Proxy::from_line(line);
            if (!p) continue;
            proxy=*p; found=true; break;
        }
        if (!found) { std::cerr << "no proxy\n"; return EXIT_FAILURE; }
    }
    auto lease = accounts.acquire_for(argv[3], std::chrono::seconds(15));
    if (!lease) { std::cerr << "lease\n"; return EXIT_FAILURE; }
    auto& s = lease->session();
    if (auto ok=s.ensure_signed_in(proxy); !ok) {
        std::cerr << "sign_in " << ok.error().message << '\n'; return EXIT_FAILURE;
    }
    auto w = s.fetch_wallet(proxy);
    if (w) std::cout << "wallet " << w->currency_iso << " bal=" << w->balance_minor << " region=" << s.region << '\n';

    // Force change_wallet_region and also dump Allow via manual attempts printed inside method for now.
    auto ch = s.change_wallet_region(proxy, argv[4]);
    if (!ch) std::cout << "change fail [" << ch.error().step << "] " << ch.error().message << '\n';
    else std::cout << "change ok " << *ch << '\n';
    return 0;
}
