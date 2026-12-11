#include "http/proxy_pool.h"

#include <unordered_set>
#include <utility>

namespace {

bool wait_ready(std::condition_variable_any& ready, std::unique_lock<std::mutex>& lock,
                std::chrono::milliseconds timeout, std::stop_token stop, const auto& predicate) {
    return ready.wait_for(lock, stop, timeout, predicate);
}

}  // namespace

const char* proxy_acquire_error_name(ProxyAcquireError error) noexcept {
    switch (error) {
        case ProxyAcquireError::EmptyOwner: return "empty owner";
        case ProxyAcquireError::PoolExhausted: return "pool exhausted";
        case ProxyAcquireError::DeadlineExceeded: return "deadline exceeded";
        case ProxyAcquireError::Cancelled: return "cancelled";
    }
    return "unknown";
}

ProxyLease::ProxyLease(std::shared_ptr<ProxyPoolState> state, std::size_t index, Proxy proxy, std::string owner)
    : state_(std::move(state)),
      index_(index),
      proxy_(std::move(proxy)),
      owner_(std::move(owner)),
      active_(true) {}

ProxyLease::ProxyLease(ProxyLease&& other) noexcept
    : state_(std::move(other.state_)),
      index_(other.index_),
      proxy_(std::move(other.proxy_)),
      owner_(std::move(other.owner_)),
      active_(other.active_) {
    other.active_ = false;
    other.index_ = 0;
}

ProxyLease& ProxyLease::operator=(ProxyLease&& other) noexcept {
    if (this == &other) return *this;
    release();
    state_ = std::move(other.state_);
    index_ = other.index_;
    proxy_ = std::move(other.proxy_);
    owner_ = std::move(other.owner_);
    active_ = other.active_;
    other.active_ = false;
    other.index_ = 0;
    return *this;
}

ProxyLease::~ProxyLease() { release(); }

void ProxyLease::release() noexcept {
    if (!active_ || !state_) return;
    active_ = false;
    auto state = std::move(state_);
    const std::size_t index = index_;
    {
        std::lock_guard lock(state->mutex);
        if (index >= state->slots.size()) return;
        auto& slot = state->slots[index];
        if (slot.status != ProxySlotStatus::Busy) return;
        slot.status = ProxySlotStatus::Free;
        state->free_list.push_back(index);
        ++state->free_count;
        if (state->busy_count > 0) --state->busy_count;
    }
    state->ready.notify_all();
}

void ProxyLease::mark_dead() noexcept {
    if (!active_ || !state_) return;
    active_ = false;
    auto state = std::move(state_);
    const std::size_t index = index_;
    {
        std::lock_guard lock(state->mutex);
        if (index >= state->slots.size()) return;
        auto& slot = state->slots[index];
        if (slot.status == ProxySlotStatus::Dead) return;
        if (slot.status == ProxySlotStatus::Busy && state->busy_count > 0) --state->busy_count;
        slot.status = ProxySlotStatus::Dead;
        ++state->dead_count;
        if (const auto owner = state->login_by_index.find(index); owner != state->login_by_index.end()) {
            state->binding_by_login.erase(owner->second);
            state->login_by_index.erase(owner);
        }
    }
    state->ready.notify_all();
}

ProxyPool::ProxyPool() : state_(std::make_shared<ProxyPoolState>()) {}

std::size_t ProxyPool::add(Proxy proxy) {
    std::lock_guard lock(state_->mutex);
    const std::size_t index = state_->slots.size();
    state_->slots.push_back(ProxySlot{std::move(proxy), ProxySlotStatus::Free});
    state_->free_list.push_back(index);
    ++state_->free_count;
    state_->ready.notify_one();
    return index;
}

void ProxyPool::add_many(std::span<const Proxy> proxies) {
    if (proxies.empty()) return;
    std::lock_guard lock(state_->mutex);
    state_->slots.reserve(state_->slots.size() + proxies.size());
    state_->free_list.reserve(state_->free_list.size() + proxies.size());
    for (const Proxy& proxy : proxies) {
        const std::size_t index = state_->slots.size();
        state_->slots.push_back(ProxySlot{proxy, ProxySlotStatus::Free});
        state_->free_list.push_back(index);
        ++state_->free_count;
    }
    state_->ready.notify_all();
}

std::expected<ProxyLease, ProxyAcquireError> ProxyPool::acquire(std::chrono::milliseconds timeout,
                                                                std::stop_token stop) {
    return acquire_impl({}, false, timeout, stop);
}

std::expected<ProxyLease, ProxyAcquireError> ProxyPool::acquire_for(std::string_view login,
                                                                    std::chrono::milliseconds timeout,
                                                                    std::stop_token stop) {
    if (login.empty()) return std::unexpected(ProxyAcquireError::EmptyOwner);
    return acquire_impl(login, true, timeout, stop);
}

std::size_t ProxyPool::pop_free_index() {
    while (!state_->free_list.empty()) {
        const std::size_t index = state_->free_list.back();
        state_->free_list.pop_back();
        if (index < state_->slots.size() && state_->slots[index].status == ProxySlotStatus::Free) return index;
    }
    return static_cast<std::size_t>(-1);
}

