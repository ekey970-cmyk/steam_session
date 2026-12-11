#include "session/account_pool.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

SteamSession make_account(int number) {
    SteamSession account;
    account.login = "acc" + std::to_string(number);
    account.password = "pass";
    account.shared_secret = "secret";
    account.identity_secret = "identity";
    account.steam_id = "7656119800000000" + std::to_string(number % 10);
    return account;
}

}  // namespace

int main() {
    AccountPool pool;
    constexpr int kAccounts = 300;
    constexpr int kThreads = 1000;
    constexpr int kRounds = 40;

    for (int i = 0; i < kAccounts; ++i) {
        if (!pool.add(make_account(i))) {
            std::cerr << "не удалось добавить аккаунт\n";
            return EXIT_FAILURE;
        }
    }
    if (pool.size() != kAccounts || pool.available() != kAccounts) {
        std::cerr << "пул загрузился неверно\n";
        return EXIT_FAILURE;
    }
    if (pool.add(make_account(0))) {
        std::cerr << "дубликат login должен быть отклонён\n";
        return EXIT_FAILURE;
    }

    std::atomic<int> successes{0};
    std::atomic<int> failures{0};
    std::mutex seen_mutex;
    std::unordered_set<std::size_t> overlapping;

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            for (int round = 0; round < kRounds; ++round) {
                auto lease = (round % 2 == 0) ? pool.acquire(std::chrono::milliseconds(2000))
                                              : pool.acquire_for("acc" + std::to_string(t % kAccounts),
                                                                 std::chrono::milliseconds(2000));
                if (!lease) {
                    ++failures;
                    continue;
                }
                {
                    std::lock_guard lock(seen_mutex);
                    if (!overlapping.insert(lease->index()).second) {
                        std::cerr << "один аккаунт выдали двум потокам\n";
                        std::abort();
                    }
                }
                lease->session().password = "touched";
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                {
                    std::lock_guard lock(seen_mutex);
                    overlapping.erase(lease->index());
                }
                lease->release();
                ++successes;
            }
        });
    }
    for (auto& worker : workers) worker.join();

    if (successes.load() == 0 || pool.busy() != 0) {
        std::cerr << "после теста пул в неверном состоянии\n";
        return EXIT_FAILURE;
    }

    auto named = pool.acquire_for("acc7", std::chrono::milliseconds(100));
    if (!named || named->login() != "acc7") {
        std::cerr << "выдача по логину не сработала\n";
        return EXIT_FAILURE;
    }
    named->session().steam_id = "updated";
    named->release();
    auto again = pool.acquire_for("acc7", std::chrono::milliseconds(100));
    if (!again || again->session().steam_id != "updated") {
        std::cerr << "изменения сессии не сохранились в пуле\n";
        return EXIT_FAILURE;
    }

    std::cout << "account_pool_test ok successes=" << successes.load() << " failures=" << failures.load() << "\n";
    return EXIT_SUCCESS;
}
