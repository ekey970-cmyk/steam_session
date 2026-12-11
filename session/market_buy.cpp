#include "session/steam_session.h"

#include "crypto/steam_crypto.h"
#include "http/http_client.h"
#include "market/market.h"

#include <chrono>
#include <cctype>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

constexpr char kUserAgent[] =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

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

HttpResponse http_community(const Proxy& proxy, std::string method, std::string url, std::string body,
                            const std::map<std::string, std::string>& cookies, std::string_view referer,
                            bool mobileconf = false) {
    HttpRequest request;
    request.method = std::move(method);
    request.url = std::move(url);
    request.body = std::move(body);
    request.proxy = proxy;
    request.connect_timeout_seconds = 8;
    request.timeout_seconds = 25;
    if (mobileconf) {
        request.headers = {
            {"User-Agent", "okhttp/4.9.2"},
            {"Accept", "application/json, text/plain, */*"},
            {"Origin", "https://steamcommunity.com"},
            {"X-Requested-With", "com.valvesoftware.android.steam.community"},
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

bool createbuyorder_http_ok(int status) {
    // Steam отдаёт 406 с JSON, когда нужна mobile confirmation на buy order.
    return (status >= 200 && status < 300) || status == 406;
}

std::int64_t unix_seconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

struct PendingConfirmation {
    std::string id;
    std::string nonce;
    std::string creator_id;
};

std::string json_id_like(std::string_view object, std::string_view key) {
    if (const auto as_string = json_string_field(object, key)) return *as_string;
    if (const auto as_int = json_int_field(object, key)) return std::to_string(*as_int);
    return {};
}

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

std::expected<void, LoginFailure> confirm_creator(SteamSession& session, const Proxy& proxy,
                                                  std::string_view creator_id) {
    if (session.identity_secret.empty()) {
        return std::unexpected(fail("подтверждение", "нет identity_secret"));
    }
    const std::string sid =
        session.login_result && !session.login_result->steam_id.empty() ? session.login_result->steam_id
                                                                        : session.steam_id;
    if (sid.empty()) return std::unexpected(fail("подтверждение", "нет steam_id"));
    const auto device = steam_device_id(sid);
    if (device.empty()) return std::unexpected(fail("подтверждение", "не собрать device id"));

    for (int attempt = 0; attempt < 10; ++attempt) {
        std::this_thread::sleep_for(attempt == 0 ? std::chrono::milliseconds(1200) : std::chrono::seconds(2));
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
            if (!creator_id.empty() && conf.creator_id == creator_id) matched.push_back(conf);
        }
        if (matched.empty()) {
            // fallback: confirm all pending (buy order confirmation id often matches creator)
            matched = confs;
        }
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
    return std::unexpected(fail("подтверждение", "confirmation закупки не найден"));
}

struct BuyOrderStatusSnapshot {
    std::int64_t purchased = 0;
    std::int64_t quantity = 0;
    std::int64_t quantity_remaining = 0;
    bool active = false;
    std::string raw;
};

std::expected<BuyOrderStatusSnapshot, LoginFailure> buy_order_status(SteamSession& session, const Proxy& proxy,
                                                                     std::string_view buy_order_id) {
    const std::string session_id =
        !session.login_result->session_id.empty() ? session.login_result->session_id
                                                 : session.login_result->cookies["sessionid"];
    const std::string url = "https://steamcommunity.com/market/getbuyorderstatus/?sessionid=" +
                            url_encode(session_id) + "&buy_orderid=" + url_encode(buy_order_id);
    auto response =
        http_community(proxy, "GET", url, {}, session.login_result->cookies, "https://steamcommunity.com/market/");
    absorb_cookies(session.login_result->cookies, response.set_cookie);
    if (!response.transport_error.empty()) {
        return std::unexpected(fail("buyorderstatus", "сеть: " + response.transport_error));
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected(fail("buyorderstatus", "HTTP " + std::to_string(response.status) + " " +
                                                          response.body.substr(0, 120)));
    }
    BuyOrderStatusSnapshot snap;
    snap.raw = response.body.substr(0, 400);
    snap.quantity = json_int_field(response.body, "quantity").value_or(0);
    snap.quantity_remaining = json_int_field(response.body, "quantity_remaining").value_or(snap.quantity);
    snap.active = json_truthy(response.body, "active") ||
                  (json_int_field(response.body, "active").value_or(0) != 0);
    if (const auto purchased = json_int_field(response.body, "purchased")) {
        snap.purchased = *purchased;
    } else if (snap.quantity > 0) {
        snap.purchased = snap.quantity - snap.quantity_remaining;
    }
    return snap;
}

std::expected<void, LoginFailure> cancel_buy_order(SteamSession& session, const Proxy& proxy,
                                                   std::string_view buy_order_id) {
    const std::string session_id =
        !session.login_result->session_id.empty() ? session.login_result->session_id
                                                 : session.login_result->cookies["sessionid"];
    std::string body = form_field("sessionid", session_id) + "&" + form_field("buy_orderid", buy_order_id);
    auto response = http_community(proxy, "POST", "https://steamcommunity.com/market/cancelbuyorder/", body,
                                   session.login_result->cookies, "https://steamcommunity.com/market/");
    absorb_cookies(session.login_result->cookies, response.set_cookie);
    if (!response.transport_error.empty()) {
        return std::unexpected(fail("cancelbuyorder", "сеть: " + response.transport_error));
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected(fail("cancelbuyorder", "HTTP " + std::to_string(response.status)));
    }
    return {};
}

}  // namespace

std::expected<MarketPurchaseResult, LoginFailure> SteamSession::buy_item_at_ask(
    const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id, std::int64_t quantity,
    const BuyAtAskOptions& options) {
    if (!signed_in() || !login_result) {
        return std::unexpected(fail("закупка", "нужна активная сессия (сначала sign_in)"));
    }
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(fail("прокси", "для закупки нужен прокси"));
    }
    if (market_hash_name.empty() || app_id == 0 || quantity <= 0) {
        return std::unexpected(fail("закупка", "нужны market_hash_name, app_id и quantity > 0"));
    }

    prepare_community_cookies(*this);
    const std::string session_id =
        !login_result->session_id.empty() ? login_result->session_id : login_result->cookies["sessionid"];
    if (session_id.empty()) return std::unexpected(fail("закупка", "нет sessionid"));

    auto wallet = fetch_wallet(proxy);
    if (!wallet) return std::unexpected(wallet.error());

    std::string country = region;
    if (country.empty()) {
        if (auto fetched = fetch_region(proxy)) country = *fetched;
        else country = "US";
    }

    Market market;
    auto ask = market.price_by_listing_ask(proxy, market_hash_name, app_id, wallet->currency, country,
                                           login_result->cookies);
    if (!ask) return std::unexpected(fail("ask", ask.error()));

    std::int64_t unit = ask->buyer_pays_minor;
    if (options.max_unit_minor > 0 && unit > options.max_unit_minor) {
        return std::unexpected(fail("ask", "ask " + std::to_string(unit) + " выше потолка " +
                                               std::to_string(options.max_unit_minor)));
    }
    if (options.bid_premium_minor > 0) unit += options.bid_premium_minor;
    if (options.max_unit_minor > 0 && unit > options.max_unit_minor) unit = options.max_unit_minor;
    const std::int64_t price_total = unit * quantity;
    if (wallet->balance_minor > 0 && wallet->balance_minor < price_total) {
        return std::unexpected(fail("баланс", "нужно " + std::to_string(price_total) + ", есть " +
                                                 std::to_string(wallet->balance_minor)));
    }

    const std::string listing_referer = "https://steamcommunity.com/market/listings/" + std::to_string(app_id) + "/" +
                                        url_encode(std::string(market_hash_name));

    auto post_order = [&](std::string_view confirmation_value) {
        std::string body = form_field("sessionid", session_id) + "&" +
                           form_field("currency", std::to_string(wallet->currency)) + "&" +
                           form_field("appid", std::to_string(app_id)) + "&" +
                           form_field("market_hash_name", market_hash_name) + "&" +
                           form_field("price_total", std::to_string(price_total)) + "&" +
                           form_field("quantity", std::to_string(quantity)) + "&" +
                           form_field("billing_state", "") + "&" + form_field("save_my_address", "0") + "&" +
                           form_field("confirmation", confirmation_value);
        return http_community(proxy, "POST", "https://steamcommunity.com/market/createbuyorder/", body,
                              login_result->cookies, listing_referer);
    };

    auto response = post_order("0");
    absorb_cookies(login_result->cookies, response.set_cookie);
    if (!response.transport_error.empty()) {
        return std::unexpected(fail("createbuyorder", "сеть: " + response.transport_error));
    }
    if (!createbuyorder_http_ok(response.status)) {
        return std::unexpected(fail("createbuyorder", "HTTP " + std::to_string(response.status) + " " +
                                                         response.body.substr(0, 160)));
    }

    bool confirmed = false;
    const bool needs_conf = json_truthy(response.body, "need_confirmation") ||
                            response.body.find("\"need_confirmation\":true") != std::string::npos ||
                            response.status == 406;
    if (needs_conf) {
        std::string conf_id = json_id_like(response.body, "confirmation_id");
        if (conf_id.empty()) {
            // nested "confirmation":{"confirmation_id":"..."}
            const auto nested = response.body.find("\"confirmation\"");
            if (nested != std::string::npos) conf_id = json_id_like(response.body.substr(nested), "confirmation_id");
        }
        if (conf_id.empty()) {
            return std::unexpected(fail("createbuyorder",
                                        "нужно confirmation, но id нет: " + response.body.substr(0, 200)));
        }
        auto ok = confirm_creator(*this, proxy, conf_id);
        if (!ok) return std::unexpected(ok.error());
        confirmed = true;

        // Как в браузере: после accept повторяем createbuyorder с confirmation_id.
        for (int retry = 0; retry < 6; ++retry) {
            if (retry > 0) std::this_thread::sleep_for(std::chrono::milliseconds(800));
            response = post_order(conf_id);
            absorb_cookies(login_result->cookies, response.set_cookie);
            if (!response.transport_error.empty()) {
                return std::unexpected(
                    fail("createbuyorder", "сеть после confirm: " + response.transport_error));
            }
            if (!createbuyorder_http_ok(response.status)) {
                return std::unexpected(fail("createbuyorder", "HTTP после confirm " +
                                                                  std::to_string(response.status) + " " +
                                                                  response.body.substr(0, 160)));
            }
            if (json_truthy(response.body, "need_confirmation")) {
                // confirm ещё не подхватился — ждём
                continue;
            }
            break;
        }
    }

    const auto success = json_int_field(response.body, "success");
    if (!success || *success != 1) {
        const auto message = json_string_field(response.body, "message")
                                 .value_or(response.body.substr(0, 180));
        return std::unexpected(fail("createbuyorder", std::string(message)));
    }

    MarketPurchaseResult result;
    result.buy_order_id = json_id_like(response.body, "buy_orderid");
    result.market_hash_name = std::string(market_hash_name);
    result.app_id = app_id;
    result.quantity_requested = quantity;
    result.unit_ask_minor = unit;
    result.price_total_minor = price_total;
    result.currency = wallet->currency;
    result.currency_iso = wallet->currency_iso;
    result.source = ask->source;
    result.confirmed = confirmed;

    // Ждём исполнения: при bid>=ask обычно сразу; при параллели ордер может быть active, пока не дойдут листинги.
    BuyOrderStatusSnapshot last_status;
    const auto deadline = std::chrono::steady_clock::now() + options.fill_wait;
    for (int poll = 0; poll < 64; ++poll) {
        if (result.buy_order_id.empty()) break;
        if (poll > 0) {
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(poll < 4 ? 700 : 1500));
        }
        auto status = buy_order_status(*this, proxy, result.buy_order_id);
        if (!status) break;
        last_status = *status;
        result.quantity_purchased = status->purchased;
        if (result.quantity_purchased >= quantity) break;
        if (!status->active && status->purchased <= 0) break;
        if (!status->active && status->purchased > 0) break;
    }
    if (result.quantity_purchased < quantity && !result.buy_order_id.empty() && options.cancel_unfilled) {
        (void)cancel_buy_order(*this, proxy, result.buy_order_id);
        if (result.quantity_purchased <= 0) {
            return std::unexpected(fail(
                "createbuyorder",
                "ордер " + result.buy_order_id + " не исполнился (bid=" + std::to_string(unit) +
                    "); status=" + (last_status.raw.empty() ? "?" : last_status.raw)));
        }
    }
    return result;
}
