#pragma once

#include "http/proxy_pool.h"
#include "session/account_pool.h"
#include "session/steam_session.h"

#include <chrono>
#include <expected>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

enum class WorkAcquireError {
    Account,  ///< Не удалось взять аккаунт.
    Proxy,    ///< Аккаунт взят, но прокси под него не выдали.
};

struct WorkAcquireFailure {
    WorkAcquireError kind = WorkAcquireError::Account;
    AccountAcquireError account = AccountAcquireError::PoolExhausted;
    ProxyAcquireError proxy = ProxyAcquireError::PoolExhausted;
};

/// Пара аренд для одной операции. Пулы друг о друге не знают: связку собирает этот мост.
struct WorkLease {
    AccountLease account;
    ProxyLease proxy;

    [[nodiscard]] SteamSession& session() noexcept { return account.session(); }
    [[nodiscard]] const SteamSession& session() const noexcept { return account.session(); }
    [[nodiscard]] const Proxy& proxy_value() const noexcept { return proxy.proxy(); }
};

/// Сначала аккаунт, потом прокси с закреплением за login (порт по возможности уникальный среди Busy).
[[nodiscard]] std::expected<WorkLease, WorkAcquireFailure> acquire_work(
    AccountPool& accounts, ProxyPool& proxies,
    std::chrono::milliseconds timeout = std::chrono::milliseconds::zero(), std::stop_token stop = {});

[[nodiscard]] std::expected<WorkLease, WorkAcquireFailure> acquire_work_for(
    AccountPool& accounts, ProxyPool& proxies, std::string_view login,
    std::chrono::milliseconds timeout = std::chrono::milliseconds::zero(), std::stop_token stop = {});

/// Обрыв сети/таймаут — меняем прокси и повторяем ensure_signed_in.
/// Живой JWT не трогаем (ensure = noop). Ошибки пароля/Guard не ретраим.
[[nodiscard]] bool is_transport_login_failure(const LoginFailure& failure) noexcept;

struct AuthorizeStats {
    int transport_retries = 0;  ///< Сколько раз вход оборвался по сети и прокси сменили.
    int proxies_marked_dead = 0;  ///< Сколько прокси пометили мёртвыми на этом authorize.
};

[[nodiscard]] std::expected<void, LoginFailure> authorize(
    WorkLease& work, ProxyPool& proxies, int max_attempts = 4,
    std::chrono::milliseconds proxy_timeout = std::chrono::seconds(8), std::stop_token stop = {},
    AuthorizeStats* stats = nullptr);

struct DistributeSellOptions {
    SellByBuyOrdersOptions sell;
    int authorize_attempts = 4;
    std::chrono::milliseconds proxy_timeout{std::chrono::seconds(8)};
    /// 0 = по потоку на каждый login; иначе потолок параллелизма (например 100).
    int max_workers = 0;
};

/// Распределитель: lease → authorize → sell_marketable_by_buy_orders.
/// У каждого аккаунта свой запрос к маркету. Пулы аккаунтов/прокси независимы.
[[nodiscard]] std::vector<MarketSellBatchResult> distribute_sell_by_buy_orders(
    AccountPool& accounts, ProxyPool& proxies, std::span<const std::string> logins,
    DistributeSellOptions options = {}, std::stop_token stop = {});

/// Массовый закуп по ask: раздать total_quantity по аккаунтам (по 1 шт. за вызов, пока не набрали).
[[nodiscard]] std::vector<MarketBuyBatchResult> distribute_buy_at_ask(
    AccountPool& accounts, ProxyPool& proxies, std::span<const std::string> logins,
    std::string_view market_hash_name, std::uint32_t app_id, std::int64_t total_quantity,
    DistributeBuyOptions options = {}, std::stop_token stop = {});

/// На каждом аккаунте: по порядку targets закупать по ask, пока хватает баланса (и до max_per_item).
[[nodiscard]] std::vector<MarketBuyBatchResult> distribute_buy_affordable(
    AccountPool& accounts, ProxyPool& proxies, std::span<const std::string> logins,
    std::span<const AffordableBuyItem> targets, DistributeBuyOptions options = {},
    std::stop_token stop = {});
