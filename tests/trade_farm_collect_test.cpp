#include "db/database.h"
#include "session/work_lease.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct CsvAccount {
    std::string login;
    std::string line;
};

std::vector<CsvAccount> load_csv_accounts(const fs::path& path) {
    std::vector<CsvAccount> out;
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
        out.push_back(CsvAccount{line.substr(0, comma), line});
    }
    return out;
}

std::string find_csv_line(const fs::path& path, std::string_view login) {
    for (const auto& row : load_csv_accounts(path)) {
        if (row.login == login) return row.line;
    }
    return {};
}

std::vector<InventoryItem> collect_tradable(SteamSession& session, const Proxy& proxy) {
    std::vector<InventoryItem> out;
    for (const auto& [app, ctx] : {std::pair{730u, std::string{"2"}}, {440u, std::string{"2"}}}) {
        auto inv = session.fetch_inventory(proxy, app, ctx, /*include_trade_protected=*/false);
        if (!inv) continue;
        for (auto& item : inv->items) {
            if (item.tradable && !item.trade_protected && !item.asset_id.empty() && item.app_id != 0 &&
                !item.context_id.empty()) {
                out.push_back(std::move(item));
            }
        }
    }
    return out;
}

struct LoadedPlan {
    std::vector<std::string> receivers;
    std::vector<std::vector<std::string>> packs;
};

std::optional<LoadedPlan> load_plan_file(const fs::path& path) {
    std::ifstream in(path);
    if (!in) return std::nullopt;
    LoadedPlan plan;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // RECV[i]=login senders=N : a b c
        if (!line.starts_with("RECV[")) continue;
        const auto eq = line.find('=');
        const auto space = line.find(' ', eq + 1);
        if (eq == std::string::npos || space == std::string::npos) continue;
        const std::string recv = line.substr(eq + 1, space - eq - 1);
        const auto colon = line.find(':');
        std::vector<std::string> senders;
        if (colon != std::string::npos) {
            std::size_t i = colon + 1;
            while (i < line.size()) {
                while (i < line.size() && line[i] == ' ') ++i;
                if (i >= line.size()) break;
                std::size_t j = i;
                while (j < line.size() && line[j] != ' ') ++j;
                senders.push_back(line.substr(i, j - i));
                i = j;
            }
        }
        plan.receivers.push_back(recv);
        plan.packs.push_back(std::move(senders));
    }
    if (plan.receivers.empty()) return std::nullopt;
    return plan;
}

