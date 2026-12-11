#include "http/proxy.h"
#include "http/proxy_pool.h"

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

Proxy make_proxy(int number) {
    auto proxy = Proxy::from_fields("http", "10.0.0." + std::to_string(number % 250 + 1),
                                    std::to_string(10000 + number), "user", "pass");
    if (!proxy) std::abort();
    return *proxy;
}

}  // namespace

int main() {
    ProxyPool pool;
    constexpr int kProxies = 200;
    constexpr int kThreads = 1000;
    constexpr int kRounds = 50;

    std::vector<Proxy> proxies;
    proxies.reserve(kProxies);
    for (int i = 0; i < kProxies; ++i) proxies.push_back(make_proxy(i));
    pool.add_many(proxies);

    if (pool.size() != kProxies || pool.available() != kProxies) {
        std::cerr << "пул загрузился неверно\n";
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
            const std::string login = "acc" + std::to_string(t % 300);
            for (int round = 0; round < kRounds; ++round) {
                auto lease = pool.acquire_for(login, std::chrono::milliseconds(2000));
                if (!lease) {
                    ++failures;
                    continue;
                }
                {
                    std::lock_guard lock(seen_mutex);
                    if (!overlapping.insert(lease->index()).second) {
                        std::cerr << "один индекс выдали двум владельцам\n";
                        std::abort();
                    }
                }
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                {
                    std::lock_guard lock(seen_mutex);
                    overlapping.erase(lease->index());
                }
                if (round == 10 && t % 17 == 0) lease->mark_dead();
                else lease->release();
                ++successes;
            }
        });
    }
    for (auto& worker : workers) worker.join();

    if (successes.load() == 0) {
        std::cerr << "не было успешных выдач\n";
        return EXIT_FAILURE;
    }
    if (pool.busy() != 0) {
        std::cerr << "после теста остались занятые прокси: " << pool.busy() << "\n";
        return EXIT_FAILURE;
    }
    if (pool.available() + pool.dead() != pool.size()) {
        std::cerr << "счётчики пула не сходятся\n";
        return EXIT_FAILURE;
    }

    auto first = pool.acquire_for("sticky-user", std::chrono::milliseconds(100));
    if (!first) return EXIT_FAILURE;
    const auto index = first->index();
    first->release();
    auto second = pool.acquire_for("sticky-user", std::chrono::milliseconds(100));
    if (!second || second->index() != index) {
        std::cerr << "закрепление за аккаунтом не сработало\n";
        return EXIT_FAILURE;
    }

    std::cout << "proxy_pool_test ok successes=" << successes.load() << " failures=" << failures.load()
              << " dead=" << pool.dead() << "\n";
    return EXIT_SUCCESS;
}
