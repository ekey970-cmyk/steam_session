#include "db/database.h"
#include "session/work_lease.h"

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
#include <vector>

namespace fs = std::filesystem;

namespace {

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

std::vector<std::string> load_logins(const fs::path& path) {
    std::vector<std::string> logins;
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
        logins.push_back(line.substr(0, comma));
    }
    return logins;
}

}  // namespace

int main(int argc, char** argv) {
    // prime_filter_test <root> [--jobs N] [--out nonprime.csv] [--prime-out prime.csv] [--fail-out fail.csv]
    const fs::path root = argc >= 2 ? fs::path(argv[1]) : fs::path("testdata");
    int max_workers = 500;
    fs::path out_nonprime = root / "accounts_nonprime.csv";
    fs::path out_prime = root / "accounts_prime.csv";
    fs::path out_fail = root / "accounts_prime_failed.csv";

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--jobs" && i + 1 < argc) {
            max_workers = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--out" && i + 1 < argc) {
            out_nonprime = argv[++i];
            continue;
        }
        if (arg == "--prime-out" && i + 1 < argc) {
            out_prime = argv[++i];
            continue;
        }
        if (arg == "--fail-out" && i + 1 < argc) {
            out_fail = argv[++i];
            continue;
        }
    }

    const auto csv_by_login = load_csv_lines(root / "accounts.csv");
    auto logins = load_logins(root / "accounts.csv");
    if (logins.empty()) {
        std::cerr << "no accounts in " << (root / "accounts.csv") << '\n';
        return EXIT_FAILURE;
    }
    if (max_workers <= 0) max_workers = static_cast<int>(logins.size());
    if (static_cast<std::size_t>(max_workers) > logins.size()) max_workers = static_cast<int>(logins.size());

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(root, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    std::cout << "prime filter accounts=" << logins.size() << " jobs=" << max_workers
              << " proxies=" << proxies.size() << '\n';

    std::atomic<int> ok_prime{0};
    std::atomic<int> ok_nonprime{0};
    std::atomic<int> failed{0};
    std::atomic<std::size_t> done{0};
    std::mutex out_mutex;
    std::vector<std::string> nonprime_lines;
    std::vector<std::string> prime_lines;
    std::vector<std::string> fail_lines;
    nonprime_lines.reserve(logins.size());
    prime_lines.reserve(logins.size() / 2);
    fail_lines.reserve(logins.size() / 10);

    auto slots = std::make_shared<std::counting_semaphore<>>(max_workers);
    std::vector<std::thread> workers;
    workers.reserve(logins.size());

    for (std::size_t i = 0; i < logins.size(); ++i) {
        workers.emplace_back([&, i, slots] {
            slots->acquire();
            struct Release {
                std::shared_ptr<std::counting_semaphore<>> sem;
                ~Release() { sem->release(); }
            } release{slots};

            const std::string& login = logins[i];
            if (i > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20 * static_cast<unsigned>(i % 25)));
            }

            auto work = acquire_work_for(accounts, proxies, login, std::chrono::seconds(10));
            if (!work) {
                std::lock_guard lock(out_mutex);
                fail_lines.push_back(login + ",lease_failed");
                ++failed;
                const auto n = ++done;
                if (n % 100 == 0 || n == logins.size()) {
                    std::cout << "progress " << n << "/" << logins.size() << " nonprime=" << ok_nonprime.load()
                              << " prime=" << ok_prime.load() << " fail=" << failed.load() << '\n';
                }
                return;
            }
            auto signed_in = authorize(*work, proxies, 4, std::chrono::seconds(10));
            if (!signed_in) {
                std::lock_guard lock(out_mutex);
                fail_lines.push_back(login + ",sign_in:" + signed_in.error().step + ":" + signed_in.error().message);
                ++failed;
                const auto n = ++done;
                if (n % 100 == 0 || n == logins.size()) {
                    std::cout << "progress " << n << "/" << logins.size() << " nonprime=" << ok_nonprime.load()
                              << " prime=" << ok_prime.load() << " fail=" << failed.load() << '\n';
                }
                return;
            }

            auto prime = work->session().has_prime(work->proxy_value());
            std::lock_guard lock(out_mutex);
            const auto it = csv_by_login.find(login);
            const std::string csv_line = it == csv_by_login.end() ? login : it->second;
            if (!prime) {
                fail_lines.push_back(login + ",licenses:" + prime.error().step + ":" + prime.error().message);
                ++failed;
            } else if (*prime) {
                prime_lines.push_back(csv_line);
                ++ok_prime;
            } else {
                nonprime_lines.push_back(csv_line);
                ++ok_nonprime;
            }
            const auto n = ++done;
            if (n % 100 == 0 || n == logins.size()) {
                std::cout << "progress " << n << "/" << logins.size() << " nonprime=" << ok_nonprime.load()
                          << " prime=" << ok_prime.load() << " fail=" << failed.load() << '\n';
            }
        });
    }
    for (auto& worker : workers) worker.join();

    const std::string header =
        "login,password,shared_secret,identity_secret,email,email_pass,revocation_code,steam_id\n";
    auto write_csv = [&](const fs::path& path, const std::vector<std::string>& lines) {
        std::ofstream out(path);
        out << header;
        for (const auto& line : lines) out << line << '\n';
    };
    write_csv(out_nonprime, nonprime_lines);
    write_csv(out_prime, prime_lines);
    {
        std::ofstream out(out_fail);
        out << "login,error\n";
        for (const auto& line : fail_lines) out << line << '\n';
    }

    std::cout << "TOTAL nonprime=" << ok_nonprime.load() << " prime=" << ok_prime.load()
              << " failed=" << failed.load() << '\n';
    std::cout << "wrote " << out_nonprime << '\n';
    std::cout << "wrote " << out_prime << '\n';
    std::cout << "wrote " << out_fail << '\n';
    return ok_nonprime.load() > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
