#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

/// Статус банов одного SteamID64 из GetPlayerBans.
struct PlayerBanStatus {
    bool vac_banned = false;
    int vac_count = 0;
    bool game_banned = false;
    int game_count = 0;
    bool community_banned = false;
    std::string economy_ban = "none";
};

[[nodiscard]] inline bool has_vac_ban(const PlayerBanStatus& status) noexcept {
    return status.vac_banned || status.vac_count > 0;
}

/// Любая блокировка из GetPlayerBans: VAC, игровой, Community или Economy.
[[nodiscard]] inline bool has_any_ban(const PlayerBanStatus& status) noexcept {
    return has_vac_ban(status) || status.game_banned || status.game_count > 0 || status.community_banned ||
           (!status.economy_ban.empty() && status.economy_ban != "none");
}

struct PlayerBansOptions {
    std::size_t batch_size = 100;            ///< Steam принимает до 100 steamids за запрос.
    std::size_t parallel_requests = 8;       ///< Сколько batch-запросов одновременно.
    std::size_t max_attempts = 3;
    int connect_timeout_seconds = 5;
    int timeout_seconds = 15;
    int retry_delay_milliseconds = 250;
};

struct PlayerBansFetchResult {
    std::unordered_map<std::string, PlayerBanStatus> by_steam_id;
    std::size_t requests = 0;
    std::size_t retries = 0;
    std::chrono::milliseconds wall_time{0};
};

/// Читает `<STEAM_API_KEY>="..."` из config в стиле old/. Ключ в лог не пишется.
[[nodiscard]] std::expected<std::string, std::string> read_steam_api_key(const std::filesystem::path& config_path);

/// Нормализует индивидуальный SteamID64; пусто — невалидный.
[[nodiscard]] std::optional<std::string> normalize_steam_id64(std::string_view value);

/// GetPlayerBans/v1 пакетами до 100 id, с параллельными запросами.
[[nodiscard]] std::expected<PlayerBansFetchResult, std::string> fetch_player_bans(
    std::span<const std::string> steam_ids, std::string_view api_key, PlayerBansOptions options = {});
