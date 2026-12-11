#include "db/database.h"
#include "http/http_client.h"
#include "http/proxy.h"
#include "session/account_pool.h"
#include "session/steam_session.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {
std::string cookie_header(const std::map<std::string, std::string>& jar) {
    std::string out;
    for (const auto& [k, v] : jar) {
        if (!out.empty()) out += "; ";
        out += k + "=" + v;
    }
    return out;
}
}  // namespace

int main(int argc, char** argv) {
    // region_change_capture <accounts.csv> <proxies.csv> <login> <cc> [outdir]
    if (argc < 5) {
        std::cerr << "usage: region_change_capture <accounts.csv> <proxies.csv> <login> <cc> [outdir]\n";
        return EXIT_FAILURE;
    }
    const fs::path outdir = argc >= 6 ? fs::path(argv[5]) : fs::path("pack_import/work/cis_scan/region_capture");
    fs::create_directories(outdir);

    AccountPool accounts;
    if (auto loaded = Database::load_accounts(argv[1], accounts); !loaded) {
        std::cerr << loaded.error() << '\n';
        return EXIT_FAILURE;
    }
    Proxy proxy;
    {
        std::ifstream in(argv[2]);
        std::string line;
        std::getline(in, line);
        const std::string needle = std::string("_c_") + argv[4] + "_";
        bool found = false;
        while (std::getline(in, line)) {
            if (line.find(needle) == std::string::npos) continue;
            auto p = Proxy::from_line(line);
            if (!p) continue;
            proxy = *p;
            found = true;
            break;
        }
        if (!found) {
            std::cerr << "no proxy for " << needle << '\n';
            return EXIT_FAILURE;
        }
    }

    auto lease = accounts.acquire_for(argv[3], std::chrono::seconds(20));
    if (!lease) {
        std::cerr << "lease failed\n";
        return EXIT_FAILURE;
    }
    auto& session = lease->session();
    if (auto ok = session.ensure_signed_in(proxy); !ok) {
        std::cerr << "sign_in [" << ok.error().step << "] " << ok.error().message << '\n';
        return EXIT_FAILURE;
    }
    auto& jar = session.login_result->cookies;
    if (!session.login_result->session_id.empty()) jar["sessionid"] = session.login_result->session_id;
    const std::string sid = !session.login_result->steam_id.empty() ? session.login_result->steam_id : session.steam_id;
    jar["steamLoginSecure"] = sid + "%7C%7C" + session.login_result->access_token;

    {
        std::ofstream c(outdir / "cookies.txt");
        for (const auto& [k, v] : jar) {
            if (k == "steamLoginSecure" || k.find("token") != std::string::npos) {
                c << k << "=<redacted len=" << v.size() << ">\n";
            } else {
                c << k << '=' << v << '\n';
            }
        }
    }

    auto unescape_amp = [](std::string s) {
        for (;;) {
            auto p = s.find("&amp;");
            if (p == std::string::npos) break;
            s.replace(p, 5, "&");
        }
        return s;
    };

    std::ofstream hits(outdir / "hits.txt");
    std::regex re_src("src=\"([^\"]+)\"", std::regex::icase);
    std::regex re_hit("usercountrycurrency|setcountry|ChangeUserCountry|SetCountry|wallet_country|countrycurrency",
                      std::regex::icase);

    const std::vector<std::pair<std::string, std::string>> pages = {
        {"redeemwalletcode", "https://store.steampowered.com/account/redeemwalletcode"},
        {"addfunds", "https://store.steampowered.com/steamaccount/addfunds"},
        {"account", "https://store.steampowered.com/account/"},
        {"cart", "https://store.steampowered.com/cart"},
    };

    int saved = 0;
    std::vector<std::string> to_fetch;
    for (const auto& [name, url] : pages) {
        HttpRequest req;
        req.method = "GET";
        req.url = url;
        req.proxy = proxy;
        req.timeout_seconds = 30;
        req.connect_timeout_seconds = 10;
        req.headers = {
            {"User-Agent",
             "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"},
            {"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
            {"Cookie", cookie_header(jar)},
            {"Referer", "https://store.steampowered.com/account/"},
        };
        auto page = http_send(req);
        std::cout << name << " HTTP " << page.status << " bytes=" << page.body.size()
                  << " err=" << page.transport_error << '\n';
        {
            std::ofstream f(outdir / (name + ".html"));
            f << page.body;
        }
        hits << "==== " << name << " ====\n";
        if (std::regex_search(page.body, re_hit)) hits << "html_body_has_country_markers\n";
        // dump matching HTML lines
        {
            std::istringstream iss(page.body);
            std::string line;
            int ln = 0;
            while (std::getline(iss, line)) {
                ++ln;
                if (!std::regex_search(line, re_hit)) continue;
                if (line.size() > 500) line = line.substr(0, 500) + "...";
                hits << "HTML L" << ln << ": " << line << '\n';
            }
        }
        for (std::sregex_iterator it(page.body.begin(), page.body.end(), re_src), end; it != end; ++it) {
            std::string src = unescape_amp((*it)[1].str());
            if (src.starts_with("//")) src = "https:" + src;
            else if (src.starts_with("/")) src = "https://store.steampowered.com" + src;
            hits << "script " << src << '\n';
            if (src.find(".js") != std::string::npos || src.find("javascript") != std::string::npos) {
                to_fetch.push_back(src);
            }
        }
    }

    // unique urls
    std::sort(to_fetch.begin(), to_fetch.end());
    to_fetch.erase(std::unique(to_fetch.begin(), to_fetch.end()), to_fetch.end());

    for (const auto& url : to_fetch) {
        HttpRequest js;
        js.method = "GET";
        js.url = url;
        js.proxy = proxy;
        js.timeout_seconds = 25;
        js.connect_timeout_seconds = 8;
        js.headers = {
            {"User-Agent",
             "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"},
            {"Cookie", cookie_header(jar)},
            {"Referer", "https://store.steampowered.com/steamaccount/addfunds"},
        };
        auto resp = http_send(js);
        if (resp.status < 200 || resp.status >= 300 || resp.body.empty()) continue;
        if (!std::regex_search(resp.body, re_hit)) continue;
        std::string name = "js_" + std::to_string(saved++) + ".js";
        {
            std::ofstream f(outdir / name);
            f << resp.body;
        }
        hits << "MATCH " << url << " -> " << name << " size=" << resp.body.size() << '\n';
        std::cout << "match js " << url << " size=" << resp.body.size() << '\n';
        std::istringstream iss(resp.body);
        std::string line;
        int ln = 0;
        while (std::getline(iss, line)) {
            ++ln;
            if (!std::regex_search(line, re_hit)) continue;
            if (line.size() > 500) line = line.substr(0, 500) + "...";
            hits << "  L" << ln << ": " << line << '\n';
        }
    }
    std::cout << "saved matches=" << saved << " out=" << outdir << '\n';
    return EXIT_SUCCESS;
}