std::size_t ProxyPool::pop_free_index_distinct_port() {
    std::unordered_set<std::uint16_t> busy_ports;
    busy_ports.reserve(state_->busy_count * 2 + 8);
    for (const auto& slot : state_->slots) {
        if (slot.status == ProxySlotStatus::Busy && slot.proxy.port != 0) busy_ports.insert(slot.proxy.port);
    }

    std::vector<std::size_t> skipped;
    skipped.reserve(state_->free_list.size());
    std::size_t chosen = static_cast<std::size_t>(-1);
    while (!state_->free_list.empty()) {
        const std::size_t index = state_->free_list.back();
        state_->free_list.pop_back();
        if (index >= state_->slots.size() || state_->slots[index].status != ProxySlotStatus::Free) continue;
        const auto port = state_->slots[index].proxy.port;
        if (chosen == static_cast<std::size_t>(-1) && (port == 0 || !busy_ports.contains(port))) {
            chosen = index;
            break;
        }
        skipped.push_back(index);
    }
    for (auto it = skipped.rbegin(); it != skipped.rend(); ++it) state_->free_list.push_back(*it);
    if (chosen != static_cast<std::size_t>(-1)) return chosen;
    // Все свободные порты уже заняты другими потоками — берём любой.
    return pop_free_index();
}

std::expected<ProxyLease, ProxyAcquireError> ProxyPool::acquire_impl(std::string_view login, bool sticky,
                                                                     std::chrono::milliseconds timeout,
                                                                     std::stop_token stop) {
    std::unique_lock lock(state_->mutex);

    const auto ready_to_take = [&] {
        if (stop.stop_requested()) return true;
        if (sticky) {
            const auto bound = state_->binding_by_login.find(std::string(login));
            if (bound != state_->binding_by_login.end()) {
                const std::size_t index = bound->second;
                if (index >= state_->slots.size()) return true;
                const auto status = state_->slots[index].status;
                return status == ProxySlotStatus::Free || status == ProxySlotStatus::Dead;
            }
        }
        return state_->free_count > 0;
    };

    if (!ready_to_take()) {
        if (timeout == std::chrono::milliseconds::zero()) {
            return std::unexpected(ProxyAcquireError::PoolExhausted);
        }
        if (!wait_ready(state_->ready, lock, timeout, stop, ready_to_take)) {
            if (stop.stop_requested()) return std::unexpected(ProxyAcquireError::Cancelled);
            return std::unexpected(ProxyAcquireError::DeadlineExceeded);
        }
    }
    if (stop.stop_requested()) return std::unexpected(ProxyAcquireError::Cancelled);

    if (sticky) {
        auto bound = state_->binding_by_login.find(std::string(login));
        if (bound != state_->binding_by_login.end()) {
            const std::size_t index = bound->second;
            if (index >= state_->slots.size() || state_->slots[index].status == ProxySlotStatus::Dead) {
                if (index < state_->slots.size()) state_->login_by_index.erase(index);
                state_->binding_by_login.erase(bound);
            } else if (state_->slots[index].status == ProxySlotStatus::Free) {
                return take_free(index, std::string(login));
            } else {
                return std::unexpected(ProxyAcquireError::PoolExhausted);
            }
        }
    }

    const std::size_t index = pop_free_index_distinct_port();
    if (index == static_cast<std::size_t>(-1)) return std::unexpected(ProxyAcquireError::PoolExhausted);
    auto lease = take_free(index, sticky ? std::string(login) : std::string{});
    if (sticky) {
        state_->binding_by_login[std::string(login)] = index;
        state_->login_by_index[index] = std::string(login);
    }
    return lease;
}

ProxyLease ProxyPool::take_free(std::size_t index, std::string owner) {
    auto& slot = state_->slots[index];
    slot.status = ProxySlotStatus::Busy;
    if (state_->free_count > 0) --state_->free_count;
    ++state_->busy_count;
    return ProxyLease(state_, index, slot.proxy, std::move(owner));
}

bool ProxyPool::unbind(std::string_view login) {
    std::lock_guard lock(state_->mutex);
    const auto bound = state_->binding_by_login.find(std::string(login));
    if (bound == state_->binding_by_login.end()) return false;
    state_->login_by_index.erase(bound->second);
    state_->binding_by_login.erase(bound);
    return true;
}

std::size_t ProxyPool::size() const {
    std::lock_guard lock(state_->mutex);
    return state_->slots.size();
}

std::size_t ProxyPool::available() const {
    std::lock_guard lock(state_->mutex);
    return state_->free_count;
}

std::size_t ProxyPool::busy() const {
    std::lock_guard lock(state_->mutex);
    return state_->busy_count;
}

std::size_t ProxyPool::dead() const {
    std::lock_guard lock(state_->mutex);
    return state_->dead_count;
}

std::size_t ProxyPool::bound() const {
    std::lock_guard lock(state_->mutex);
    return state_->binding_by_login.size();
}
