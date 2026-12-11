#include "session/work_lease.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <memory>
#include <semaphore>
#include <thread>
#include <utility>

namespace {

std::string lower_copy(std::string_view text) {
    std::string out(text);
    for (char& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

/// Берём sticky-прокси с предпочтением свободного порта. Живость не проверяем заранее:
/// Proxy::check() (gstatic) на этом gateway даёт ложные FAIL/407 и выжигает пул;
/// мёртвые отсекаются в authorize()/sign_in через mark_dead + ротацию.
std::expected<ProxyLease, ProxyAcquireError> take_live_proxy(ProxyPool& proxies, std::string_view login,
                                                             std::chrono::milliseconds timeout,
                                                             std::stop_token stop) {
    if (stop.stop_requested()) return std::unexpected(ProxyAcquireError::Cancelled);
    return proxies.acquire_for(login, timeout, stop);
}

std::expected<WorkLease, WorkAcquireFailure> bind_proxy(AccountLease account, ProxyPool& proxies,
                                                        std::chrono::milliseconds timeout, std::stop_token stop) {
    auto proxy = take_live_proxy(proxies, account.login(), timeout, stop);
    if (!proxy) {
        return std::unexpected(WorkAcquireFailure{WorkAcquireError::Proxy, AccountAcquireError::PoolExhausted,
                                                  proxy.error()});
    }
    return WorkLease{std::move(account), std::move(*proxy)};
}

}  // namespace

bool is_transport_login_failure(const LoginFailure& failure) noexcept {
    const auto message = lower_copy(failure.message);
    return contains(message, "timeout") || contains(message, "timed out") || contains(message, "could not connect") ||
           contains(message, "connection") || contains(message, "ssl") || contains(message, "resolve") ||
           contains(message, "reset") || contains(message, "broken pipe") || contains(message, "empty reply") ||
           contains(message, "server returned nothing") || contains(message, "network");
}

std::expected<void, LoginFailure> authorize(WorkLease& work, ProxyPool& proxies, int max_attempts,
                                            std::chrono::milliseconds proxy_timeout, std::stop_token stop,
                                            AuthorizeStats* stats) {
    if (max_attempts < 1) max_attempts = 1;
    LoginFailure last{"вход", "не выполнен"};
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        if (stop.stop_requested()) {
            return std::unexpected(LoginFailure{"вход", "отменено"});
        }
        // Живой JWT не трогаем: ensure_signed_in = noop, иначе полный вход.
        auto signed_in = work.session().ensure_signed_in(work.proxy_value());
        if (signed_in) return {};
        last = signed_in.error();
        if (!is_transport_login_failure(last) || attempt + 1 >= max_attempts) {
            return std::unexpected(last);
        }
        work.proxy.mark_dead();
        if (stats) {
            ++stats->transport_retries;
            ++stats->proxies_marked_dead;
        }
        auto next = take_live_proxy(proxies, work.session().login, proxy_timeout, stop);
        if (!next) {
            return std::unexpected(LoginFailure{"прокси", "нет живого прокси для повтора входа"});
        }
        work.proxy = std::move(*next);
    }
    return std::unexpected(last);
}

std::expected<WorkLease, WorkAcquireFailure> acquire_work(AccountPool& accounts, ProxyPool& proxies,
                                                          std::chrono::milliseconds timeout, std::stop_token stop) {
    auto account = accounts.acquire(timeout, stop);
    if (!account) {
        return std::unexpected(WorkAcquireFailure{WorkAcquireError::Account, account.error(),
                                                  ProxyAcquireError::PoolExhausted});
    }
    return bind_proxy(std::move(*account), proxies, timeout, stop);
}

std::expected<WorkLease, WorkAcquireFailure> acquire_work_for(AccountPool& accounts, ProxyPool& proxies,
                                                              std::string_view login,
                                                              std::chrono::milliseconds timeout,
                                                              std::stop_token stop) {
    auto account = accounts.acquire_for(login, timeout, stop);
    if (!account) {
        return std::unexpected(WorkAcquireFailure{WorkAcquireError::Account, account.error(),
                                                  ProxyAcquireError::PoolExhausted});
    }
    return bind_proxy(std::move(*account), proxies, timeout, stop);
}

std::vector<MarketSellBatchResult> distribute_sell_by_buy_orders(AccountPool& accounts, ProxyPool& proxies,
                                                                 std::span<const std::string> logins,
                                                                 DistributeSellOptions options,
                                                                 std::stop_token stop) {
    std::vector<MarketSellBatchResult> results(logins.size());
    std::vector<std::thread> workers;
    workers.reserve(logins.size());

    int worker_cap = options.max_workers;
    if (worker_cap <= 0 || static_cast<std::size_t>(worker_cap) > logins.size()) {
        worker_cap = static_cast<int>(logins.size() == 0 ? 1 : logins.size());
    }
    auto slots = std::make_shared<std::counting_semaphore<>>(worker_cap);

    for (std::size_t i = 0; i < logins.size(); ++i) {
        workers.emplace_back([&, i, slots] {
            slots->acquire();
            struct Release {
                std::shared_ptr<std::counting_semaphore<>> sem;
                ~Release() { sem->release(); }
            } release{slots};

            // Развести стартовый sign_in по времени — меньше thrash на одном gateway.
            if (i > 0) std::this_thread::sleep_for(std::chrono::milliseconds(40 * static_cast<unsigned>(i % 50)));

            MarketSellBatchResult batch;
            batch.login = logins[i];
            if (stop.stop_requested()) {
                batch.error = "отменено";
                results[i] = std::move(batch);
                return;
            }

            auto work = acquire_work_for(accounts, proxies, logins[i], options.proxy_timeout, stop);
            if (!work) {
                batch.error = work.error().kind == WorkAcquireError::Account
                                  ? std::string("lease account: ") + account_acquire_error_name(work.error().account)
                                  : std::string("lease proxy: ") + proxy_acquire_error_name(work.error().proxy);
                results[i] = std::move(batch);
                return;
            }

            auto signed_in = authorize(*work, proxies, options.authorize_attempts, options.proxy_timeout, stop);
            if (!signed_in) {
                batch.error = "sign_in [" + signed_in.error().step + "] " + signed_in.error().message;
                results[i] = std::move(batch);
                return;
            }

            results[i] = work->session().sell_marketable_by_buy_orders(work->proxy_value(), options.sell);
        });
    }
    for (auto& worker : workers) worker.join();
    return results;
}

std::vector<MarketBuyBatchResult> distribute_buy_at_ask(AccountPool& accounts, ProxyPool& proxies,
                                                        std::span<const std::string> logins,
                                                        std::string_view market_hash_name, std::uint32_t app_id,
                                                        std::int64_t total_quantity, DistributeBuyOptions options,
                                                        std::stop_token stop) {
    std::vector<MarketBuyBatchResult> results(logins.size());
    if (total_quantity <= 0 || market_hash_name.empty() || app_id == 0 || logins.empty()) {
        for (std::size_t i = 0; i < logins.size(); ++i) {
            results[i].login = logins[i];
            results[i].error = "некорректный запрос закупки";
        }
        return results;
    }

    std::atomic<std::int64_t> remaining{total_quantity};
    std::vector<std::thread> workers;
    workers.reserve(logins.size());

    int worker_cap = options.max_workers;
    if (worker_cap <= 0 || static_cast<std::size_t>(worker_cap) > logins.size()) {
        worker_cap = static_cast<int>(logins.size());
    }
    auto slots = std::make_shared<std::counting_semaphore<>>(worker_cap);

    for (std::size_t i = 0; i < logins.size(); ++i) {
        workers.emplace_back([&, i, slots] {
            slots->acquire();
            struct Release {
                std::shared_ptr<std::counting_semaphore<>> sem;
                ~Release() { sem->release(); }
            } release{slots};

            if (i > 0) std::this_thread::sleep_for(std::chrono::milliseconds(40 * static_cast<unsigned>(i % 50)));

            MarketBuyBatchResult batch;
            batch.login = logins[i];
            if (stop.stop_requested() || remaining.load() <= 0) {
                if (remaining.load() <= 0) batch.skipped = 1;
                else batch.error = "отменено";
                results[i] = std::move(batch);
                return;
            }

            auto work = acquire_work_for(accounts, proxies, logins[i], options.proxy_timeout, stop);
            if (!work) {
                batch.error = work.error().kind == WorkAcquireError::Account
                                  ? std::string("lease account: ") + account_acquire_error_name(work.error().account)
                                  : std::string("lease proxy: ") + proxy_acquire_error_name(work.error().proxy);
                results[i] = std::move(batch);
                return;
            }
            auto signed_in = authorize(*work, proxies, options.authorize_attempts, options.proxy_timeout, stop);
            if (!signed_in) {
                batch.error = "sign_in [" + signed_in.error().step + "] " + signed_in.error().message;
                results[i] = std::move(batch);
                return;
            }

            // Пока есть квота — по одной штуке (проще контроль баланса/ask).
            while (!stop.stop_requested()) {
                std::int64_t left = remaining.load();
                if (left <= 0) break;
                if (!remaining.compare_exchange_weak(left, left - 1)) continue;

                auto bought = work->session().buy_item_at_ask(work->proxy_value(), market_hash_name, app_id, 1,
                                                              options.buy);
                if (!bought) {
                    remaining.fetch_add(1);
                    batch.lines.push_back("FAIL [" + bought.error().step + "] " + bought.error().message);
                    ++batch.failed;
                    break;
                }
                batch.lines.push_back("OK order=" + (bought->buy_order_id.empty() ? "?" : bought->buy_order_id) +
                                      " ask=" + std::to_string(bought->unit_ask_minor) +
                                      " purchased=" + std::to_string(bought->quantity_purchased) +
                                      " source=" + bought->source);
                if (bought->quantity_purchased > 0) ++batch.purchased_ok;
                else ++batch.failed;
                if (options.buy.purchase_gap.count() > 0) {
                    std::this_thread::sleep_for(options.buy.purchase_gap);
                }
            }
            results[i] = std::move(batch);
        });
    }
    for (auto& worker : workers) worker.join();
    return results;
}

std::vector<MarketBuyBatchResult> distribute_buy_affordable(AccountPool& accounts, ProxyPool& proxies,
                                                            std::span<const std::string> logins,
                                                            std::span<const AffordableBuyItem> targets,
                                                            DistributeBuyOptions options, std::stop_token stop) {
    std::vector<MarketBuyBatchResult> results(logins.size());
    if (logins.empty() || targets.empty()) {
        for (std::size_t i = 0; i < logins.size(); ++i) {
            results[i].login = logins[i];
            results[i].error = "некорректный запрос закупки";
        }
        return results;
    }

    std::vector<std::thread> workers;
    workers.reserve(logins.size());

    int worker_cap = options.max_workers;
    if (worker_cap <= 0 || static_cast<std::size_t>(worker_cap) > logins.size()) {
        worker_cap = static_cast<int>(logins.size());
    }
    auto slots = std::make_shared<std::counting_semaphore<>>(worker_cap);

    for (std::size_t i = 0; i < logins.size(); ++i) {
        workers.emplace_back([&, i, slots] {
            slots->acquire();
            struct Release {
                std::shared_ptr<std::counting_semaphore<>> sem;
                ~Release() { sem->release(); }
            } release{slots};

            if (i > 0) std::this_thread::sleep_for(std::chrono::milliseconds(35 * static_cast<unsigned>(i % 40)));

            MarketBuyBatchResult batch;
            batch.login = logins[i];
            if (stop.stop_requested()) {
                batch.error = "отменено";
                results[i] = std::move(batch);
                return;
            }

            auto work = acquire_work_for(accounts, proxies, logins[i], options.proxy_timeout, stop);
            if (!work) {
                batch.error = work.error().kind == WorkAcquireError::Account
                                  ? std::string("lease account: ") + account_acquire_error_name(work.error().account)
                                  : std::string("lease proxy: ") + proxy_acquire_error_name(work.error().proxy);
                results[i] = std::move(batch);
                return;
            }
            auto signed_in = authorize(*work, proxies, options.authorize_attempts, options.proxy_timeout, stop);
            if (!signed_in) {
                batch.error = "sign_in [" + signed_in.error().step + "] " + signed_in.error().message;
                results[i] = std::move(batch);
                return;
            }

            auto wallet = work->session().fetch_wallet(work->proxy_value());
            if (!wallet) {
                batch.error = "wallet [" + wallet.error().step + "] " + wallet.error().message;
                results[i] = std::move(batch);
                return;
            }
            std::int64_t balance = wallet->balance_minor;
            batch.lines.push_back("wallet " + wallet->currency_iso + " balance_minor=" + std::to_string(balance));

            if (balance <= 0) {
                batch.skipped = 1;
                results[i] = std::move(batch);
                return;
            }

            bool bought_any = false;
            for (const auto& target : targets) {
                if (stop.stop_requested()) break;
                if (target.market_hash_name.empty() || target.app_id == 0) continue;
                int got = 0;
                while (!stop.stop_requested()) {
                    if (options.max_per_item_per_account > 0 && got >= options.max_per_item_per_account) break;

                    auto bought = work->session().buy_item_at_ask(work->proxy_value(), target.market_hash_name,
                                                                  target.app_id, 1, options.buy);
                    if (!bought) {
                        const auto& err = bought.error();
                        batch.lines.push_back("STOP " + target.market_hash_name + " [" + err.step + "] " +
                                              err.message);
                        break;
                    }
                    ++got;
                    bought_any = true;
                    if (bought->price_total_minor > 0 && balance >= bought->price_total_minor) {
                        balance -= bought->price_total_minor;
                    }
                    batch.lines.push_back("OK " + target.market_hash_name + " order=" +
                                          (bought->buy_order_id.empty() ? "?" : bought->buy_order_id) +
                                          " ask=" + std::to_string(bought->unit_ask_minor) +
                                          " purchased=" + std::to_string(bought->quantity_purchased));
                    if (bought->quantity_purchased > 0) ++batch.purchased_ok;
                    else ++batch.failed;
                    if (options.buy.purchase_gap.count() > 0) {
                        std::this_thread::sleep_for(options.buy.purchase_gap);
                    }
                }
            }
            if (!bought_any && batch.purchased_ok == 0 && batch.failed == 0) batch.skipped = 1;
            results[i] = std::move(batch);
        });
    }
    for (auto& worker : workers) worker.join();
    return results;
}
