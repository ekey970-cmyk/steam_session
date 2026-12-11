#include "session/account_pool.h"

#include "session/inventory.h"

#include <cstdio>
#include <fstream>
#include <utility>
#include <vector>

namespace {

bool wait_ready(std::condition_variable_any& ready, std::unique_lock<std::mutex>& lock,
                std::chrono::milliseconds timeout, std::stop_token stop, const auto& predicate) {
    return ready.wait_for(lock, stop, timeout, predicate);
}

}  // namespace

const char* account_acquire_error_name(AccountAcquireError error) noexcept {
    switch (error) {
        case AccountAcquireError::EmptyLogin: return "empty login";
        case AccountAcquireError::UnknownAccount: return "unknown account";
        case AccountAcquireError::DuplicateLogin: return "duplicate login";
        case AccountAcquireError::PoolExhausted: return "pool exhausted";
        case AccountAcquireError::DeadlineExceeded: return "deadline exceeded";
        case AccountAcquireError::Cancelled: return "cancelled";
    }
    return "unknown";
}

AccountLease::AccountLease(std::shared_ptr<AccountPoolState> state, std::size_t index, SteamSession* session)
    : state_(std::move(state)), index_(index), session_(session), active_(true) {}

AccountLease::AccountLease(AccountLease&& other) noexcept
    : state_(std::move(other.state_)),
      index_(other.index_),
      session_(other.session_),
      active_(other.active_) {
    other.active_ = false;
    other.index_ = 0;
    other.session_ = nullptr;
}

AccountLease& AccountLease::operator=(AccountLease&& other) noexcept {
    if (this == &other) return *this;
    release();
    state_ = std::move(other.state_);
    index_ = other.index_;
    session_ = other.session_;
    active_ = other.active_;
    other.active_ = false;
    other.index_ = 0;
    other.session_ = nullptr;
    return *this;
}

AccountLease::~AccountLease() { release(); }

void AccountLease::release() noexcept {
    if (!active_ || !state_) return;
    active_ = false;
    auto state = std::move(state_);
    const std::size_t index = index_;
    session_ = nullptr;
    {
        std::lock_guard lock(state->mutex);
        if (index >= state->slots.size()) return;
        auto& slot = state->slots[index];
        if (slot.status != AccountSlotStatus::Busy) return;
        slot.status = AccountSlotStatus::Free;
        state->free_list.push_back(index);
        ++state->free_count;
        if (state->busy_count > 0) --state->busy_count;
    }
    state->ready.notify_all();
}

AccountPool::AccountPool() : state_(std::make_shared<AccountPoolState>()) {}

std::expected<std::size_t, AccountAcquireError> AccountPool::add(SteamSession account) {
    if (account.login.empty()) return std::unexpected(AccountAcquireError::EmptyLogin);
    std::lock_guard lock(state_->mutex);
    if (state_->index_by_login.contains(account.login)) {
        return std::unexpected(AccountAcquireError::DuplicateLogin);
    }
    const std::size_t index = state_->slots.size();
    state_->index_by_login.emplace(account.login, index);
    state_->slots.push_back(AccountSlot{std::make_unique<SteamSession>(std::move(account)), AccountSlotStatus::Free});
    state_->free_list.push_back(index);
    ++state_->free_count;
    state_->ready.notify_one();
    return index;
}

std::expected<void, AccountAcquireError> AccountPool::add_many(std::span<SteamSession> accounts) {
    std::lock_guard lock(state_->mutex);
    state_->slots.reserve(state_->slots.size() + accounts.size());
    state_->free_list.reserve(state_->free_list.size() + accounts.size());
    for (SteamSession& account : accounts) {
        if (account.login.empty()) return std::unexpected(AccountAcquireError::EmptyLogin);
        if (state_->index_by_login.contains(account.login)) {
            return std::unexpected(AccountAcquireError::DuplicateLogin);
        }
        const std::size_t index = state_->slots.size();
        state_->index_by_login.emplace(account.login, index);
        state_->slots.push_back(AccountSlot{std::make_unique<SteamSession>(std::move(account)), AccountSlotStatus::Free});
        state_->free_list.push_back(index);
        ++state_->free_count;
    }
    if (!accounts.empty()) state_->ready.notify_all();
    return {};
}

std::expected<AccountLease, AccountAcquireError> AccountPool::acquire(std::chrono::milliseconds timeout,
                                                                      std::stop_token stop) {
    return acquire_impl({}, false, timeout, stop);
}

std::expected<AccountLease, AccountAcquireError> AccountPool::acquire_for(std::string_view login,
                                                                          std::chrono::milliseconds timeout,
                                                                          std::stop_token stop) {
    if (login.empty()) return std::unexpected(AccountAcquireError::EmptyLogin);
    return acquire_impl(login, true, timeout, stop);
}

