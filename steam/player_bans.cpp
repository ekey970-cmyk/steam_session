#include "steam/player_bans.h"

#include "crypto/steam_crypto.h"
#include "http/http_client.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace {

std::string trim_copy(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    return std::string(value.substr(begin, end - begin));
}

std::optional<std::string> json_string_at(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    std::size_t i = colon + 1;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    if (i >= body.size()) return std::nullopt;
    if (body[i] == '"') {
        std::string value;
        for (++i; i < body.size(); ++i) {
            if (body[i] == '\\' && i + 1 < body.size()) {
                value.push_back(body[++i]);
                continue;
            }
            if (body[i] == '"') return value;
            value.push_back(body[i]);
        }
        return std::nullopt;
    }
    if (std::isdigit(static_cast<unsigned char>(body[i])) || body[i] == '-') {
        const auto start = i;
        if (body[i] == '-') ++i;
        while (i < body.size() && std::isdigit(static_cast<unsigned char>(body[i]))) ++i;
        return std::string(body.substr(start, i - start));
    }
    return std::nullopt;
}

std::optional<bool> json_bool_at(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    std::size_t i = colon + 1;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    if (body.substr(i).starts_with("true") || body.substr(i).starts_with("1")) return true;
    if (body.substr(i).starts_with("false") || body.substr(i).starts_with("0")) return false;
    return std::nullopt;
}

std::optional<int> json_nonneg_int_at(std::string_view body, std::string_view key) {
    const auto text = json_string_at(body, key);
    if (!text) return std::nullopt;
    int value = 0;
    const auto* begin = text->data();
    const auto* end = begin + text->size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || value < 0) return std::nullopt;
    return value;
}

bool parse_players(std::string_view body, const std::vector<std::string>& requested,
                   std::unordered_map<std::string, PlayerBanStatus>& output, std::string& error) {
    const auto players_key = body.find("\"players\"");
    if (players_key == std::string_view::npos) {
        error = "в ответе нет массива players";
        return false;
    }
    const auto array_begin = body.find('[', players_key);
    if (array_begin == std::string_view::npos) {
        error = "players не массив";
        return false;
    }

    std::unordered_map<std::string, PlayerBanStatus> batch;
    std::size_t search = array_begin;
    while (true) {
        const auto obj_begin = body.find('{', search);
        if (obj_begin == std::string_view::npos) break;
        const auto obj_end = body.find('}', obj_begin);
        if (obj_end == std::string_view::npos) break;
        const auto object = body.substr(obj_begin, obj_end - obj_begin + 1);
        search = obj_end + 1;

        auto steam_id = json_string_at(object, "SteamId");
        auto community = json_bool_at(object, "CommunityBanned");
        auto vac = json_bool_at(object, "VACBanned");
        auto vac_count = json_nonneg_int_at(object, "NumberOfVACBans");
        auto game_count = json_nonneg_int_at(object, "NumberOfGameBans");
        auto economy = json_string_at(object, "EconomyBan");
        if (!steam_id || !community || !vac || !vac_count || !game_count || !economy) {
            error = "у игрока в ответе неполные поля";
            return false;
        }
        auto normalized = normalize_steam_id64(*steam_id);
        if (!normalized) {
            error = "в ответе невалидный SteamId";
            return false;
        }
        PlayerBanStatus status;
        status.vac_banned = *vac || *vac_count > 0;
        status.vac_count = *vac_count;
        status.game_banned = *game_count > 0;
        status.game_count = *game_count;
        status.community_banned = *community;
        status.economy_ban = std::move(*economy);
        if (!batch.emplace(*normalized, std::move(status)).second) {
            error = "дубликат SteamId в ответе";
            return false;
        }
    }

    for (const auto& id : requested) {
        const auto found = batch.find(id);
        if (found == batch.end()) {
            error = "в ответе нет SteamId " + id;
            return false;
        }
        output.emplace(id, found->second);
    }
    return true;
}

bool retryable(int status) { return status == 0 || status == 429 || status >= 500; }

struct BatchJob {
    std::vector<std::string> ids;
    std::string csv;
};

std::expected<void, std::string> fetch_batch(const BatchJob& job, std::string_view api_key,
                                             const PlayerBansOptions& options, PlayerBansFetchResult& result,
                                             std::mutex& mutex) {
    const std::string url = "https://api.steampowered.com/ISteamUser/GetPlayerBans/v1/?key=" +
                            url_encode(api_key) + "&steamids=" + url_encode(job.csv);

    HttpResponse response;
    bool ok = false;
    std::size_t local_retries = 0;
    for (std::size_t attempt = 0; attempt < options.max_attempts; ++attempt) {
        HttpRequest request;
        request.method = "GET";
        request.url = url;
        request.connect_timeout_seconds = options.connect_timeout_seconds;
        request.timeout_seconds = options.timeout_seconds;
        response = http_send(request);
        if (response.status == 200 && response.transport_error.empty()) {
            ok = true;
            break;
        }
        if (!retryable(response.status) || attempt + 1 == options.max_attempts) break;
        ++local_retries;
        if (options.retry_delay_milliseconds > 0) {
            const auto delay = options.retry_delay_milliseconds * (1 << std::min<std::size_t>(attempt, 5));
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
    }

    {
        std::lock_guard lock(mutex);
        ++result.requests;
        result.retries += local_retries;
    }
    if (!ok) {
        if (response.status == 401 || response.status == 403) {
            return std::unexpected(std::string("Steam отклонил API key (HTTP ") + std::to_string(response.status) + ")");
        }
        if (response.status == 429) return std::unexpected(std::string("Steam rate limit (429)"));
        if (!response.transport_error.empty()) {
            return std::unexpected("сеть: " + response.transport_error);
        }
        return std::unexpected("GetPlayerBans HTTP " + std::to_string(response.status));
    }

    std::unordered_map<std::string, PlayerBanStatus> batch;
    std::string error;
    if (!parse_players(response.body, job.ids, batch, error)) return std::unexpected(std::move(error));

    std::lock_guard lock(mutex);
    result.by_steam_id.insert(batch.begin(), batch.end());
    return {};
}

}  // namespace

