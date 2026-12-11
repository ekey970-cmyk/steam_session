#include "db/database.h"
#include "session/work_lease.h"
#include "steam/player_bans.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

bool is_cis_currency(std::string_view iso) {
    return iso == "RUB" || iso == "UAH" || iso == "KZT" || iso == "BYN" || iso == "UZS" || iso == "AMD" ||
           iso == "AZN" || iso == "KGS" || iso == "MDL" || iso == "TJS" || iso == "TMT";
}

std::unordered_set<std::string> load_vms_logins(const fs::path& vms_dir) {
    std::unordered_set<std::string> out;
    for (const auto& ent : fs::directory_iterator(vms_dir)) {
        if (!ent.is_regular_file()) continue;
        std::ifstream in(ent.path());
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            const auto colon = line.find(':');
            if (colon == std::string::npos || colon == 0) continue;
            out.insert(line.substr(0, colon));
        }
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    // wallet_cis_scan_test <work_dir> [--jobs N] [--config path] [--vms-dir path] [--out path]
    fs::path work = "pack_import/work/cis_scan";
    fs::path config = "/home/e2key/Projects/cpp_language/steam-accs-parser/old/build-gui/config/config.cfg";
    fs::path vms_dir = "/home/e2key/Projects/cpp_language/steam-accs-parser/old/vms";
    fs::path out_csv;
    int max_workers = 80;
    bool out_set = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--jobs" && i + 1 < argc) {
            max_workers = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--config" && i + 1 < argc) {
            config = argv[++i];
            continue;
        }
        if (arg == "--vms-dir" && i + 1 < argc) {
            vms_dir = argv[++i];
            continue;
        }
        if (arg == "--out" && i + 1 < argc) {
            out_csv = argv[++i];
            out_set = true;
            continue;
        }
        if (!arg.starts_with("--")) work = arg;
    }
    if (!out_set) out_csv = work / "accounts_nonprime_cis.csv";
    if (max_workers < 1) max_workers = 1;

    auto api_key = read_steam_api_key(config);
    if (!api_key) {
        std::cerr << "api key: " << api_key.error() << '\n';
        return EXIT_FAILURE;
    }

    const auto primes = load_vms_logins(vms_dir);
    std::cout << "vms primes=" << primes.size() << '\n';

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(work, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "pool=" << accounts.size() << " proxies=" << proxies.size() << '\n';

    PlayerBansOptions ban_opts;
    ban_opts.batch_size = 100;
    ban_opts.parallel_requests = 8;
    ban_opts.max_attempts = 3;
    auto split = accounts.extract_banned(*api_key, ban_opts);
    if (!split) {
        std::cerr << "extract_banned: " << split.error() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "bans checked=" << split->checked << " banned=" << split->banned_moved
              << " clean=" << split->clean_remaining << " no_steamid=" << split->skipped_no_steam_id << '\n';

    std::vector<std::string> clean_logins;
    {
        std::ifstream in(work / "accounts.csv");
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
            const std::string login = line.substr(0, comma);
            if (primes.contains(login)) continue;
            if (!accounts.contains(login)) continue;
            clean_logins.push_back(login);
        }
    }
    std::cout << "to_scan_wallets=" << clean_logins.size() << " jobs=" << max_workers << '\n';
    if (clean_logins.empty()) {
        std::cout << "TOTAL clean=0 wallet_ok=0 wallet_fail=0 cis=0\n";
        return EXIT_SUCCESS;
    }
    if (static_cast<std::size_t>(max_workers) > clean_logins.size()) {
        max_workers = static_cast<int>(clean_logins.size());
    }

    std::atomic<std::size_t> next{0};
    std::atomic<int> ok{0};
    std::atomic<int> fail{0};
    std::atomic<int> cis{0};
    std::mutex out_mutex;
    std::mutex log_mutex;
    std::ofstream out(out_csv);
    out << "login,currency_iso,balance_minor,region\n";

    // currency histogram
    std::mutex hist_mutex;
    std::unordered_map<std::string, int> currency_hist;

    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(max_workers));
    for (int w = 0; w < max_workers; ++w) {
        workers.emplace_back([&] {
            for (;;) {
                const auto i = next.fetch_add(1);
                if (i >= clean_logins.size()) return;
                const std::string& login = clean_logins[i];

                auto work_lease = acquire_work_for(accounts, proxies, login, std::chrono::seconds(20));
                if (!work_lease) {
                    std::lock_guard lock(log_mutex);
                    std::cout << login << ": lease failed\n";
                    ++fail;
                    continue;
                }
                if (auto signed_in = authorize(*work_lease, proxies, 4, std::chrono::seconds(12)); !signed_in) {
                    std::lock_guard lock(log_mutex);
                    std::cout << login << ": sign_in [" << signed_in.error().step << "] "
                              << signed_in.error().message << '\n';
                    ++fail;
                    continue;
                }
                auto wallet = work_lease->session().fetch_wallet(work_lease->proxy_value());
                if (!wallet) {
                    std::lock_guard lock(log_mutex);
                    std::cout << login << ": wallet [" << wallet.error().step << "] " << wallet.error().message
                              << '\n';
                    ++fail;
                    continue;
                }
                ++ok;
                const bool hit = is_cis_currency(wallet->currency_iso);
                if (hit) ++cis;
                {
                    std::lock_guard lock(hist_mutex);
                    currency_hist[wallet->currency_iso.empty() ? "?" : wallet->currency_iso] += 1;
                }
                if (hit) {
                    std::lock_guard lock(out_mutex);
                    out << login << ',' << wallet->currency_iso << ',' << wallet->balance_minor << ','
                        << work_lease->session().region << '\n';
                }
                {
                    std::lock_guard lock(log_mutex);
                    std::cout << login << ": " << wallet->currency_iso << " balance_minor=" << wallet->balance_minor
                              << (hit ? " CIS" : "") << '\n';
                }
            }
        });
    }
    for (auto& t : workers) t.join();

    {
        std::vector<std::pair<std::string, int>> sorted(currency_hist.begin(), currency_hist.end());
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::cout << "currency_hist:";
        for (const auto& [iso, n] : sorted) std::cout << ' ' << iso << '=' << n;
        std::cout << '\n';
    }
    std::cout << "TOTAL clean=" << clean_logins.size() << " wallet_ok=" << ok.load() << " wallet_fail=" << fail.load()
              << " cis=" << cis.load() << " out=" << out_csv << '\n';
    return EXIT_SUCCESS;
}