std::size_t AccountPool::pop_free_index() {
    while (!state_->free_list.empty()) {
        const std::size_t index = state_->free_list.back();
        state_->free_list.pop_back();
        if (index < state_->slots.size() && state_->slots[index].status == AccountSlotStatus::Free) return index;
    }
    return static_cast<std::size_t>(-1);
}

std::expected<AccountLease, AccountAcquireError> AccountPool::acquire_impl(std::string_view login, bool by_login,
                                                                           std::chrono::milliseconds timeout,
                                                                           std::stop_token stop) {
    std::unique_lock lock(state_->mutex);

    std::size_t target = static_cast<std::size_t>(-1);
    if (by_login) {
        const auto found = state_->index_by_login.find(std::string(login));
        if (found == state_->index_by_login.end()) return std::unexpected(AccountAcquireError::UnknownAccount);
        target = found->second;
    }

    const auto ready_to_take = [&] {
        if (stop.stop_requested()) return true;
        if (by_login) return target < state_->slots.size() && state_->slots[target].status == AccountSlotStatus::Free;
        return state_->free_count > 0;
    };

    if (!ready_to_take()) {
        if (timeout == std::chrono::milliseconds::zero()) {
            return std::unexpected(AccountAcquireError::PoolExhausted);
        }
        if (!wait_ready(state_->ready, lock, timeout, stop, ready_to_take)) {
            if (stop.stop_requested()) return std::unexpected(AccountAcquireError::Cancelled);
            return std::unexpected(AccountAcquireError::DeadlineExceeded);
        }
    }
    if (stop.stop_requested()) return std::unexpected(AccountAcquireError::Cancelled);

    if (by_login) {
        if (target >= state_->slots.size() || state_->slots[target].status != AccountSlotStatus::Free) {
            return std::unexpected(AccountAcquireError::PoolExhausted);
        }
        return take_free(target);
    }

    const std::size_t index = pop_free_index();
    if (index == static_cast<std::size_t>(-1)) return std::unexpected(AccountAcquireError::PoolExhausted);
    return take_free(index);
}

AccountLease AccountPool::take_free(std::size_t index) {
    auto& slot = state_->slots[index];
    slot.status = AccountSlotStatus::Busy;
    if (state_->free_count > 0) --state_->free_count;
    ++state_->busy_count;
    return AccountLease(state_, index, slot.account.get());
}

bool AccountPool::contains(std::string_view login) const {
    std::lock_guard lock(state_->mutex);
    return state_->index_by_login.contains(std::string(login));
}

std::size_t AccountPool::size() const {
    std::lock_guard lock(state_->mutex);
    return state_->slots.size();
}

std::size_t AccountPool::available() const {
    std::lock_guard lock(state_->mutex);
    return state_->free_count;
}

std::size_t AccountPool::busy() const {
    std::lock_guard lock(state_->mutex);
    return state_->busy_count;
}

std::expected<BanExtractResult, std::string> AccountPool::extract_banned(std::string_view api_key,
                                                                         PlayerBansOptions options) {
    struct Snapshot {
        std::string login;
        std::string steam_id;
        std::size_t index = 0;
    };

    std::vector<Snapshot> snapshots;
    {
        std::lock_guard lock(state_->mutex);
        if (state_->busy_count != 0) {
            return std::unexpected(std::string("пул занят: сначала отпустите все lease"));
        }
        snapshots.reserve(state_->slots.size());
        for (std::size_t i = 0; i < state_->slots.size(); ++i) {
            const auto* account = state_->slots[i].account.get();
            if (!account) continue;
            snapshots.push_back(Snapshot{account->login, account->steam_id, i});
        }
    }

    std::vector<std::string> steam_ids;
    steam_ids.reserve(snapshots.size());
    std::size_t skipped_no_steam_id = 0;
    for (const auto& row : snapshots) {
        if (normalize_steam_id64(row.steam_id)) steam_ids.push_back(row.steam_id);
        else ++skipped_no_steam_id;
    }

    BanExtractResult out;
    out.skipped_no_steam_id = skipped_no_steam_id;
    if (steam_ids.empty()) {
        out.clean_remaining = snapshots.size();
        return out;
    }

    auto fetched = fetch_player_bans(steam_ids, api_key, options);
    if (!fetched) return std::unexpected(fetched.error());
    out.requests = fetched->requests;
    out.retries = fetched->retries;
    out.wall_time = fetched->wall_time;

    std::vector<SteamSession> banned_accounts;
    banned_accounts.reserve(snapshots.size());
    std::vector<AccountSlot> clean_slots;
    clean_slots.reserve(snapshots.size());
    std::unordered_map<std::string, std::size_t> clean_index;
    std::vector<std::size_t> clean_free;

    {
        std::lock_guard lock(state_->mutex);
        if (state_->busy_count != 0) {
            return std::unexpected(std::string("пул занят во время проверки банов"));
        }
        if (state_->slots.size() != snapshots.size()) {
            return std::unexpected(std::string("пул изменился во время проверки банов"));
        }

        for (const auto& row : snapshots) {
            if (row.index >= state_->slots.size() || !state_->slots[row.index].account) {
                return std::unexpected(std::string("слот аккаунта пропал во время проверки банов"));
            }
            auto& slot = state_->slots[row.index];
            if (slot.account->login != row.login) {
                return std::unexpected(std::string("логин в слоте изменился во время проверки банов"));
            }

            const auto normalized = normalize_steam_id64(slot.account->steam_id);
            bool banned = false;
            if (normalized) {
                const auto found = fetched->by_steam_id.find(*normalized);
                if (found == fetched->by_steam_id.end()) {
                    return std::unexpected("нет ответа GetPlayerBans для " + *normalized);
                }
                ++out.checked;
                banned = has_any_ban(found->second);
            }

            if (banned) {
                banned_accounts.push_back(std::move(*slot.account));
                ++out.banned_moved;
            } else {
                const std::size_t index = clean_slots.size();
                clean_index.emplace(slot.account->login, index);
                clean_free.push_back(index);
                clean_slots.push_back(AccountSlot{std::move(slot.account), AccountSlotStatus::Free});
            }
        }

        state_->slots = std::move(clean_slots);
        state_->index_by_login = std::move(clean_index);
        state_->free_list = std::move(clean_free);
        state_->free_count = state_->slots.size();
        state_->busy_count = 0;
        out.clean_remaining = state_->slots.size();
    }
    state_->ready.notify_all();

    if (auto added = out.banned_pool.add_many(banned_accounts); !added) {
        return std::unexpected(std::string("не удалось собрать banned_pool: ") +
                               account_acquire_error_name(added.error()));
    }
    return out;
}

