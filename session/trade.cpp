#include "session/steam_session.h"

#include "crypto/steam_crypto.h"
#include "http/http_client.h"

#include <cctype>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr char kUserAgent[] =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
constexpr std::uint64_t kSteamIdBase = 76561197960265728ULL;

LoginFailure fail(std::string step, std::string message) {
    return LoginFailure{std::move(step), std::move(message)};
}

std::string cookie_header(const std::map<std::string, std::string>& jar) {
    std::string header;
    for (const auto& [name, value] : jar) {
        if (!header.empty()) header += "; ";
        header += name;
        header += '=';
        header += value;
    }
    return header;
}

void absorb_cookies(std::map<std::string, std::string>& jar, const std::vector<std::string>& set_cookie) {
    for (const auto& header : set_cookie) {
        const auto pair = header.substr(0, header.find(';'));
        const auto split = pair.find('=');
        if (split == std::string::npos || split == 0) continue;
        jar[pair.substr(0, split)] = pair.substr(split + 1);
    }
}

std::string form_field(std::string_view name, std::string_view value) {
    return std::string(name) + "=" + url_encode(value);
}

void prepare_community_cookies(SteamSession& session) {
    if (!session.login_result) return;
    const std::string sid =
        !session.login_result->steam_id.empty() ? session.login_result->steam_id : session.steam_id;
    if (!session.login_result->session_id.empty()) {
        session.login_result->cookies["sessionid"] = session.login_result->session_id;
    }
    if (!sid.empty() && !session.login_result->access_token.empty()) {
        session.login_result->cookies["steamLoginSecure"] = sid + "%7C%7C" + session.login_result->access_token;
    }
}

std::string session_steam_id(const SteamSession& session) {
    if (session.login_result && !session.login_result->steam_id.empty()) return session.login_result->steam_id;
    return session.steam_id;
}

std::string session_id_of(const SteamSession& session) {
    if (!session.login_result) return {};
    if (!session.login_result->session_id.empty()) return session.login_result->session_id;
    const auto it = session.login_result->cookies.find("sessionid");
    return it == session.login_result->cookies.end() ? std::string{} : it->second;
}

std::optional<std::uint64_t> parse_u64(std::string_view text) {
    if (text.empty()) return std::nullopt;
    std::uint64_t value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return std::nullopt;
        value = value * 10 + static_cast<std::uint64_t>(ch - '0');
    }
    return value;
}

std::string partner_account_id(std::string_view steam_id64) {
    const auto id = parse_u64(steam_id64);
    if (!id || *id < kSteamIdBase) return {};
    return std::to_string(*id - kSteamIdBase);
}

bool json_truthy(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return false;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return false;
    std::size_t i = colon + 1;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    const auto rest = body.substr(i);
    return rest.starts_with("true") || rest.starts_with("1") || rest.starts_with("\"true\"") ||
           rest.starts_with("\"1\"");
}

std::optional<std::string> json_string_field(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    std::size_t i = colon + 1;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    if (i >= body.size() || body[i] != '"') return std::nullopt;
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

std::optional<std::int64_t> json_int_field(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    std::size_t i = colon + 1;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    if (i < body.size() && body[i] == '"') ++i;
    if (i >= body.size() || (body[i] != '-' && (body[i] < '0' || body[i] > '9'))) return std::nullopt;
    std::int64_t value = 0;
    const bool neg = body[i] == '-';
    if (neg) ++i;
    while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
        value = value * 10 + (body[i] - '0');
        ++i;
    }
    return neg ? -value : value;
}

std::string json_id_like(std::string_view object, std::string_view key) {
    if (const auto as_string = json_string_field(object, key)) return *as_string;
    if (const auto as_int = json_int_field(object, key)) return std::to_string(*as_int);
    return {};
}

