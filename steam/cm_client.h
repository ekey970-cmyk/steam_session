#pragma once

#include "http/proxy.h"
#include "steam/cm_types.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct CmError {
    std::string step;
    std::string message;
};

/// Минимальный Steam CM поверх WebSocket (как node-steam-user WS path).
/// Нужен refresh_token (в ClientLogon поле access_token — это refresh JWT).
class SteamCmClient {
public:
    using GcHandler = std::function<void(std::uint32_t app_id, std::uint32_t msg_type,
                                         std::vector<std::uint8_t> payload)>;

    SteamCmClient();
    ~SteamCmClient();

    SteamCmClient(const SteamCmClient&) = delete;
    SteamCmClient& operator=(const SteamCmClient&) = delete;

    [[nodiscard]] bool connected() const noexcept { return logged_on_; }
    [[nodiscard]] std::uint64_t steam_id64() const noexcept { return steam_id64_; }
    [[nodiscard]] int session_id() const noexcept { return session_id_; }

    /// Подключение к CM + ClientLogon(refresh_token). proxy опционален.
    [[nodiscard]] std::expected<void, CmError> connect_and_logon(std::string_view refresh_token,
                                                                 std::uint64_t steam_id64,
                                                                 const Proxy* proxy = nullptr);

    void disconnect();

    /// ClientGamesPlayedWithDataBlob — «в игре» для app_id (для GC нужен 440).
    [[nodiscard]] std::expected<void, CmError> games_played(std::span<const std::uint32_t> app_ids);

    /// ClientRequestFreeLicense — добавить бесплатные app в библиотеку (как ASF RequestFreeLicense).
    struct FreeLicenseResult {
        int eresult = 0;
        std::vector<std::uint32_t> granted_app_ids;
        std::vector<std::uint32_t> granted_package_ids;
    };
    [[nodiscard]] std::expected<FreeLicenseResult, CmError> request_free_license(
        std::span<const std::uint32_t> app_ids,
        std::chrono::milliseconds timeout = std::chrono::seconds(15));

    /// Отправка сообщения в GC (аналог steam-user sendToGC).
    [[nodiscard]] std::expected<void, CmError> send_to_gc(std::uint32_t app_id, std::uint32_t msg_type,
                                                          bool is_protobuf,
                                                          std::span<const std::uint8_t> payload);

    void set_gc_handler(GcHandler handler) { gc_handler_ = std::move(handler); }

    /// Читать входящие до timeout; шлёт heartbeat по необходимости.
    [[nodiscard]] std::expected<void, CmError> poll(std::chrono::milliseconds timeout);

private:
    void* curl_ = nullptr;  // CURL*
    bool logged_on_ = false;
    std::uint64_t steam_id64_ = 0;
    int session_id_ = 0;
    int heartbeat_seconds_ = 10;
    std::chrono::steady_clock::time_point next_heartbeat_{};
    GcHandler gc_handler_;
    std::vector<std::uint8_t> recv_buf_;

    bool free_license_pending_ = false;
    FreeLicenseResult free_license_result_{};

    [[nodiscard]] std::expected<std::vector<std::string>, CmError> pick_cm_endpoints(const Proxy* proxy);
    [[nodiscard]] std::expected<void, CmError> ws_connect(std::string_view endpoint, const Proxy* proxy);
    [[nodiscard]] std::expected<void, CmError> ws_send(std::span<const std::uint8_t> data);
    [[nodiscard]] std::expected<std::vector<std::uint8_t>, CmError> ws_recv(std::chrono::milliseconds timeout);

    [[nodiscard]] std::expected<void, CmError> send_message(steam_cm::EMsg msg,
                                                            const std::vector<std::uint8_t>& body_proto,
                                                            bool with_session_header,
                                                            std::uint32_t routing_appid = 0);

    void handle_net_message(std::span<const std::uint8_t> buffer);
    void handle_multi(std::span<const std::uint8_t> body);
    void maybe_heartbeat();
};
