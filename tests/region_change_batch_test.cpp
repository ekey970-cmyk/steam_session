#include "db/database.h"
#include "session/work_lease.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::vector<std::string> load_logins(const fs::path& path) {
    std::vector<std::string> out;
    std::ifstream in(path);
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (first) {
            first = false;
            if (line.starts_with("login,")) continue;
        }
        const auto comma = line.find(',');
        if (comma == std::string::npos || comma == 0) continue;
        out.push_back(line.substr(0, comma));
    }
    return out;
}

std::string csv_escape(std::string_view value) {
    std::string out;
    out.push_back('"');
    for (char ch : value) {
        if (ch == '"') out += "\"\"";
        else out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    // region_change_batch_test <work_dir> <cc> [--jobs N]
    fs::path work = "pack_import/work/cis_scan/region_change_inr";
    std::string cc = "UA";
    int max_workers = 80;

    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--jobs" && i + 1 < argc) {
            max_workers = std::atoi(argv[++i]);
            continue;
        }
        if (!arg.starts_with("--")) positional.push_back(arg);
    }
    if (!positional.empty()) work = positional[0];
    if (positional.size() >= 2) cc = positional[1];
    for (char& ch : cc) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (max_workers < 1) max_workers = 1;

    auto logins = load_logins(work / "accounts.csv");
    if (logins.empty()) {
        std::cerr << "нет аккаунтов в " << (work / "accounts.csv") << '\n';
        return EXIT_FAILURE;
    }

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(work, accounts, proxies);
    if (!loaded) {
        std::cerr << "import: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "accounts=" << logins.size() << " pool=" << accounts.size() << " proxies=" << proxies.size()
              << " cc=" << cc << " jobs=" << max_workers << '\n';

    if (static_cast<std::size_t>(max_workers) > logins.size()) max_workers = static_cast<int>(logins.size());

    std::atomic<std::size_t> next{0};
    std::atomic<int> ok{0};
    std::atomic<int> fail{0};
    std::atomic<int> already{0};
    std::mutex log_mutex;
    std::mutex out_mutex;
    std::ofstream ok_out(work / ("changed_to_" + cc + ".csv"));
    std::ofstream fail_out(work / ("failed_" + cc + ".csv"));
    ok_out << "login,currency_iso,balance_minor,region\n";
    fail_out << "login,step,message\n";

    const auto wall0 = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(max_workers));
    for (int w = 0; w < max_workers; ++w) {
        workers.emplace_back([&] {
            for (;;) {
                const auto i = next.fetch_add(1);
                if (i >= logins.size()) return;
                const std::string& login = logins[i];

                auto work_lease = acquire_work_for(accounts, proxies, login, std::chrono::seconds(25));
                if (!work_lease) {
                    {
                        std::lock_guard lock(log_mutex);
                        std::cout << login << ": lease failed\n";
                    }
                    ++fail;
                    std::lock_guard o(out_mutex);
                    fail_out << login << ",lease,failed\n";
                    continue;
                }
                if (auto signed_in = authorize(*work_lease, proxies, 4, std::chrono::seconds(15)); !signed_in) {
                    {
                        std::lock_guard lock(log_mutex);
                        std::cout << login << ": sign_in [" << signed_in.error().step << "] "
                                  << signed_in.error().message << '\n';
                    }
                    ++fail;
                    std::lock_guard o(out_mutex);
                    fail_out << login << ",sign_in," << csv_escape(signed_in.error().message) << '\n';
                    continue;
                }

                auto& session = work_lease->session();
                const Proxy& proxy = work_lease->proxy_value();

                auto before = session.fetch_wallet(proxy);
                if (before && before->currency_iso == "UAH" && cc == "UA") {
                    ++already;
                    {
                        std::lock_guard lock(log_mutex);
                        std::cout << login << ": already UAH\n";
                    }
                    std::lock_guard o(out_mutex);
                    ok_out << login << ",UAH," << before->balance_minor << ',' << session.region << '\n';
                    continue;
                }

                auto changed = session.change_wallet_region(proxy, cc);
                if (!changed) {
                    {
                        std::lock_guard lock(log_mutex);
                        std::cout << login << ": FAIL [" << changed.error().step << "] " << changed.error().message
                                  << '\n';
                    }
                    ++fail;
                    std::lock_guard o(out_mutex);
                    fail_out << login << ',' << changed.error().step << ',' << csv_escape(changed.error().message)
                             << '\n';
                    continue;
                }

                auto after = session.fetch_wallet(proxy);
                const std::string cur = after ? after->currency_iso : "?";
                const std::int64_t bal = after ? after->balance_minor : -1;
                {
                    std::lock_guard lock(log_mutex);
                    std::cout << login << ": OK region=" << *changed << " currency=" << cur << '\n';
                }
                if (cc == "UA" && cur != "UAH") {
                    ++fail;
                    std::lock_guard o(out_mutex);
                    fail_out << login << ",verify,currency=" << cur << '\n';
                    continue;
                }
                ++ok;
                std::lock_guard o(out_mutex);
                ok_out << login << ',' << cur << ',' << bal << ',' << *changed << '\n';
            }
        });
    }
    for (auto& t : workers) t.join();

    const auto wall_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wall0).count();
    std::cout << "TOTAL ok=" << ok.load() << " already=" << already.load() << " fail=" << fail.load()
              << " wall_ms=" << wall_ms << '\n';
    return (ok.load() + already.load()) > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
