#pragma once

#include "http/proxy.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

enum class ProxyAcquireError {
    EmptyOwner,       ///< Для закреплённой выдачи нужен непустой логин.
    PoolExhausted,    ///< Свободных живых прокси сейчас нет.
    DeadlineExceeded, ///< Не дождались свободного прокси за отведённое время.
    Cancelled,        ///< Ожидание прервали снаружи.
};

[[nodiscard]] const char* proxy_acquire_error_name(ProxyAcquireError error) noexcept;

enum class ProxySlotStatus : std::uint8_t { Free, Busy, Dead };

struct ProxySlot {
    Proxy proxy;
    ProxySlotStatus status = ProxySlotStatus::Free;
};

struct ProxyPoolState {
    std::mutex mutex;
    std::condition_variable_any ready;
    std::vector<ProxySlot> slots;
    std::vector<std::size_t> free_list;
    std::unordered_map<std::string, std::size_t> binding_by_login;
    std::unordered_map<std::size_t, std::string> login_by_index;
    std::size_t free_count = 0;
    std::size_t busy_count = 0;
    std::size_t dead_count = 0;
};

/// Выданный прокси. Пока объект жив, адрес занят этим владельцем.
/// Копия прокси сделана при выдаче: сеть вызывают уже без замка пула.
class ProxyLease {
public:
    ProxyLease() = default;
    ProxyLease(const ProxyLease&) = delete;
    ProxyLease& operator=(const ProxyLease&) = delete;
    ProxyLease(ProxyLease&& other) noexcept;
    ProxyLease& operator=(ProxyLease&& other) noexcept;
    ~ProxyLease();

    [[nodiscard]] explicit operator bool() const noexcept { return active_; }
    [[nodiscard]] std::size_t index() const noexcept { return index_; }
    [[nodiscard]] const Proxy& proxy() const noexcept { return proxy_; }
    [[nodiscard]] std::string_view owner() const noexcept { return owner_; }

    void release() noexcept;
    void mark_dead() noexcept;

private:
    friend class ProxyPool;

    ProxyLease(std::shared_ptr<ProxyPoolState> state, std::size_t index, Proxy proxy, std::string owner);

    std::shared_ptr<ProxyPoolState> state_;
    std::size_t index_ = 0;
    Proxy proxy_;
    std::string owner_;
    bool active_ = false;
};

/// Каталог прокси в памяти и короткая выдача под замком.
class ProxyPool {
public:
    ProxyPool();
    ProxyPool(const ProxyPool&) = delete;
    ProxyPool& operator=(const ProxyPool&) = delete;

    [[nodiscard]] std::size_t add(Proxy proxy);
    void add_many(std::span<const Proxy> proxies);

    [[nodiscard]] std::expected<ProxyLease, ProxyAcquireError> acquire(
        std::chrono::milliseconds timeout = std::chrono::milliseconds::zero(), std::stop_token stop = {});

    /// Если за логином уже закреплён живой адрес — ждём именно его. Иначе берём свободный и закрепляем.
    [[nodiscard]] std::expected<ProxyLease, ProxyAcquireError> acquire_for(
        std::string_view login, std::chrono::milliseconds timeout = std::chrono::milliseconds::zero(),
        std::stop_token stop = {});

    bool unbind(std::string_view login);

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] std::size_t available() const;
    [[nodiscard]] std::size_t busy() const;
    [[nodiscard]] std::size_t dead() const;
    [[nodiscard]] std::size_t bound() const;

private:
    std::shared_ptr<ProxyPoolState> state_;

    [[nodiscard]] std::expected<ProxyLease, ProxyAcquireError> acquire_impl(
        std::string_view login, bool sticky, std::chrono::milliseconds timeout, std::stop_token stop);
    [[nodiscard]] std::size_t pop_free_index();
    /// Свободный слот с портом, которого ещё нет среди Busy (чтобы потоки не делили один gateway-port).
    [[nodiscard]] std::size_t pop_free_index_distinct_port();
    [[nodiscard]] ProxyLease take_free(std::size_t index, std::string owner);
};