HttpResponse http_community(const Proxy& proxy, std::string method, std::string url, std::string body,
                            const std::map<std::string, std::string>& cookies, std::string_view referer,
                            bool mobileconf = false, bool html_page = false) {
    HttpRequest request;
    request.method = std::move(method);
    request.url = std::move(url);
    request.body = std::move(body);
    request.proxy = proxy;
    request.connect_timeout_seconds = 8;
    request.timeout_seconds = 30;
    if (mobileconf) {
        request.headers = {
            {"User-Agent", "okhttp/4.9.2"},
            {"Accept", "application/json, text/plain, */*"},
            {"Origin", "https://steamcommunity.com"},
            {"X-Requested-With", "com.valvesoftware.android.steam.community"},
            {"Cookie", cookie_header(cookies)},
            {"Referer", std::string(referer)},
        };
    } else if (html_page) {
        request.headers = {
            {"User-Agent", kUserAgent},
            {"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
            {"Cookie", cookie_header(cookies)},
            {"Referer", std::string(referer)},
        };
    } else {
        request.headers = {
            {"User-Agent", kUserAgent},
            {"Accept", "application/json, text/javascript, */*; q=0.01"},
            {"Origin", "https://steamcommunity.com"},
            {"X-Requested-With", "XMLHttpRequest"},
            {"Cookie", cookie_header(cookies)},
            {"Referer", std::string(referer)},
        };
    }
    if (!request.body.empty()) request.content_type = "application/x-www-form-urlencoded";
    return http_send(request);
}

bool item_ok_for_trade(const InventoryItem& item) {
    if (item.app_id == 0 || item.context_id.empty() || item.asset_id.empty() || item.amount == 0) return false;
    if (item.trade_protected) return false;
    return true;
}

std::string assets_json(std::span<const InventoryItem> items) {
    std::string json = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i) json += ',';
        json += "{\"appid\":" + std::to_string(items[i].app_id) + ",\"contextid\":\"" + items[i].context_id +
                "\",\"amount\":" + std::to_string(items[i].amount) + ",\"assetid\":\"" + items[i].asset_id + "\"}";
    }
    json += "]";
    return json;
}

std::string json_tradeoffer(std::span<const InventoryItem> give, std::span<const InventoryItem> receive) {
    return std::string("{\"newversion\":true,\"version\":2,\"me\":{\"assets\":") + assets_json(give) +
           ",\"currency\":[],\"ready\":false},\"them\":{\"assets\":" + assets_json(receive) +
           ",\"currency\":[],\"ready\":false}}";
}

std::string extract_query_value(std::string_view body, std::string_view key) {
    const auto needle = std::string(key) + "=";
    for (std::size_t from = 0;;) {
        const auto pos = body.find(needle, from);
        if (pos == std::string_view::npos) return {};
        const bool url_sep = pos == 0 || body[pos - 1] == '?' || body[pos - 1] == '&' ||
                             (pos >= 5 && body.substr(pos - 5, 5) == "&amp;");
        if (!url_sep) {
            from = pos + needle.size();
            continue;
        }
        auto start = pos + needle.size();
        auto end = start;
        while (end < body.size()) {
            const auto ch = static_cast<unsigned char>(body[end]);
            if (ch == '"' || ch == '\'' || ch == '&' || ch == '<' || ch == ' ' || ch == '\n' || ch == '\r') break;
            ++end;
        }
        return std::string(body.substr(start, end - start));
    }
}

std::string absolute_steam_url(std::string_view location, std::string_view current_url) {
    if (location.empty()) return {};
    if (location.starts_with("https://") || location.starts_with("http://")) return std::string(location);
    if (location.starts_with("//")) return std::string("https:") + std::string(location);
    if (location.starts_with('/')) {
        const auto scheme = current_url.find("://");
        if (scheme == std::string_view::npos) return std::string(location);
        const auto host_end = current_url.find('/', scheme + 3);
        const auto origin = host_end == std::string_view::npos ? current_url : current_url.substr(0, host_end);
        return std::string(origin) + std::string(location);
    }
    return std::string(location);
}

std::string parse_trade_token_from_body(std::string_view body) {
    std::string token;
    const auto key = body.find("trade_offer_access_token");
    if (key != std::string_view::npos) {
        const auto colon = body.find(':', key);
        const auto quote = colon == std::string_view::npos ? std::string_view::npos : body.find('"', colon);
        if (quote != std::string_view::npos) {
            const auto end = body.find('"', quote + 1);
            if (end != std::string_view::npos) token = std::string(body.substr(quote + 1, end - quote - 1));
        }
    }
    if (token.empty()) {
        const auto url = body.find("tradeoffer/new/");
        if (url != std::string_view::npos) token = extract_query_value(body.substr(url, 400), "token");
    }
    if (token.empty()) token = extract_query_value(body, "token");
    return token;
}