bool is_rate_limit_trade_error(const LoginFailure& err) {
    return err.step == "create_offer" &&
           (err.message.find("(15)") != std::string::npos || err.message.find("try again later") != std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
    // trade_farm_collect_test [work_dir] [--plan plan.txt] [--receivers N] [--pack N] [--delay-ms N] [--seed N]
    // work_dir: accounts_prime.csv, accounts_nonprime.csv, proxies.csv [, accounts_extra.csv]
    // --plan: повторить ту же сетку сборщиков/пачек (доотправка).
    fs::path work = "pack_import/work";
    fs::path plan_path;
    int receiver_count = 35;
    int pack_size_hint = 10;  // целевой размер пачки (фактически primes/receivers)
    int delay_ms = 10000;
    std::uint64_t seed = static_cast<std::uint64_t>(
        std::chrono::system_clock::now().time_since_epoch().count());
    const std::string forced_receiver = "abeu96nivbl";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--receivers" && i + 1 < argc) {
            receiver_count = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--pack" && i + 1 < argc) {
            pack_size_hint = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--delay-ms" && i + 1 < argc) {
            delay_ms = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--seed" && i + 1 < argc) {
            seed = static_cast<std::uint64_t>(std::strtoull(argv[++i], nullptr, 10));
            continue;
        }
        if (arg == "--plan" && i + 1 < argc) {
            plan_path = argv[++i];
            continue;
        }
        if (!arg.starts_with("--")) work = arg;
    }
    if (receiver_count < 1) receiver_count = 1;
    if (pack_size_hint < 1) pack_size_hint = 10;
    if (delay_ms < 0) delay_ms = 0;

    const auto primes = load_csv_accounts(work / "accounts_prime.csv");
    auto nonprimes = load_csv_accounts(work / "accounts_nonprime.csv");
    if (primes.empty()) {
        std::cerr << "нет accounts_prime.csv в " << work << '\n';
        return EXIT_FAILURE;
    }

    // abeu может быть не в пачках — подтянуть из testdata/fulldata/extra.
    std::string abeu_line = find_csv_line(work / "accounts_nonprime.csv", forced_receiver);
    if (abeu_line.empty()) abeu_line = find_csv_line(work / "accounts_prime.csv", forced_receiver);
    if (abeu_line.empty()) abeu_line = find_csv_line(work / "accounts_extra.csv", forced_receiver);
    if (abeu_line.empty()) abeu_line = find_csv_line("testdata/accounts.csv", forced_receiver);
    if (abeu_line.empty()) abeu_line = find_csv_line("fulldata/accounts.csv", forced_receiver);
    if (abeu_line.empty()) {
        std::cerr << "не найден " << forced_receiver << " ни в work, ни в testdata/fulldata\n";
        return EXIT_FAILURE;
    }

    std::mt19937_64 rng(seed);
    std::vector<CsvAccount> receivers;
    std::vector<std::vector<std::string>> packs;
    int n_recv = 0;

    auto resolve_line = [&](const std::string& login) -> std::string {
        if (login == forced_receiver && !abeu_line.empty()) return abeu_line;
        for (const auto& p : primes)
            if (p.login == login) return p.line;
        for (const auto& p : nonprimes)
            if (p.login == login) return p.line;
        auto extra = find_csv_line(work / "accounts_extra.csv", login);
        if (!extra.empty()) return extra;
        extra = find_csv_line("testdata/accounts.csv", login);
        if (!extra.empty()) return extra;
        return find_csv_line("fulldata/accounts.csv", login);
    };

    if (!plan_path.empty()) {
        auto loaded_plan = load_plan_file(plan_path);
        if (!loaded_plan) {
            std::cerr << "не прочитать plan: " << plan_path << '\n';
            return EXIT_FAILURE;
        }
        n_recv = static_cast<int>(loaded_plan->receivers.size());
        packs = std::move(loaded_plan->packs);
        receivers.reserve(static_cast<std::size_t>(n_recv));
        for (const auto& login : loaded_plan->receivers) {
            const auto line = resolve_line(login);
            if (line.empty()) {
                std::cerr << "в CSV нет ресивера из plan: " << login << '\n';
                return EXIT_FAILURE;
            }
            receivers.push_back(CsvAccount{login, line});
        }
        std::cout << "plan loaded " << plan_path << " receivers=" << n_recv << " delay_ms=" << delay_ms << '\n';
    } else {
        // Ресиверы: abeu + (N-1) случайных nonprime (не из primes).
        std::vector<CsvAccount> receiver_pool;
        receiver_pool.reserve(nonprimes.size());
        for (auto& row : nonprimes) {
            if (row.login == forced_receiver) continue;
            bool is_prime = false;
            for (const auto& p : primes) {
                if (p.login == row.login) {
                    is_prime = true;
                    break;
                }
            }
            if (!is_prime) receiver_pool.push_back(std::move(row));
        }
        std::shuffle(receiver_pool.begin(), receiver_pool.end(), rng);

        receivers.push_back(CsvAccount{forced_receiver, abeu_line});
        for (std::size_t i = 0; i < receiver_pool.size() && static_cast<int>(receivers.size()) < receiver_count;
             ++i) {
            receivers.push_back(receiver_pool[i]);
        }
        if (static_cast<int>(receivers.size()) < receiver_count) {
            std::cerr << "мало nonprime для ресиверов: есть " << receivers.size() << " нужно " << receiver_count
                      << '\n';
            return EXIT_FAILURE;
        }

        std::vector<CsvAccount> farm = primes;
        std::shuffle(farm.begin(), farm.end(), rng);
        n_recv = static_cast<int>(receivers.size());
        packs.assign(static_cast<std::size_t>(n_recv), {});
        for (std::size_t i = 0; i < farm.size(); ++i) {
            packs[i % static_cast<std::size_t>(n_recv)].push_back(farm[i].login);
        }
    }

    // Рабочий CSV: primes + receivers.
    const fs::path run_dir = work / "farm_collect_run";
    fs::create_directories(run_dir);
    {
        std::ofstream out(run_dir / "accounts.csv");
        out << "login,password,shared_secret,identity_secret,email,email_pass,revocation_code,steam_id\n";
        for (const auto& row : primes) out << row.line << '\n';
        for (const auto& row : receivers) {
            bool dup = false;
            for (const auto& p : primes) {
                if (p.login == row.login) {
                    dup = true;
                    break;
                }
            }
            if (!dup) out << row.line << '\n';
        }
    }
    const fs::path proxies_src = work / "proxies.csv";
    const fs::path proxies_dst = run_dir / "proxies.csv";
    if (!fs::exists(proxies_dst)) {
        std::error_code ec;
        fs::create_symlink(fs::absolute(proxies_src), proxies_dst, ec);
        if (ec) fs::copy_file(proxies_src, proxies_dst, fs::copy_options::overwrite_existing);
    }

    if (plan_path.empty()) {
        std::ofstream plan(run_dir / "plan.txt");
        plan << "seed=" << seed << " receivers=" << n_recv << " primes=" << primes.size()
             << " pack_hint=" << pack_size_hint << " delay_ms=" << delay_ms << '\n';
        for (int i = 0; i < n_recv; ++i) {
            plan << "RECV[" << i << "]=" << receivers[static_cast<std::size_t>(i)].login << " senders="
                 << packs[static_cast<std::size_t>(i)].size() << " :";
            for (const auto& s : packs[static_cast<std::size_t>(i)]) plan << ' ' << s;
            plan << '\n';
        }
        std::cout << "plan written " << (run_dir / "plan.txt") << " seed=" << seed << " primes=" << primes.size()
                  << " receivers=" << n_recv << " threads=" << n_recv << " delay_ms=" << delay_ms << '\n';
    }
    for (int i = 0; i < n_recv; ++i) {
        std::cout << "  pack" << i << " -> " << receivers[static_cast<std::size_t>(i)].login << " ("
                  << packs[static_cast<std::size_t>(i)].size() << " senders)\n";
    }

    AccountPool accounts;
    ProxyPool proxies;
    auto loaded = Database::load_directory(run_dir, accounts, proxies);
    if (!loaded) {
        std::cerr << "import failed: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }

    std::atomic<int> trades_ok{0};
    std::atomic<int> trades_fail{0};
    std::atomic<int> senders_skip{0};
    std::atomic<int> items_moved{0};
    std::mutex log_mutex;

    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(n_recv));

    for (int ri = 0; ri < n_recv; ++ri) {
        workers.emplace_back([&, ri] {
            const std::string recv_login = receivers[static_cast<std::size_t>(ri)].login;
            const auto& senders = packs[static_cast<std::size_t>(ri)];

            // Один принимающий на поток: держим его lease на всю пачку.
            auto recv_work = acquire_work_for(accounts, proxies, recv_login, std::chrono::seconds(15));
            if (!recv_work) {
                std::lock_guard lock(log_mutex);
                std::cout << recv_login << ": RECV lease failed\n";
                trades_fail.fetch_add(static_cast<int>(senders.size()));
                return;
            }
            if (auto ok = authorize(*recv_work, proxies, 4, std::chrono::seconds(12)); !ok) {
                std::lock_guard lock(log_mutex);
                std::cout << recv_login << ": RECV sign_in [" << ok.error().step << "] " << ok.error().message
                          << '\n';
                trades_fail.fetch_add(static_cast<int>(senders.size()));
                return;
            }

            for (std::size_t si = 0; si < senders.size(); ++si) {
                const std::string& send_login = senders[si];
                auto send_work = acquire_work_for(accounts, proxies, send_login, std::chrono::seconds(15));
                if (!send_work) {
                    std::lock_guard lock(log_mutex);
                    std::cout << recv_login << " <- " << send_login << ": SEND lease failed\n";
                    ++trades_fail;
                    continue;
                }
                if (auto ok = authorize(*send_work, proxies, 4, std::chrono::seconds(12)); !ok) {
                    std::lock_guard lock(log_mutex);
                    std::cout << recv_login << " <- " << send_login << ": SEND sign_in [" << ok.error().step << "] "
                              << ok.error().message << '\n';
                    ++trades_fail;
                    continue;
                }

                auto give = collect_tradable(send_work->session(), send_work->proxy_value());
                if (give.empty()) {
                    std::lock_guard lock(log_mutex);
                    std::cout << recv_login << " <- " << send_login << ": skip (нет tradable)\n";
                    ++senders_skip;
                } else {
                    std::expected<TradeResult, LoginFailure> traded = std::unexpected(LoginFailure{});
                    for (int attempt = 0; attempt < 3; ++attempt) {
                        traded = send_work->session().trade_with(
                            send_work->proxy_value(), recv_work->session(), recv_work->proxy_value(), give, {});
                        if (traded) break;
                        if (!is_rate_limit_trade_error(traded.error()) || attempt + 1 >= 3) break;
                        std::this_thread::sleep_for(std::chrono::seconds(15 + 10 * attempt));
                        // asset list мог устареть — пересъём
                        give = collect_tradable(send_work->session(), send_work->proxy_value());
                        if (give.empty()) break;
                    }
                    std::lock_guard lock(log_mutex);
                    if (give.empty()) {
                        std::cout << recv_login << " <- " << send_login << ": skip (нет tradable after retry)\n";
                        ++senders_skip;
                    } else if (!traded) {
                        std::cout << recv_login << " <- " << send_login << ": FAIL [" << traded.error().step << "] "
                                  << traded.error().message << " items=" << give.size() << '\n';
                        ++trades_fail;
                    } else {
                        std::cout << recv_login << " <- " << send_login << ": OK offer=" << traded->trade_offer_id
                                  << " items=" << give.size() << '\n';
                        ++trades_ok;
                        items_moved.fetch_add(static_cast<int>(give.size()));
                    }
                }

                // Пауза между трейдами одного ресивера (~10с ±), кроме последнего.
                if (si + 1 < senders.size() && delay_ms > 0) {
                    // лёгкий джиттер ±20% (свой RNG на поток)
                    thread_local std::mt19937_64 local_rng{
                        seed ^ (0x9e3779b97f4a7c15ULL * static_cast<std::uint64_t>(ri + 1))};
                    const int jitter = delay_ms / 5;
                    std::uniform_int_distribution<int> dist(-jitter, jitter);
                    const int wait_ms = std::max(0, delay_ms + dist(local_rng));
                    std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
                }
            }
        });
    }
    for (auto& w : workers) w.join();

    std::cout << "TOTAL ok=" << trades_ok.load() << " fail=" << trades_fail.load()
              << " skip_empty=" << senders_skip.load() << " items_moved=" << items_moved.load() << '\n';
    return trades_ok.load() > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
