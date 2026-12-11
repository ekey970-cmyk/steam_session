#include "session/inventory.h"

#include "crypto/steam_crypto.h"
#include "http/http_client.h"
#include "session/steam_session.h"

#include <cctype>
#include <charconv>
#include <chrono>
#include <ctime>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

LoginFailure fail(std::string step, std::string message) {
    return LoginFailure{std::move(step), std::move(message)};
}

std::string cookie_header(const std::map<std::string, std::string>& jar) {
    std::string header;
    for (const auto& [name, value] : jar) {
        if (!header.empty()) header += "; ";
        header += name + "=" + value;
    }
    return header;
}

std::optional<std::string> json_string_field(std::string_view object, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = object.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = object.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    std::size_t i = colon + 1;
    while (i < object.size() && std::isspace(static_cast<unsigned char>(object[i]))) ++i;
    if (i >= object.size()) return std::nullopt;
    if (object[i] == '"') {
        std::string value;
        for (++i; i < object.size(); ++i) {
            if (object[i] == '\\' && i + 1 < object.size()) {
                const char next = object[++i];
                if (next == 'n') value.push_back('\n');
                else if (next == 't') value.push_back('\t');
                else if (next == 'r') value.push_back('\r');
                else value.push_back(next);
                continue;
            }
            if (object[i] == '"') return value;
            value.push_back(object[i]);
        }
        return std::nullopt;
    }
    if (std::isdigit(static_cast<unsigned char>(object[i])) || object[i] == '-') {
        const auto start = i;
        if (object[i] == '-') ++i;
        while (i < object.size() && std::isdigit(static_cast<unsigned char>(object[i]))) ++i;
        return std::string(object.substr(start, i - start));
    }
    return std::nullopt;
}

std::optional<bool> json_bool_field(std::string_view object, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = object.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = object.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    std::size_t i = colon + 1;
    while (i < object.size() && std::isspace(static_cast<unsigned char>(object[i]))) ++i;
    if (object.substr(i).starts_with("true") || object.substr(i).starts_with("1")) return true;
    if (object.substr(i).starts_with("false") || object.substr(i).starts_with("0")) return false;
    return std::nullopt;
}

std::optional<std::uint64_t> json_u64_field(std::string_view object, std::string_view key) {
    const auto text = json_string_field(object, key);
    if (!text || text->empty()) return std::nullopt;
    std::uint64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text->data(), text->data() + text->size(), value);
    if (ec != std::errc{} || ptr != text->data() + text->size()) return std::nullopt;
    return value;
}

std::optional<std::string_view> json_array_slice(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto bracket = body.find('[', key_at + pattern.size());
    if (bracket == std::string_view::npos) return std::nullopt;
    int depth = 0;
    for (std::size_t i = bracket; i < body.size(); ++i) {
        const char ch = body[i];
        if (ch == '"') {
            ++i;
            while (i < body.size()) {
                if (body[i] == '\\') {
                    i += 2;
                    continue;
                }
                if (body[i] == '"') break;
                ++i;
            }
            continue;
        }
        if (ch == '[') ++depth;
        else if (ch == ']') {
            --depth;
            if (depth == 0) return body.substr(bracket, i - bracket + 1);
        }
    }
    return std::nullopt;
}

std::vector<std::string_view> json_top_objects(std::string_view array) {
    std::vector<std::string_view> objects;
    if (array.empty() || array.front() != '[') return objects;
    int depth = 0;
    std::size_t obj_start = std::string_view::npos;
    for (std::size_t i = 0; i < array.size(); ++i) {
        const char ch = array[i];
        if (ch == '"') {
            ++i;
            while (i < array.size()) {
                if (array[i] == '\\') {
                    i += 2;
                    continue;
                }
                if (array[i] == '"') break;
                ++i;
            }
            continue;
        }
        if (ch == '{' || ch == '[') {
            if (ch == '{' && depth == 1) obj_start = i;
            ++depth;
        } else if (ch == '}' || ch == ']') {
            --depth;
            if (ch == '}' && depth == 1 && obj_start != std::string_view::npos) {
                objects.push_back(array.substr(obj_start, i - obj_start + 1));
                obj_start = std::string_view::npos;
            }
        }
    }
    return objects;
}