std::expected<std::string, LoginFailure> fetch_trade_token(SteamSession& session, const Proxy& proxy) {
    prepare_community_cookies(session);
    const std::string sid = session_steam_id(session);
    // /my/... часто даёт 302 на /profiles/<id>/... — идём сразу на профиль и руками follow Location.
    std::string url = sid.empty() ? "https://steamcommunity.com/my/tradeoffers/privacy"
                                  : ("https://steamcommunity.com/profiles/" + sid + "/tradeoffers/privacy");

    HttpResponse response;
    for (int hop = 0; hop < 6; ++hop) {
        response = http_community(proxy, "GET", url, {}, session.login_result->cookies,
                                  "https://steamcommunity.com/my/", false, true);
        absorb_cookies(session.login_result->cookies, response.set_cookie);
        if (!response.transport_error.empty()) {
            return std::unexpected(fail("trade_token", "сеть: " + response.transport_error));
        }
        if (response.status == 301 || response.status == 302 || response.status == 303 || response.status == 307 ||
            response.status == 308) {
            const auto next = absolute_steam_url(response.location, url);
            if (next.empty()) {
                return std::unexpected(fail("trade_token", "redirect без Location"));
            }
            url = next;
            continue;
        }
        break;
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected(fail("trade_token", "HTTP " + std::to_string(response.status) +
                                                       (response.location.empty() ? "" : " -> " + response.location)));
    }
    auto token = parse_trade_token_from_body(response.body);
    if (token.empty()) return std::unexpected(fail("trade_token", "token не найден на /tradeoffers/privacy"));
    return token;
}

struct PendingConfirmation {
    std::string id;
    std::string nonce;
    std::string creator_id;
};

std::vector<PendingConfirmation> parse_confirmations(std::string_view body) {
    std::vector<PendingConfirmation> out;
    auto conf_at = body.find("\"conf\"");
    if (conf_at == std::string_view::npos) return out;
    const auto array_at = body.find('[', conf_at);
    if (array_at == std::string_view::npos) return out;
    std::size_t i = array_at + 1;
    while (i < body.size()) {
        while (i < body.size() && body[i] != '{' && body[i] != ']') ++i;
        if (i >= body.size() || body[i] == ']') break;
        const auto start = i;
        int depth = 0;
        for (; i < body.size(); ++i) {
            if (body[i] == '{') ++depth;
            else if (body[i] == '}') {
                --depth;
                if (depth == 0) {
                    ++i;
                    break;
                }
            }
        }
        const auto object = body.substr(start, i - start);
        PendingConfirmation conf;
        conf.id = json_id_like(object, "id");
        conf.nonce = json_id_like(object, "nonce");
        conf.creator_id = json_id_like(object, "creator_id");
        if (conf.creator_id.empty()) conf.creator_id = json_id_like(object, "creator");
        if (!conf.id.empty() && !conf.nonce.empty()) out.push_back(std::move(conf));
    }
    return out;
}

