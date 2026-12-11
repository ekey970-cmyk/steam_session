#include "db/database.h"
#include "session/work_lease.h"
#include "steam/player_bans.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace {

const std::string k_header =
    "login,password,shared_secret,identity_secret,email,email_pass,revocation_code,steam_id\n";

std::unordered_map<std::string, std::string> load_csv_lines(const fs::path& path) {
    std::unordered_map<std::string, std::string> by_login;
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
        by_login[line.substr(0, comma)] = line;
    }
    return by_login;
}

void write_csv(const fs::path& path, const std::vector<std::string>& lines) {
    std::ofstream out(path);
    out << k_header;
    for (const auto& line : lines) out << line << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    // farm_ready_filter_test <work_dir> [config.cfg] [--jobs N]
    // work_dir: accounts.csv + proxies.csv
    // Out: accounts_farm_ready.csv (prime + no bans), accounts_banned.csv,
    //      accounts_nonprime.csv, accounts_prime_failed.csv, filter_report.txt
    if (argc < 2) {
        std::cerr << "usage: farm_ready_filter_test <work_dir> [config.cfg] [--jobs N]\n";
        return EXIT_FAILURE;
    }
    const fs::path work = argv[1];
    fs::path config = "/home/e2key/Projects/cpp_language/steam-accs-parser/old/build-gui/config/config.cfg";
    int max_workers = 80;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--jobs" && i + 1 < argc) {
            max_workers = std::atoi(argv[++i]);
            continue;
        }
        if (!arg.starts_with("--")) config = arg;
    }

    auto api_key = read_steam_api_key(config);
    if (!api_key) {
        std::cerr << "api key: " << api_key.error() << '\n';
        return EXIT_FAILURE;
    }

    const auto csv_by_login = load_csv_lines(work / "accounts.csv");
    if (csv_by_login.empty()) {
        std::cerr << "no accounts in " << (work / "accounts.csv") << '\n';
        return EXIT_FAILURE;
    }

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(work, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "loaded accounts=" << accounts.size() << " proxies=" << proxies.size()
              << " csv_rows=" << csv_by_login.size() << '\n';

    PlayerBansOptions ban_opts;
    ban_opts.batch_size = 100;
    ban_opts.parallel_requests = 8;
    ban_opts.max_attempts = 4;
    auto split = accounts.extract_banned(*api_key, ban_opts);
    if (!split) {
        std::cerr << "extract_banned: " << split.error() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "bans checked=" << split->checked << " banned=" << split->banned_moved
              << " clean=" << split->clean_remaining << " no_steamid=" << split->skipped_no_steam_id
              << " req=" << split->requests << '\n';

    std::vector<std::string> banned_lines;
    std::vector<std::string> clean_logins;
    banned_lines.reserve(split->banned_moved);
    clean_logins.reserve(split->clean_remaining);

    for (const auto& [login, line] : csv_by_login) {
        if (accounts.contains(login)) {
            clean_logins.push_back(login);
        } else if (split->banned_pool.contains(login)) {
            banned_lines.push_back(line);
        }
    }
    write_csv(work / "accounts_banned.csv", banned_lines);
    {
        std::vector<std::string> clean_lines;
        clean_lines.reserve(clean_logins.size());
        for (const auto& login : clean_logins) {
            const auto it = csv_by_login.find(login);
            if (it != csv_by_login.end()) clean_lines.push_back(it->second);
        }
        write_csv(work / "accounts_clean_noban.csv", clean_lines);
    }
    std::cout << "wrote accounts_banned.csv (" << banned_lines.size() << ") accounts_clean_noban.csv ("
              << clean_logins.size() << ")\n";

    if (clean_logins.empty()) {
        std::ofstream report(work / "filter_report.txt");
        report << "banned=" << banned_lines.size() << " clean=0 prime=0 nonprime=0 failed=0\n";
        std::cout << "no clean accounts left\n";
        return EXIT_SUCCESS;
    }

    if (max_workers <= 0) max_workers = static_cast<int>(clean_logins.size());
    if (static_cast<std::size_t>(max_workers) > clean_logins.size()) {
        max_workers = static_cast<int>(clean_logins.size());
    }

    std::atomic<int> ok_prime{0};
    std::atomic<int> ok_nonprime{0};
    std::atomic<int> failed{0};
    std::atomic<std::size_t> done{0};
    std::mutex out_mutex;
    std::vector<std::string> nonprime_lines;
    std::vector<std::string> prime_lines;
    std::vector<std::string> fail_lines;
    nonprime_lines.reserve(clean_logins.size());
    prime_lines.reserve(clean_logins.size());
    fail_lines.reserve(clean_logins.size() / 10);

    auto slots = std::make_shared<std::counting_semaphore<>>(max_workers);
    std::vector<std::thread> workers;
    workers.reserve(clean_logins.size());

    std::cout << "prime check accounts=" << clean_logins.size() << " jobs=" << max_workers << '\n';
    for (std::size_t i = 0; i < clean_logins.size(); ++i) {
        workers.emplace_back([&, i, slots] {
            slots->acquire();
            struct Release {
                std::shared_ptr<std::counting_semaphore<>> sem;
                ~Release() { sem->release(); }
            } release{slots};

            const std::string& login = clean_logins[i];
            if (i > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15 * static_cast<unsigned>(i % 30)));
            }

            auto work_lease = acquire_work_for(accounts, proxies, login, std::chrono::seconds(15));
            if (!work_lease) {
                std::lock_guard lock(out_mutex);
                fail_lines.push_back(login + ",lease_failed");
                ++failed;
            } else {
                auto signed_in = authorize(*work_lease, proxies, 4, std::chrono::seconds(15));
                if (!signed_in) {
                    std::lock_guard lock(out_mutex);
                    fail_lines.push_back(login + ",sign_in:" + signed_in.error().step + ":" +
                                         signed_in.error().message);
                    ++failed;
                } else {
                    auto prime = work_lease->session().has_prime(work_lease->proxy_value());
                    std::lock_guard lock(out_mutex);
                    const auto it = csv_by_login.find(login);
                    const std::string csv_line = it == csv_by_login.end() ? login : it->second;
                    if (!prime) {
                        fail_lines.push_back(login + ",licenses:" + prime.error().step + ":" +
                                             prime.error().message);
                        ++failed;
                    } else if (*prime) {
                        prime_lines.push_back(csv_line);
                        ++ok_prime;
                    } else {
                        nonprime_lines.push_back(csv_line);
                        ++ok_nonprime;
                    }
                }
            }

            const auto n = ++done;
            if (n % 25 == 0 || n == clean_logins.size()) {
                std::cout << "progress " << n << "/" << clean_logins.size() << " prime=" << ok_prime.load()
                          << " nonprime=" << ok_nonprime.load() << " fail=" << failed.load() << '\n';
            }
        });
    }
    for (auto& worker : workers) worker.join();

    write_csv(work / "accounts_farm_ready.csv", prime_lines);
    write_csv(work / "accounts_nonprime.csv", nonprime_lines);
    {
        std::ofstream out(work / "accounts_prime_failed.csv");
        out << "login,error\n";
        for (const auto& line : fail_lines) out << line << '\n';
    }
    // Working set for farm: overwrite accounts.csv with farm-ready primes.
    write_csv(work / "accounts.csv", prime_lines);

    {
        std::ofstream report(work / "filter_report.txt");
        report << "input_csv=" << csv_by_login.size() << '\n'
               << "banned=" << banned_lines.size() << '\n'
               << "clean_noban=" << clean_logins.size() << '\n'
               << "prime_farm_ready=" << ok_prime.load() << '\n'
               << "nonprime=" << ok_nonprime.load() << '\n'
               << "prime_check_failed=" << failed.load() << '\n';
    }

    std::cout << "TOTAL banned=" << banned_lines.size() << " clean=" << clean_logins.size()
              << " farm_ready_prime=" << ok_prime.load() << " nonprime=" << ok_nonprime.load()
              << " failed=" << failed.load() << '\n';
    std::cout << "wrote " << (work / "accounts_farm_ready.csv") << " and replaced accounts.csv\n";
    return EXIT_SUCCESS;
}