std::int64_t parse_cache_expiration(std::string_view object) {
    const auto text = json_string_field(object, "cache_expiration");
    if (!text || text->empty()) return 0;
    if (text->size() >= 19 && (*text)[4] == '-') {
        int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
        if (std::sscanf(text->c_str(), "%d-%d-%dT%d:%d:%d", &year, &month, &day, &hour, &minute, &second) == 6) {
            std::tm parts{};
            parts.tm_year = year - 1900;
            parts.tm_mon = month - 1;
            parts.tm_mday = day;
            parts.tm_hour = hour;
            parts.tm_min = minute;
            parts.tm_sec = second;
#if defined(_WIN32)
            return static_cast<std::int64_t>(_mkgmtime(&parts));
#else
            return static_cast<std::int64_t>(timegm(&parts));
#endif
        }
    }
    std::int64_t epoch = 0;
    const auto [ptr, ec] = std::from_chars(text->data(), text->data() + text->size(), epoch);
    if (ec == std::errc{} && ptr == text->data() + text->size() && epoch > 1'000'000'000) return epoch;
    return 0;
}

bool text_has_trade_hold(std::string_view value) {
    std::string lower(value);
    for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return lower.find("tradable after") != std::string::npos ||
           lower.find("tradable/marketable after") != std::string::npos ||
           lower.find("marketable after") != std::string::npos ||
           lower.find("trade protected") != std::string::npos ||
           lower.find("trade-protected") != std::string::npos ||
           lower.find("trade protection") != std::string::npos;
}

bool owner_descriptions_hold(std::string_view object) {
    const auto owners = json_array_slice(object, "owner_descriptions");
    if (!owners) return false;
    for (const auto row : json_top_objects(*owners)) {
        if (const auto value = json_string_field(row, "value")) {
            if (text_has_trade_hold(*value)) return true;
        }
    }
    return false;
}

std::unordered_map<std::string, std::string> parse_tags(std::string_view object) {
    std::unordered_map<std::string, std::string> tags;
    const auto array = json_array_slice(object, "tags");
    if (!array) return tags;
    for (const auto tag : json_top_objects(*array)) {
        auto category = json_string_field(tag, "category");
        if (!category || category->empty()) continue;
        auto name = json_string_field(tag, "localized_tag_name");
        if (!name || name->empty()) name = json_string_field(tag, "name");
        if (!name || name->empty()) name = json_string_field(tag, "internal_name");
        if (name && !name->empty()) tags.emplace(std::move(*category), std::move(*name));
    }
    return tags;
}

struct RawDescription {
    std::string class_id;
    std::string instance_id = "0";
    std::string name;
    std::string market_hash_name;
    std::string type;
    std::string icon_url;
    bool tradable = false;
    bool marketable = false;
    bool commodity = false;
    std::uint32_t app_id = 0;
    std::int64_t trade_lock_until = 0;
    std::unordered_map<std::string, std::string> tags;
};

struct RawAsset {
    std::string asset_id;
    std::string class_id;
    std::string instance_id = "0";
    std::uint64_t amount = 1;
    bool trade_protected = false;
    std::string context_id;
    std::uint32_t app_id = 0;
};

struct PageResult {
    std::vector<RawAsset> assets;
    std::vector<RawDescription> descriptions;
    std::string last_asset_id;
    bool more_items = false;
};

std::expected<PageResult, LoginFailure> parse_inventory_page(std::string_view body, std::uint32_t app_id,
                                                             std::string_view context_id, bool trade_protected) {
    if (body.find("\"success\":false") != std::string_view::npos ||
        body.find("\"success\": false") != std::string_view::npos) {
        return std::unexpected(fail("инвентарь", "Steam вернул success=false"));
    }

    PageResult page;
    if (const auto more = json_bool_field(body, "more_items")) page.more_items = *more;
    if (const auto last = json_string_field(body, "last_assetid")) page.last_asset_id = *last;

    if (const auto assets = json_array_slice(body, "assets")) {
        for (const auto object : json_top_objects(*assets)) {
            RawAsset asset;
            asset.asset_id = json_string_field(object, "assetid").value_or({});
            asset.class_id = json_string_field(object, "classid").value_or({});
            asset.instance_id = json_string_field(object, "instanceid").value_or("0");
            asset.amount = json_u64_field(object, "amount").value_or(1);
            if (asset.amount == 0) asset.amount = 1;
            asset.trade_protected = trade_protected;
            asset.context_id = std::string(context_id);
            asset.app_id = app_id;
            if (!asset.asset_id.empty() && !asset.class_id.empty()) page.assets.push_back(std::move(asset));
        }
    }

    if (const auto descriptions = json_array_slice(body, "descriptions")) {
        for (const auto object : json_top_objects(*descriptions)) {
            RawDescription description;
            description.class_id = json_string_field(object, "classid").value_or({});
            description.instance_id = json_string_field(object, "instanceid").value_or("0");
            description.name = json_string_field(object, "name").value_or({});
            description.market_hash_name =
                json_string_field(object, "market_hash_name").value_or(description.name);
            description.type = json_string_field(object, "type").value_or({});
            description.icon_url = json_string_field(object, "icon_url").value_or({});
            description.tradable = json_bool_field(object, "tradable").value_or(false);
            description.marketable = json_bool_field(object, "marketable").value_or(false);
            description.commodity = json_bool_field(object, "commodity").value_or(false);
            if (const auto app = json_u64_field(object, "appid")) {
                description.app_id = static_cast<std::uint32_t>(*app);
            } else {
                description.app_id = app_id;
            }
            description.trade_lock_until = parse_cache_expiration(object);
            if (owner_descriptions_hold(object)) {
                description.tradable = false;
                description.marketable = false;
            }
            description.tags = parse_tags(object);
            if (!description.class_id.empty()) page.descriptions.push_back(std::move(description));
        }
    }
    return page;
}

std::expected<PageResult, LoginFailure> request_inventory_page(SteamSession& session, const Proxy& proxy,
                                                               std::uint32_t app_id, std::string_view context_id,
                                                               std::string_view language, int count,
                                                               std::string_view start_asset_id,
                                                               bool trade_protected) {
    const std::string sid =
        session.login_result && !session.login_result->steam_id.empty() ? session.login_result->steam_id : session.steam_id;
    if (sid.empty()) return std::unexpected(fail("инвентарь", "нет steam_id"));

    std::string url = "https://steamcommunity.com/inventory/" + sid + "/" + std::to_string(app_id) + "/" +
                      std::string(context_id) + "?l=" + url_encode(language) + "&count=" + std::to_string(count);
    if (!start_asset_id.empty()) url += "&start_assetid=" + url_encode(start_asset_id);

    auto headers = std::vector<std::pair<std::string, std::string>>{
        {"Referer", "https://steamcommunity.com/profiles/" + sid + "/inventory"},
        {"Origin", "https://steamcommunity.com"},
        {"Accept", "application/json, text/javascript, */*; q=0.01"},
        {"X-Requested-With", "XMLHttpRequest"},
        {"Cookie", cookie_header(session.login_result->cookies)},
    };

    HttpRequest request;
    request.method = "GET";
    request.url = std::move(url);
    request.proxy = proxy;
    request.headers = std::move(headers);
    request.connect_timeout_seconds = 8;
    request.timeout_seconds = 30;

    HttpResponse response;
    for (int attempt = 0; attempt < 3; ++attempt) {
        response = http_send(request);
        if (response.status == 429) {
            std::this_thread::sleep_for(std::chrono::seconds(6));
            continue;
        }
        break;
    }
    if (!response.transport_error.empty()) {
        return std::unexpected(fail("инвентарь", response.transport_error));
    }
    if (response.status == 401 || response.status == 403) {
        return std::unexpected(fail("инвентарь", "community отклонил сессию"));
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected(fail("инвентарь", "inventory HTTP " + std::to_string(response.status)));
    }
    if (session.login_result) {
        for (const auto& header : response.set_cookie) {
            const auto pair = header.substr(0, header.find(';'));
            const auto split = pair.find('=');
            if (split == std::string::npos || split == 0) continue;
            session.login_result->cookies[pair.substr(0, split)] = pair.substr(split + 1);
        }
    }
    return parse_inventory_page(response.body, app_id, context_id, trade_protected);
}

}  // namespace