std::expected<void, LoginFailure> confirm_trade_offer(SteamSession& session, const Proxy& proxy,
                                                      std::string_view trade_offer_id,
                                                      std::chrono::milliseconds first_gap) {
    if (session.identity_secret.empty()) {
        return std::unexpected(fail("подтверждение", "нет identity_secret"));
    }
    const std::string sid = session_steam_id(session);
    if (sid.empty()) return std::unexpected(fail("подтверждение", "нет steam_id"));
    const auto device = steam_device_id(sid);
    if (device.empty()) return std::unexpected(fail("подтверждение", "не собрать device id"));

    for (int attempt = 0; attempt < 10; ++attempt) {
        std::this_thread::sleep_for(attempt == 0 ? first_gap : std::chrono::seconds(2));
        const auto ts = unix_seconds();
        const auto hash = confirmation_hash(session.identity_secret, "conf", ts);
        if (hash.empty()) return std::unexpected(fail("подтверждение", "не собрать confirmation hash"));
        const std::string list_url =
            "https://steamcommunity.com/mobileconf/getlist?p=" + url_encode(device) + "&a=" + url_encode(sid) +
            "&k=" + url_encode(hash) + "&t=" + std::to_string(ts) + "&m=react&tag=conf";
        auto listed = http_community(proxy, "GET", list_url, {}, session.login_result->cookies,
                                     "https://steamcommunity.com/mobileconf/conf", true);
        absorb_cookies(session.login_result->cookies, listed.set_cookie);
        if (!listed.transport_error.empty()) {
            return std::unexpected(fail("подтверждение", "сеть: " + listed.transport_error));
        }
        if (listed.status == 429) continue;
        if (listed.status < 200 || listed.status >= 300) {
            return std::unexpected(fail("подтверждение", "getlist HTTP " + std::to_string(listed.status)));
        }

        auto confs = parse_confirmations(listed.body);
        std::vector<PendingConfirmation> matched;
        for (const auto& conf : confs) {
            if (!trade_offer_id.empty() && conf.creator_id == trade_offer_id) matched.push_back(conf);
        }
        if (matched.empty()) matched = confs;
        if (matched.empty()) continue;

        const auto op_ts = unix_seconds();
        const auto op_hash = confirmation_hash(session.identity_secret, "accept", op_ts);
        if (op_hash.empty()) return std::unexpected(fail("подтверждение", "не собрать accept hash"));
        std::string body = form_field("op", "allow") + "&" + form_field("p", device) + "&" + form_field("a", sid) +
                           "&" + form_field("k", op_hash) + "&" + form_field("t", std::to_string(op_ts)) + "&" +
                           form_field("m", "react") + "&" + form_field("tag", "accept");
        for (const auto& conf : matched) {
            body += "&" + form_field("cid", conf.id) + "&" + form_field("ck", conf.nonce);
        }
        auto operated = http_community(proxy, "POST", "https://steamcommunity.com/mobileconf/ajaxop", body,
                                       session.login_result->cookies, "https://steamcommunity.com/mobileconf/conf",
                                       true);
        absorb_cookies(session.login_result->cookies, operated.set_cookie);
        if (operated.status != 200) {
            return std::unexpected(fail("подтверждение", "ajaxop HTTP " + std::to_string(operated.status)));
        }
        if (!json_truthy(operated.body, "success")) {
            return std::unexpected(fail("подтверждение", json_string_field(operated.body, "message")
                                                             .value_or("отклонено")));
        }
        return {};
    }
    return std::unexpected(fail("подтверждение", "confirmation трейда не найден"));
}

}  // namespace

std::expected<TradeResult, LoginFailure> SteamSession::send_trade_offer(
    const Proxy& proxy, std::string_view partner_account_id, std::string_view trade_token,
    std::span<const InventoryItem> give, const TradeOptions& options) {
    if (give.empty()) {
        return std::unexpected(fail("трейд", "нужен хотя бы один предмет give"));
    }
    if (partner_account_id.empty() || trade_token.empty()) {
        return std::unexpected(fail("трейд", "нужны partner_account_id и trade_token"));
    }
    for (const auto& item : give) {
        if (!item_ok_for_trade(item)) {
            return std::unexpected(fail("трейд", "некорректный/trade-protected предмет"));
        }
    }
    if (auto ok = ensure_signed_in(proxy); !ok) return std::unexpected(ok.error());
    prepare_community_cookies(*this);

    const auto partner_acc = parse_u64(partner_account_id);
    if (!partner_acc) return std::unexpected(fail("трейд", "partner_account_id не число"));
    const std::string partner_sid = std::to_string(*partner_acc + kSteamIdBase);

    const std::string my_session = session_id_of(*this);
    if (my_session.empty()) return std::unexpected(fail("трейд", "нет sessionid отправителя"));

    const std::string referer = "https://steamcommunity.com/tradeoffer/new/?partner=" +
                                std::string(partner_account_id) + "&token=" + url_encode(trade_token);

    {
        auto page = http_community(proxy, "GET", referer, {}, login_result->cookies,
                                   "https://steamcommunity.com/my/tradeoffers/", false, true);
        absorb_cookies(login_result->cookies, page.set_cookie);
    }
    {
        const std::string ack = form_field("sessionid", my_session) + "&" + form_field("message", "1");
        auto acknowledged =
            http_community(proxy, "POST", "https://steamcommunity.com/trade/new/acknowledge", ack,
                           login_result->cookies, "https://steamcommunity.com/trade/new");
        absorb_cookies(login_result->cookies, acknowledged.set_cookie);
    }

    std::string create_params = "{\"trade_offer_access_token\":\"";
    for (unsigned char ch : trade_token) {
        if (ch == '"' || ch == '\\') create_params.push_back('\\');
        create_params.push_back(static_cast<char>(ch));
    }
    create_params += "\"}";

    const std::string body =
        form_field("sessionid", my_session) + "&" + form_field("serverid", "1") + "&" +
        form_field("partner", partner_sid) + "&" + form_field("tradeoffermessage", options.message) + "&" +
        form_field("json_tradeoffer", json_tradeoffer(give, {})) + "&" + form_field("captcha", "") + "&" +
        form_field("trade_offer_create_params", create_params);

    auto sent = http_community(proxy, "POST", "https://steamcommunity.com/tradeoffer/new/send", body,
                               login_result->cookies, referer);
    absorb_cookies(login_result->cookies, sent.set_cookie);
    if (!sent.transport_error.empty()) {
        return std::unexpected(fail("create_offer", "сеть: " + sent.transport_error));
    }
    if (sent.status < 200 || sent.status >= 300) {
        return std::unexpected(fail("create_offer", "HTTP " + std::to_string(sent.status) + " " +
                                                        sent.body.substr(0, 160)));
    }
    if (const auto err = json_string_field(sent.body, "strError")) {
        return std::unexpected(fail("create_offer", *err));
    }
    const std::string offer_id = json_id_like(sent.body, "tradeofferid");
    if (offer_id.empty()) {
        return std::unexpected(fail("create_offer", "нет tradeofferid: " + sent.body.substr(0, 180)));
    }

    TradeResult result;
    result.trade_offer_id = offer_id;
    result.state = k_trade_state_active;
    if (json_truthy(sent.body, "needs_mobile_confirmation")) {
        auto confirmed = confirm_trade_offer(*this, proxy, offer_id, options.confirm_gap);
        if (!confirmed) return std::unexpected(confirmed.error());
        result.sender_confirmed = true;
        result.state = k_trade_state_active;
    }
    return result;
}

