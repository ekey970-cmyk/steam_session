#pragma once

#include "steam/cm_client.h"
#include "tf2/econ_item.h"
#include "tf2/language.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/// C++-порт DoctorMcKay/node-tf2 (GC app 440 поверх SteamCmClient).
class TeamFortress2 {
public:
    using ItemHandler = std::function<void(const Tf2EconItem&)>;
    using ItemChangedHandler = std::function<void(const Tf2EconItem& old_item, const Tf2EconItem& new_item)>;
    using DebugHandler = std::function<void(std::string_view)>;

    explicit TeamFortress2(SteamCmClient& cm);

    [[nodiscard]] bool have_gc_session() const noexcept { return have_gc_session_; }
    [[nodiscard]] bool backpack_ready() const noexcept { return backpack_.has_value(); }
    [[nodiscard]] const std::vector<Tf2EconItem>& backpack() const;

    void set_on_connected(std::function<void(std::uint32_t version)> cb) { on_connected_ = std::move(cb); }
    void set_on_backpack_loaded(std::function<void()> cb) { on_backpack_loaded_ = std::move(cb); }
    void set_on_item_acquired(ItemHandler cb) { on_item_acquired_ = std::move(cb); }
    void set_on_item_removed(ItemHandler cb) { on_item_removed_ = std::move(cb); }
    void set_on_item_changed(ItemChangedHandler cb) { on_item_changed_ = std::move(cb); }
    void set_on_debug(DebugHandler cb) { on_debug_ = std::move(cb); }

    /// ClientGamesPlayed(440) + периодический ClientHello, пока нет Welcome.
    [[nodiscard]] std::expected<void, CmError> start();

    /// Снять «в игре» и остановить hello.
    void stop();

    /// Читать CM/GC до timeout (heartbeat внутри SteamCmClient::poll).
    [[nodiscard]] std::expected<void, CmError> poll(std::chrono::milliseconds timeout);

    /// Ждать have_gc_session + backpack, либо ошибка/таймаут.
    [[nodiscard]] std::expected<void, CmError> wait_ready(std::chrono::milliseconds timeout);

    void open_crate(std::uint64_t key_id, std::uint64_t crate_id);
    void delete_item(std::uint64_t item_id);
    void use_item(std::uint64_t item_id);
    void craft(std::span<const std::uint64_t> item_ids, std::int16_t recipe = -2);

private:
    SteamCmClient& cm_;
    bool in_tf2_ = false;
    bool have_gc_session_ = false;
    std::optional<std::vector<Tf2EconItem>> backpack_;
    std::chrono::steady_clock::time_point next_hello_{};
    bool hello_armed_ = false;

    std::function<void(std::uint32_t)> on_connected_;
    std::function<void()> on_backpack_loaded_;
    ItemHandler on_item_acquired_;
    ItemHandler on_item_removed_;
    ItemChangedHandler on_item_changed_;
    DebugHandler on_debug_;

    void debug(std::string_view msg);
    void maybe_send_hello();
    void on_gc_message(std::uint32_t app_id, std::uint32_t msg_type, std::vector<std::uint8_t> payload);
    void handle_so_create(std::span<const std::uint8_t> body);
    void handle_so_destroy(std::span<const std::uint8_t> body);
    void handle_so_update(std::span<const std::uint8_t> body);
    void handle_so_update_multiple(std::span<const std::uint8_t> body);
    void handle_so_subscribed(std::span<const std::uint8_t> body);
    void handle_so_subscription_check(std::span<const std::uint8_t> body);
    void apply_so_update(int type_id, std::span<const std::uint8_t> object_data);

    [[nodiscard]] bool send_proto(std::uint32_t msg_type, const std::vector<std::uint8_t>& body);
    [[nodiscard]] bool send_raw(std::uint32_t msg_type, std::span<const std::uint8_t> body);
};

/// Владеет CM + TF2 GC. Move-only.
class Tf2Session {
public:
    Tf2Session() = default;
    Tf2Session(Tf2Session&&) noexcept = default;
    Tf2Session& operator=(Tf2Session&&) noexcept = default;
    Tf2Session(const Tf2Session&) = delete;
    Tf2Session& operator=(const Tf2Session&) = delete;

    [[nodiscard]] SteamCmClient& cm() { return *cm_; }
    [[nodiscard]] TeamFortress2& tf2() { return *tf2_; }
    [[nodiscard]] bool ready() const { return cm_ && tf2_ && tf2_->have_gc_session() && tf2_->backpack_ready(); }

    /// refresh_token в ClientLogon.access_token (как node-steam-user).
    [[nodiscard]] static std::expected<Tf2Session, CmError> connect(std::string_view refresh_token,
                                                                    std::uint64_t steam_id64,
                                                                    const Proxy* proxy = nullptr);

private:
    std::unique_ptr<SteamCmClient> cm_;
    std::unique_ptr<TeamFortress2> tf2_;
};