std::expected<InventorySnapshot, LoginFailure> SteamSession::fetch_inventory(const Proxy& proxy, std::uint32_t app_id,
                                                                             std::string_view context_id,
                                                                             bool include_trade_protected) {
    InventoryQuery query;
    query.app_id = app_id;
    query.context_id = std::string(context_id);
    query.include_trade_protected = include_trade_protected && (app_id == 730 && context_id == "2");

    if (!signed_in() || !login_result) {
        return std::unexpected(fail("инвентарь", "нужна активная сессия (сначала sign_in)"));
    }
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(fail("прокси", "для инвентаря нужен прокси"));
    }
    if (query.app_id == 0 || query.context_id.empty() || query.count <= 0) {
        return std::unexpected(fail("инвентарь", "некорректный InventoryQuery"));
    }

    const std::string sid = !login_result->steam_id.empty() ? login_result->steam_id : steam_id;
    if (sid.empty() || login_result->access_token.empty()) {
        return std::unexpected(fail("инвентарь", "в сессии нет steam_id или access_token"));
    }
    if (!login_result->session_id.empty()) login_result->cookies["sessionid"] = login_result->session_id;
    login_result->cookies["steamLoginSecure"] = sid + "%7C%7C" + login_result->access_token;

    std::vector<std::pair<std::string, bool>> contexts{{query.context_id, false}};
    if (query.include_trade_protected) contexts.emplace_back("16", true);

    std::vector<RawAsset> assets;
    std::unordered_map<std::string, RawDescription> descriptions;
    for (const auto& [ctx, trade_protected] : contexts) {
        std::string start;
        for (int page = 0; page < 50; ++page) {
            auto fetched = request_inventory_page(*this, proxy, query.app_id, ctx, query.language, query.count, start,
                                                  trade_protected);
            if (!fetched) {
                if (trade_protected) break;
                return std::unexpected(fetched.error());
            }
            for (auto& asset : fetched->assets) assets.push_back(std::move(asset));
            for (auto& description : fetched->descriptions) {
                const auto key = description.class_id + "_" + description.instance_id;
                descriptions.insert_or_assign(key, std::move(description));
            }
            if (!fetched->more_items || fetched->last_asset_id.empty()) break;
            start = fetched->last_asset_id;
        }
    }

    std::unordered_map<std::string, std::size_t> by_asset;
    std::vector<InventoryItem> items;
    items.reserve(assets.size());
    for (auto& asset : assets) {
        InventoryItem item;
        item.asset_id = std::move(asset.asset_id);
        item.class_id = asset.class_id;
        item.instance_id = asset.instance_id;
        item.app_id = asset.app_id;
        item.context_id = std::move(asset.context_id);
        item.amount = asset.amount;
        item.trade_protected = asset.trade_protected;

        const auto key = asset.class_id + "_" + asset.instance_id;
        if (const auto found = descriptions.find(key); found != descriptions.end()) {
            const auto& description = found->second;
            item.name = description.name;
            item.market_hash_name = description.market_hash_name;
            item.type = description.type;
            item.icon_url = description.icon_url;
            item.tradable = description.tradable && !item.trade_protected;
            item.marketable = description.marketable && !item.trade_protected;
            item.commodity = description.commodity;
            item.trade_lock_until = description.trade_lock_until;
            if (description.app_id != 0) item.app_id = description.app_id;
            item.tags = description.tags;
        } else {
            item.name = item.class_id;
            item.market_hash_name = item.class_id;
        }

        const auto existing = by_asset.find(item.asset_id);
        if (existing == by_asset.end()) {
            by_asset.emplace(item.asset_id, items.size());
            items.push_back(std::move(item));
        } else if (item.trade_protected && !items[existing->second].trade_protected) {
            items[existing->second] = std::move(item);
        }
    }

    (void)fetch_region(proxy);

    InventorySnapshot snapshot;
    snapshot.app_id = query.app_id;
    snapshot.context_id = query.context_id;
    snapshot.region = region;
    snapshot.fetched_at = unix_seconds();
    snapshot.items = std::move(items);
    inventory = snapshot;
    return snapshot;
}