std::expected<TradeResult, LoginFailure> SteamSession::trade_with(const Proxy& proxy, SteamSession& partner,
                                                                  const Proxy& partner_proxy,
                                                                  std::span<const InventoryItem> give,
                                                                  std::span<const InventoryItem> receive,
                                                                  const TradeOptions& options) {
    if (give.empty() && receive.empty()) {
        return std::unexpected(fail("трейд", "нужен хотя бы один предмет give или receive"));
    }
    for (const auto& item : give) {
        if (!item_ok_for_trade(item)) {
            return std::unexpected(fail("трейд", "некорректный/trade-protected предмет у отправителя"));
        }
    }
    for (const auto& item : receive) {
        if (!item_ok_for_trade(item)) {
            return std::unexpected(fail("трейд", "некорректный/trade-protected предмет у партнёра"));
        }
    }

    if (auto ok = ensure_signed_in(proxy); !ok) return std::unexpected(ok.error());
    if (auto ok = partner.ensure_signed_in(partner_proxy); !ok) {
        return std::unexpected(LoginFailure{"partner_sign_in", ok.error().step + ": " + ok.error().message});
    }

    prepare_community_cookies(*this);
    prepare_community_cookies(partner);

    const std::string my_sid = session_steam_id(*this);
    const std::string partner_sid = session_steam_id(partner);
    if (my_sid.empty() || partner_sid.empty()) {
        return std::unexpected(fail("трейд", "нет steam_id у одной из сессий"));
    }
    const auto partner_account = partner_account_id(partner_sid);
    if (partner_account.empty()) return std::unexpected(fail("трейд", "не разобрать partner account id"));

    auto token = fetch_trade_token(partner, partner_proxy);
    if (!token) return std::unexpected(token.error());

    const std::string my_session = session_id_of(*this);
    if (my_session.empty()) return std::unexpected(fail("трейд", "нет sessionid отправителя"));

    const std::string referer =
        "https://steamcommunity.com/tradeoffer/new/?partner=" + partner_account + "&token=" + url_encode(*token);

    // Страница new + acknowledge (как в браузере).
    {
        auto page = http_community(proxy, "GET", referer, {}, login_result->cookies,
                                   "https://steamcommunity.com/my/tradeoffers/", false, true);
        absorb_cookies(login_result->cookies, page.set_cookie);
    }
    {
        const std::string ack = form_field("sessionid", my_session) + "&" + form_field("message", "1");
        auto acknowledged =
            http_community(proxy, "POST", "https://steamcommunity.com/trade/new/acknowledge", ack,
                           login_result->cookies, "https://steamcommunity.com/trade/new");
        absorb_cookies(login_result->cookies, acknowledged.set_cookie);
    }

    std::string create_params = "{\"trade_offer_access_token\":\"";
    for (unsigned char ch : *token) {
        if (ch == '"' || ch == '\\') create_params.push_back('\\');
        create_params.push_back(static_cast<char>(ch));
    }
    create_params += "\"}";

    const std::string body =
        form_field("sessionid", my_session) + "&" + form_field("serverid", "1") + "&" +
        form_field("partner", partner_sid) + "&" + form_field("tradeoffermessage", options.message) + "&" +
        form_field("json_tradeoffer", json_tradeoffer(give, receive)) + "&" + form_field("captcha", "") + "&" +
        form_field("trade_offer_create_params", create_params);

    auto sent = http_community(proxy, "POST", "https://steamcommunity.com/tradeoffer/new/send", body,
                               login_result->cookies, referer);
    absorb_cookies(login_result->cookies, sent.set_cookie);
    if (!sent.transport_error.empty()) {
        return std::unexpected(fail("create_offer", "сеть: " + sent.transport_error));
    }
    if (sent.status < 200 || sent.status >= 300) {
        return std::unexpected(fail("create_offer", "HTTP " + std::to_string(sent.status) + " " +
                                                        sent.body.substr(0, 160)));
    }
    if (const auto err = json_string_field(sent.body, "strError")) {
        return std::unexpected(fail("create_offer", *err));
    }
    const std::string offer_id = json_id_like(sent.body, "tradeofferid");
    if (offer_id.empty()) {
        return std::unexpected(fail("create_offer", "нет tradeofferid: " + sent.body.substr(0, 180)));
    }

    TradeResult result;
    result.trade_offer_id = offer_id;

    const bool need_sender_conf = json_truthy(sent.body, "needs_mobile_confirmation");
    if (need_sender_conf) {
        auto confirmed = confirm_trade_offer(*this, proxy, offer_id, options.confirm_gap);
        if (!confirmed) return std::unexpected(confirmed.error());
        result.sender_confirmed = true;
    }

    // Accept от партнёра.
    const std::string partner_session = session_id_of(partner);
    if (partner_session.empty()) return std::unexpected(fail("accept", "нет sessionid партнёра"));
    const std::string accept_referer = "https://steamcommunity.com/tradeoffer/" + offer_id;
    const std::string accept_body = form_field("sessionid", partner_session) + "&" + form_field("serverid", "1") +
                                    "&" + form_field("tradeofferid", offer_id) + "&" + form_field("partner", my_sid) +
                                    "&" + form_field("captcha", "");
    auto accepted =
        http_community(partner_proxy, "POST", "https://steamcommunity.com/tradeoffer/" + offer_id + "/accept",
                       accept_body, partner.login_result->cookies, accept_referer);
    absorb_cookies(partner.login_result->cookies, accepted.set_cookie);
    if (!accepted.transport_error.empty()) {
        return std::unexpected(fail("accept", "сеть: " + accepted.transport_error));
    }
    if (accepted.status < 200 || accepted.status >= 300) {
        return std::unexpected(fail("accept", "HTTP " + std::to_string(accepted.status) + " " +
                                                   accepted.body.substr(0, 160)));
    }
    if (const auto err = json_string_field(accepted.body, "strError")) {
        return std::unexpected(fail("accept", *err));
    }
    result.trade_id = json_id_like(accepted.body, "tradeid");
    if (json_truthy(accepted.body, "needs_mobile_confirmation")) {
        auto confirmed = confirm_trade_offer(partner, partner_proxy, offer_id, options.confirm_gap);
        if (!confirmed) return std::unexpected(confirmed.error());
        result.receiver_confirmed = true;
    }

    result.state = k_trade_state_accepted;
    return result;
}

std::expected<std::string, LoginFailure> SteamSession::fetch_trade_offer_url(const Proxy& proxy) {
    auto token = fetch_trade_token(*this, proxy);
    if (!token) return std::unexpected(token.error());
    const std::string sid = session_steam_id(*this);
    if (sid.empty()) return std::unexpected(fail("trade_url", "нет steam_id"));
    std::uint64_t steam_id64 = 0;
    try {
        steam_id64 = std::stoull(sid);
    } catch (...) {
        return std::unexpected(fail("trade_url", "steam_id не число"));
    }
    if (steam_id64 < kSteamIdBase) return std::unexpected(fail("trade_url", "steam_id слишком мал"));
    const auto partner = steam_id64 - kSteamIdBase;
    return "https://steamcommunity.com/tradeoffer/new/?partner=" + std::to_string(partner) +
           "&token=" + *token;
}
