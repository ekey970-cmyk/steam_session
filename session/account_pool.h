#pragma once

#include "session/steam_session.h"
#include "steam/player_bans.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

enum class AccountAcquireError {
    EmptyLogin,       ///< Для выдачи по логину нужен непустой login.
    UnknownAccount,   ///< Такого логина в пуле нет.
    DuplicateLogin,   ///< Аккаунт с таким login уже добавлен.
    PoolExhausted,    ///< Свободных аккаунтов сейчас нет.
    DeadlineExceeded, ///< Не дождались свободного аккаунта за отведённое время.
    Cancelled,        ///< Ожидание прервали снаружи.
};

[[nodiscard]] const char* account_acquire_error_name(AccountAcquireError error) noexcept;

enum class AccountSlotStatus : std::uint8_t { Free, Busy };

struct AccountSlot {
    std::unique_ptr<SteamSession> account;  ///< Стабильный адрес: vector не инвалидирует сессию.
    AccountSlotStatus status = AccountSlotStatus::Free;
};

struct AccountPoolState {
    std::mutex mutex;
    std::condition_variable_any ready;
    std::vector<AccountSlot> slots;
    std::vector<std::size_t> free_list;
    std::unordered_map<std::string, std::size_t> index_by_login;
    std::size_t free_count = 0;
    std::size_t busy_count = 0;
};

/// Выданный аккаунт. Пока объект жив, им владеет только этот поток.
/// session() — ссылка на запись в пуле: sign_in пишет токены прямо туда.
class AccountLease {
public:
    AccountLease() = default;
    AccountLease(const AccountLease&) = delete;
    AccountLease& operator=(const AccountLease&) = delete;
    AccountLease(AccountLease&& other) noexcept;
    AccountLease& operator=(AccountLease&& other) noexcept;
    ~AccountLease();

    [[nodiscard]] explicit operator bool() const noexcept { return active_; }
    [[nodiscard]] std::size_t index() const noexcept { return index_; }
    [[nodiscard]] SteamSession& session() noexcept { return *session_; }
    [[nodiscard]] const SteamSession& session() const noexcept { return *session_; }
    [[nodiscard]] std::string_view login() const noexcept { return session_->login; }

    void release() noexcept;

private:
    friend class AccountPool;

    AccountLease(std::shared_ptr<AccountPoolState> state, std::size_t index, SteamSession* session);

    std::shared_ptr<AccountPoolState> state_;
    std::size_t index_ = 0;
    SteamSession* session_ = nullptr;
    bool active_ = false;
};

struct BanExtractResult;

/// Каталог аккаунтов в памяти и исключительная выдача под коротким замком.
/// Загрузка с диска сюда не входит: её сделает отдельный слой импорта.
class AccountPool {
public:
    AccountPool();
    AccountPool(const AccountPool&) = delete;
    AccountPool& operator=(const AccountPool&) = delete;
    AccountPool(AccountPool&&) noexcept = default;
    AccountPool& operator=(AccountPool&&) noexcept = default;

    [[nodiscard]] std::expected<std::size_t, AccountAcquireError> add(SteamSession account);
    [[nodiscard]] std::expected<void, AccountAcquireError> add_many(std::span<SteamSession> accounts);

    [[nodiscard]] std::expected<AccountLease, AccountAcquireError> acquire(
        std::chrono::milliseconds timeout = std::chrono::milliseconds::zero(), std::stop_token stop = {});

    [[nodiscard]] std::expected<AccountLease, AccountAcquireError> acquire_for(
        std::string_view login, std::chrono::milliseconds timeout = std::chrono::milliseconds::zero(),
        std::stop_token stop = {});

    /// GetPlayerBans по всем steam_id: любая блокировка (VAC / game / Community / Economy)
    /// убирается из this и возвращается в отдельном пуле.
    /// Нужен свободный пул (busy == 0). Без SteamID64 аккаунты остаются в this.
    [[nodiscard]] std::expected<BanExtractResult, std::string> extract_banned(
        std::string_view api_key, PlayerBansOptions options = {});

    /// Пишет JSON-массив аккаунтов с уже снятым inventory (без паролей/токенов/цен).
    /// Аккаунты без inventory пропускаются. Нужен свободный пул (busy == 0).
    [[nodiscard]] std::expected<std::size_t, std::string> write_inventories_json(
        const std::filesystem::path& path) const;

    [[nodiscard]] bool contains(std::string_view login) const;

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] std::size_t available() const;
    [[nodiscard]] std::size_t busy() const;

private:
    std::shared_ptr<AccountPoolState> state_;

    [[nodiscard]] std::expected<AccountLease, AccountAcquireError> acquire_impl(
        std::string_view login, bool by_login, std::chrono::milliseconds timeout, std::stop_token stop);
    [[nodiscard]] std::size_t pop_free_index();
    [[nodiscard]] AccountLease take_free(std::size_t index);
};

/// Итог extract_banned: this — только чистые, banned_pool — с любой блокировкой.
struct BanExtractResult {
    AccountPool banned_pool;
    std::size_t checked = 0;             ///< Аккаунты, по которым пришёл ответ GetPlayerBans.
    std::size_t banned_moved = 0;        ///< Убраны из this и положены в banned_pool.
    std::size_t clean_remaining = 0;     ///< Осталось в this без блокировок.
    std::size_t skipped_no_steam_id = 0; ///< Без валидного SteamID64 — оставлены в this.
    std::size_t requests = 0;
    std::size_t retries = 0;
    std::chrono::milliseconds wall_time{0};
};