std::expected<std::string, std::string> read_steam_api_key(const std::filesystem::path& config_path) {
    std::ifstream file(config_path);
    if (!file) return std::unexpected("не открыть config: " + config_path.string());

    std::string line;
    std::string key;
    bool found = false;
    while (std::getline(file, line)) {
        line = trim_copy(line);
        if (line.empty() || line.starts_with('#') || line.starts_with("//")) continue;
        if (!line.starts_with("<STEAM_API_KEY>")) continue;
        if (found) return std::unexpected(std::string("дубликат STEAM_API_KEY"));
        const auto equal = line.find('=');
        if (equal == std::string::npos) return std::unexpected(std::string("битый STEAM_API_KEY"));
        const auto value = trim_copy(line.substr(equal + 1));
        if (value.size() < 2 || value.front() != '"' || value.back() != '"') {
            return std::unexpected(std::string("битый STEAM_API_KEY"));
        }
        key = value.substr(1, value.size() - 2);
        found = true;
    }
    if (!found || key.empty()) return std::unexpected(std::string("STEAM_API_KEY пуст или отсутствует"));
    if (key.size() != 32 || !std::all_of(key.begin(), key.end(), [](unsigned char ch) {
            return std::isxdigit(ch) != 0;
        })) {
        return std::unexpected(std::string("STEAM_API_KEY неверного формата"));
    }
    return key;
}

std::optional<std::string> normalize_steam_id64(std::string_view value) {
    const auto text = trim_copy(value);
    if (text.empty() || text.front() == '-') return std::nullopt;
    std::uint64_t numeric = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), numeric);
    if (ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    const auto universe = (numeric >> 56) & 0xff;
    const auto account_type = (numeric >> 52) & 0xf;
    const auto account_id = numeric & 0xffffffffULL;
    if (universe == 0 || account_type != 1 || account_id == 0) return std::nullopt;
    return std::to_string(numeric);
}

std::expected<PlayerBansFetchResult, std::string> fetch_player_bans(std::span<const std::string> steam_ids,
                                                                    std::string_view api_key,
                                                                    PlayerBansOptions options) {
    if (api_key.empty()) return std::unexpected(std::string("пустой API key"));
    if (options.batch_size == 0 || options.batch_size > 100) options.batch_size = 100;
    if (options.parallel_requests == 0) options.parallel_requests = 1;
    if (options.max_attempts == 0) options.max_attempts = 1;

    std::vector<std::string> unique;
    unique.reserve(steam_ids.size());
    std::unordered_map<std::string, bool> seen;
    for (const auto& id : steam_ids) {
        auto normalized = normalize_steam_id64(id);
        if (!normalized) continue;
        if (seen.emplace(*normalized, true).second) unique.push_back(std::move(*normalized));
    }
    if (unique.empty()) return std::unexpected(std::string("нет валидных SteamID64"));

    std::vector<BatchJob> jobs;
    jobs.reserve((unique.size() + options.batch_size - 1) / options.batch_size);
    for (std::size_t offset = 0; offset < unique.size(); offset += options.batch_size) {
        const auto end = std::min(offset + options.batch_size, unique.size());
        BatchJob job;
        job.ids.assign(unique.begin() + static_cast<std::ptrdiff_t>(offset),
                       unique.begin() + static_cast<std::ptrdiff_t>(end));
        for (std::size_t i = 0; i < job.ids.size(); ++i) {
            if (i) job.csv.push_back(',');
            job.csv += job.ids[i];
        }
        jobs.push_back(std::move(job));
    }

    PlayerBansFetchResult result;
    result.by_steam_id.reserve(unique.size());
    std::mutex mutex;
    std::string first_error;
    const auto started = std::chrono::steady_clock::now();

    for (std::size_t offset = 0; offset < jobs.size(); offset += options.parallel_requests) {
        const auto end = std::min(offset + options.parallel_requests, jobs.size());
        std::vector<std::thread> workers;
        workers.reserve(end - offset);
        for (std::size_t i = offset; i < end; ++i) {
            workers.emplace_back([&, i] {
                auto fetched = fetch_batch(jobs[i], api_key, options, result, mutex);
                if (!fetched) {
                    std::lock_guard lock(mutex);
                    if (first_error.empty()) first_error = std::move(fetched.error());
                }
            });
        }
        for (auto& worker : workers) worker.join();
        if (!first_error.empty()) return std::unexpected(first_error);
    }

    result.wall_time =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    return result;
}