namespace {

std::string json_escape(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (const unsigned char ch : value) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    return out;
}

void write_item_json(std::ostream& out, const InventoryItem& item) {
    out << "{\"asset_id\":\"" << json_escape(item.asset_id) << "\""
        << ",\"class_id\":\"" << json_escape(item.class_id) << "\""
        << ",\"instance_id\":\"" << json_escape(item.instance_id) << "\""
        << ",\"app_id\":" << item.app_id
        << ",\"context_id\":\"" << json_escape(item.context_id) << "\""
        << ",\"amount\":" << item.amount
        << ",\"name\":\"" << json_escape(item.name) << "\""
        << ",\"market_hash_name\":\"" << json_escape(item.market_hash_name) << "\""
        << ",\"type\":\"" << json_escape(item.type) << "\""
        << ",\"icon_url\":\"" << json_escape(item.icon_url) << "\""
        << ",\"tradable\":" << (item.tradable ? "true" : "false")
        << ",\"marketable\":" << (item.marketable ? "true" : "false")
        << ",\"commodity\":" << (item.commodity ? "true" : "false")
        << ",\"trade_protected\":" << (item.trade_protected ? "true" : "false")
        << ",\"trade_lock_until\":" << item.trade_lock_until
        << ",\"tags\":{";
    bool first_tag = true;
    for (const auto& [category, name] : item.tags) {
        if (!first_tag) out << ',';
        first_tag = false;
        out << "\"" << json_escape(category) << "\":\"" << json_escape(name) << "\"";
    }
    out << "}}";
}

}  // namespace

std::expected<std::size_t, std::string> AccountPool::write_inventories_json(
    const std::filesystem::path& path) const {
    std::lock_guard lock(state_->mutex);
    if (state_->busy_count != 0) {
        return std::unexpected(std::string("пул занят: сначала отпустите все lease"));
    }

    std::ofstream file(path);
    if (!file) return std::unexpected("не открыть файл: " + path.string());

    file << "[\n";
    std::size_t written = 0;
    for (const auto& slot : state_->slots) {
        if (!slot.account || !slot.account->inventory) continue;
        const auto& account = *slot.account;
        const auto& snap = *account.inventory;
        if (written) file << ",\n";
        const std::string region = !snap.region.empty() ? snap.region : account.region;
        file << "  {\"login\":\"" << json_escape(account.login) << "\""
             << ",\"steam_id\":\"" << json_escape(account.steam_id) << "\""
             << ",\"region\":\"" << json_escape(region) << "\""
             << ",\"app_id\":" << snap.app_id
             << ",\"context_id\":\"" << json_escape(snap.context_id) << "\""
             << ",\"fetched_at\":" << snap.fetched_at
             << ",\"items\":[";
        for (std::size_t i = 0; i < snap.items.size(); ++i) {
            if (i) file << ',';
            write_item_json(file, snap.items[i]);
        }
        file << "]}";
        ++written;
    }
    file << "\n]\n";
    if (!file) return std::unexpected(std::string("ошибка записи JSON инвентарей"));
    return written;
}
