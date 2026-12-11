#include "session/steam_session.h"

#include "crypto/steam_crypto.h"
#include "http/http_client.h"
#include "market/market.h"

#include <cctype>
#include <chrono>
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

std::optional<std::string> extract_json_assignment(std::string_view html, std::string_view name) {
    const std::string needle = std::string(name) + " ";
    auto at = html.find(name);
    while (at != std::string_view::npos) {
        auto i = at + name.size();
        while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i]))) ++i;
        if (i < html.size() && html[i] == '=') {
            ++i;
            while (i < html.size() && std::isspace(static_cast<unsigned char>(html[i]))) ++i;
            if (i < html.size() && html[i] == '{') {
                int depth = 0;
                for (std::size_t j = i; j < html.size(); ++j) {
                    if (html[j] == '{') ++depth;
                    else if (html[j] == '}') {
                        --depth;
                        if (depth == 0) return std::string(html.substr(i, j - i + 1));
                    }
                }
            }
        }
        at = html.find(name, at + 1);
    }
    (void)needle;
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
    if (i >= body.size() || body[i] < '0' || body[i] > '9') return std::nullopt;
    while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
        value = value * 10 + (body[i] - '0');
        ++i;
    }
    return neg ? -value : value;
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

bool json_truthy(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return false;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return false;
    std::size_t i = colon + 1;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    const auto rest = body.substr(i);
    if (rest.starts_with("true") || rest.starts_with("1")) return true;
    if (rest.starts_with("\"true\"") || rest.starts_with("\"1\"")) return true;
    return false;
}

bool json_success_or_pending(std::string_view body) {
    if (json_truthy(body, "success")) return true;
    if (const auto message = json_string_field(body, "message")) {
        if (message->find("confirmation") != std::string::npos) return true;
    }
    return false;
}

struct PendingConfirmation {
    std::string id;
    std::string nonce;
    int type = 0;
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
        while (i < body.size() && (std::isspace(static_cast<unsigned char>(body[i])) || body[i] == ',')) ++i;
        if (i >= body.size() || body[i] == ']') break;
        if (body[i] != '{') break;
        int depth = 0;
        std::size_t start = i;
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
        if (const auto type = json_int_field(object, "type")) conf.type = static_cast<int>(*type);
        conf.creator_id = json_id_like(object, "creator_id");
        if (conf.creator_id.empty()) conf.creator_id = json_id_like(object, "creator");
        if (!conf.id.empty() && !conf.nonce.empty()) out.push_back(std::move(conf));
    }
    return out;
}

HttpResponse http_community(const Proxy& proxy, std::string method, std::string url, std::string body,
                            const std::map<std::string, std::string>& cookies, std::string_view referer,
                            bool mobileconf, bool html_page = false) {
    HttpRequest request;
    request.method = std::move(method);
    request.url = std::move(url);
    request.body = std::move(body);
    request.proxy = proxy;
    request.connect_timeout_seconds = 15;
    request.timeout_seconds = 45;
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

std::expected<void, LoginFailure> confirm_market_listing(SteamSession& session, const Proxy& proxy,
                                                         std::string_view asset_id) {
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
        std::this_thread::sleep_for(attempt == 0 ? std::chrono::milliseconds(1500) : std::chrono::seconds(2));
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

        if (!json_truthy(listed.body, "success") && listed.body.find("\"success\":true") == std::string::npos) {
            const auto message = json_string_field(listed.body, "message").value_or(listed.body.substr(0, 160));
            return std::unexpected(fail("подтверждение", "getlist: " + std::string(message)));
        }

        auto confs = parse_confirmations(listed.body);
        std::vector<PendingConfirmation> matched;
        for (const auto& conf : confs) {
            if (!asset_id.empty() && conf.creator_id == asset_id) matched.push_back(conf);
        }
        if (matched.empty()) {
            for (const auto& conf : confs) {
                if (conf.type == 3) matched.push_back(conf);
            }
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
        if (!operated.transport_error.empty()) {
            return std::unexpected(fail("подтверждение", "сеть: " + operated.transport_error));
        }
        if (operated.status != 200) {
            const std::string get_url =
                "https://steamcommunity.com/mobileconf/ajaxop?" + body;
            operated = http_community(proxy, "GET", get_url, {}, session.login_result->cookies,
                                      "https://steamcommunity.com/mobileconf/conf", true);
        }
        if (operated.status != 200) {
            return std::unexpected(fail("подтверждение", "ajaxop HTTP " + std::to_string(operated.status)));
        }
        if (!json_truthy(operated.body, "success") && operated.body.find("\"success\":true") == std::string::npos) {
            const auto message = json_string_field(operated.body, "message").value_or("отклонено");
            return std::unexpected(fail("подтверждение", message));
        }
        return {};
    }
    return std::unexpected(fail("подтверждение", "confirmation продажи не найден"));
}

}  // namespace

std::expected<SteamWalletInfo, LoginFailure> SteamSession::fetch_wallet(const Proxy& proxy) {
    if (!signed_in() || !login_result) {
        return std::unexpected(fail("кошелёк", "нужна активная сессия (сначала sign_in)"));
    }
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(fail("прокси", "для кошелька нужен прокси"));
    }
    prepare_community_cookies(*this);

    // 1) Лёгкий JSON store (~единицы KB) вместо SSR HTML /market/ (~MB).
    {
        auto light = http_community(proxy, "GET", "https://store.steampowered.com/api/getfundwalletinfo/?l=english",
                                    {}, login_result->cookies, "https://store.steampowered.com/account/", false);
        absorb_cookies(login_result->cookies, light.set_cookie);
        if (light.transport_error.empty() && light.status >= 200 && light.status < 300) {
            // user_wallet.currency = "RUB" / "USD" / …
            int currency = 0;
            const auto wallet_at = light.body.find("\"user_wallet\"");
            const std::string_view scope =
                wallet_at == std::string::npos ? std::string_view(light.body)
                                               : std::string_view(light.body).substr(wallet_at);
            if (const auto currency_iso = json_string_field(scope, "currency");
                currency_iso && currency_iso->size() == 3) {
                currency = steam_currency_code(*currency_iso);
            }
            if (currency > 0) {
                SteamWalletInfo info;
                info.fees = default_market_fee_rules(currency);
                info.currency = currency;
                info.currency_iso = steam_currency_iso(currency);
                // amount в минорных единицах (строка или число).
                if (const auto amount = json_int_field(scope, "amount")) info.balance_minor = *amount;
                else if (const auto amount = json_string_field(scope, "amount")) {
                    std::int64_t value = 0;
                    for (char ch : *amount) {
                        if (ch >= '0' && ch <= '9') value = value * 10 + (ch - '0');
                    }
                    info.balance_minor = value;
                }
                return info;
            }
        }
    }

    // 2) Fallback: g_rgWalletInfo на /market/ (точно, но тяжело).
    std::string url = "https://steamcommunity.com/market/";
    HttpResponse response;
    for (int hop = 0; hop < 5; ++hop) {
        response =
            http_community(proxy, "GET", url, {}, login_result->cookies, "https://steamcommunity.com/", false, true);
        absorb_cookies(login_result->cookies, response.set_cookie);
        if (!response.transport_error.empty()) {
            return std::unexpected(fail("кошелёк", "сеть: " + response.transport_error));
        }
        if (response.status == 301 || response.status == 302 || response.status == 303 || response.status == 307 ||
            response.status == 308) {
            if (response.location.empty()) {
                return std::unexpected(fail("кошелёк", "market redirect без Location"));
            }
            if (response.location.find("login") != std::string::npos) {
                return std::unexpected(fail("кошелёк", "Steam отправил на логин"));
            }
            if (response.location.starts_with("http://") || response.location.starts_with("https://")) {
                url = response.location;
            } else if (response.location.starts_with("/")) {
                url = "https://steamcommunity.com" + response.location;
            } else {
                url = "https://steamcommunity.com/" + response.location;
            }
            continue;
        }
        break;
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected(fail("кошелёк", "market HTTP " + std::to_string(response.status)));
    }
    const auto wallet = extract_json_assignment(response.body, "g_rgWalletInfo");
    if (!wallet) return std::unexpected(fail("кошелёк", "g_rgWalletInfo не найден"));
    auto rules = parse_market_fee_rules(*wallet);
    if (!rules) return std::unexpected(fail("кошелёк", rules.error()));

    SteamWalletInfo info;
    info.fees = *rules;
    info.currency = rules->currency;
    info.currency_iso = steam_currency_iso(rules->currency);
    return info;
}

std::expected<std::string, LoginFailure> SteamSession::fetch_my_listings_render(const Proxy& proxy, int start,
                                                                                int count) {
    if (!signed_in() || !login_result) {
        return std::unexpected(fail("mylistings", "нужна активная сессия (сначала sign_in)"));
    }
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(fail("прокси", "для mylistings нужен прокси"));
    }
    prepare_community_cookies(*this);
    if (start < 0) start = 0;
    if (count <= 0) count = 100;
    const std::string url = "https://steamcommunity.com/market/mylistings/render/?query=&start=" +
                            std::to_string(start) + "&count=" + std::to_string(count);
    auto response =
        http_community(proxy, "GET", url, {}, login_result->cookies, "https://steamcommunity.com/market/", false);
    absorb_cookies(login_result->cookies, response.set_cookie);
    if (!response.transport_error.empty()) {
        return std::unexpected(fail("mylistings", "сеть: " + response.transport_error));
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected(fail("mylistings", "HTTP " + std::to_string(response.status)));
    }
    return response.body;
}

std::expected<void, LoginFailure> SteamSession::remove_market_listing(const Proxy& proxy,
                                                                      std::string_view listing_id) {
    if (!signed_in() || !login_result) {
        return std::unexpected(fail("removelisting", "нужна активная сессия (сначала sign_in)"));
    }
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(fail("прокси", "для removelisting нужен прокси"));
    }
    if (listing_id.empty()) {
        return std::unexpected(fail("removelisting", "пустой listing_id"));
    }
    prepare_community_cookies(*this);
    const std::string session_id =
        !login_result->session_id.empty() ? login_result->session_id : login_result->cookies["sessionid"];
    if (session_id.empty()) return std::unexpected(fail("removelisting", "нет sessionid"));

    const std::string url = "https://steamcommunity.com/market/removelisting/" + std::string(listing_id);
    const std::string body = form_field("sessionid", session_id);
    auto response = http_community(proxy, "POST", url, body, login_result->cookies,
                                   "https://steamcommunity.com/market/", false);
    absorb_cookies(login_result->cookies, response.set_cookie);
    if (!response.transport_error.empty()) {
        return std::unexpected(fail("removelisting", "сеть: " + response.transport_error));
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected(fail("removelisting", "HTTP " + std::to_string(response.status)));
    }
    if (response.body.find("\"success\":false") != std::string::npos ||
        response.body.find("\"success\": false") != std::string::npos) {
        return std::unexpected(fail("removelisting", "success=false"));
    }
    return {};
}

std::expected<MarketSellResult, LoginFailure> SteamSession::sell_item(const Proxy& proxy, const InventoryItem& item,
                                                                      std::int64_t buyer_pays_minor,
                                                                      const MarketFeeRules& rules) {
    if (!signed_in() || !login_result) {
        return std::unexpected(fail("продажа", "нужна активная сессия (сначала sign_in)"));
    }
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(fail("прокси", "для продажи нужен прокси"));
    }
    if (item.asset_id.empty() || item.app_id == 0 || item.context_id.empty()) {
        return std::unexpected(fail("продажа", "в InventoryItem нет asset_id/app_id/context_id"));
    }
    if (!item.marketable) {
        return std::unexpected(fail("продажа", "предмет нельзя выставить на маркет"));
    }
    if (buyer_pays_minor <= 0) {
        return std::unexpected(fail("продажа", "цена покупателя должна быть > 0"));
    }

    Market market;
    auto fees = market.proceeds_at_or_below(buyer_pays_minor, rules);
    if (!fees) return std::unexpected(fail("продажа", fees.error()));
    if (fees->receive_minor <= 0) {
        return std::unexpected(fail("продажа", "после комиссии сумма на баланс = 0"));
    }

    prepare_community_cookies(*this);
    if (login_result->session_id.empty() && login_result->cookies["sessionid"].empty()) {
        return std::unexpected(fail("продажа", "нет sessionid"));
    }
    const std::string session_id =
        !login_result->session_id.empty() ? login_result->session_id : login_result->cookies["sessionid"];

    const std::string sid =
        !login_result->steam_id.empty() ? login_result->steam_id : steam_id;
    const std::string referer = sid.empty() ? std::string("https://steamcommunity.com/market/")
                                            : "https://steamcommunity.com/profiles/" + sid + "/inventory";

    const std::string body =
        form_field("sessionid", session_id) + "&" + form_field("appid", std::to_string(item.app_id)) + "&" +
        form_field("contextid", item.context_id) + "&" + form_field("assetid", item.asset_id) + "&" +
        form_field("amount", std::to_string(item.amount == 0 ? 1 : item.amount)) + "&" +
        form_field("price", std::to_string(fees->receive_minor));

    HttpResponse response;
    for (int attempt = 0; attempt < 4; ++attempt) {
        response = http_community(proxy, "POST", "https://steamcommunity.com/market/sellitem/", body,
                                  login_result->cookies, referer, false);
        absorb_cookies(login_result->cookies, response.set_cookie);
        if (response.status == 429) {
            std::this_thread::sleep_for(std::chrono::seconds(6));
            continue;
        }
        if (!response.transport_error.empty() && attempt + 1 < 4) {
            std::this_thread::sleep_for(std::chrono::seconds(3 + attempt * 2));
            continue;
        }
        break;
    }
    if (!response.transport_error.empty()) {
        return std::unexpected(fail("продажа", "сеть: " + response.transport_error));
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected(fail("продажа", "sellitem HTTP " + std::to_string(response.status)));
    }
    if (!json_success_or_pending(response.body)) {
        const auto message = json_string_field(response.body, "message").value_or("листинг отклонён");
        return std::unexpected(fail("продажа", message));
    }

    MarketSellResult result;
    result.buyer_pays_minor = fees->buyer_pays_minor;
    result.receive_minor = fees->receive_minor;
    result.currency = fees->currency;
    result.currency_iso = fees->currency_iso;
    if (const auto listing = json_string_field(response.body, "listingid")) {
        result.listing_id = *listing;
    } else if (const auto listing = json_string_field(response.body, "listing_id")) {
        result.listing_id = *listing;
    }
    result.needs_mobile_confirmation =
        json_truthy(response.body, "requires_confirmation") ||
        json_truthy(response.body, "needs_mobile_confirmation") ||
        (json_string_field(response.body, "message").value_or({}).find("confirmation") != std::string::npos);

    if (result.needs_mobile_confirmation) {
        auto confirmed = confirm_market_listing(*this, proxy, item.asset_id);
        if (!confirmed) return std::unexpected(confirmed.error());
        result.confirmed = true;
    } else {
        result.confirmed = true;
    }
    return result;
}

MarketSellBatchResult SteamSession::sell_marketable_by_buy_orders(const Proxy& proxy,
                                                                  const SellByBuyOrdersOptions& options) {
    MarketSellBatchResult batch;
    batch.login = login;

    const Proxy& session_px = proxy;
    const Proxy& market_px = options.market_proxy ? *options.market_proxy : proxy;
    if (options.market_proxy) {
        batch.lines.push_back("market_proxy " + market_px.host + ":" + std::to_string(market_px.port));
    }

    // Context 16 (trade hold) на маркет не выставляется — не качаем лишнюю страницу инвентаря.
    auto inv = fetch_inventory(session_px, 730, "2", false);
    if (!inv) {
        batch.error = "inventory [" + inv.error().step + "] " + inv.error().message;
        return batch;
    }

    std::vector<const InventoryItem*> to_sell;
    std::map<std::string, std::int64_t> qty_by_name;
    std::map<std::string, std::uint32_t> app_by_name;
    for (const auto& item : inv->items) {
        if (!item.marketable || item.market_hash_name.empty() || item.context_id == "16") continue;
        to_sell.push_back(&item);
        qty_by_name[item.market_hash_name] += static_cast<std::int64_t>(item.amount == 0 ? 1 : item.amount);
        app_by_name[item.market_hash_name] = item.app_id == 0 ? 730u : item.app_id;
    }
    batch.candidates = static_cast<int>(to_sell.size());
    if (to_sell.empty()) {
        batch.error = "нет marketable предметов";
        return batch;
    }

    auto wallet = fetch_wallet(market_px);
    if (!wallet) {
        batch.error = "wallet [" + wallet.error().step + "] " + wallet.error().message;
        return batch;
    }
    std::string country = region;
    if (country.empty()) {
        if (auto fetched = fetch_region(session_px)) country = *fetched;
        else country = "US";
    }
    const auto& jar = login_result ? login_result->cookies : std::map<std::string, std::string>{};

    std::vector<MarketItemQuantity> request;
    request.reserve(qty_by_name.size());
    for (const auto& [name, qty] : qty_by_name) {
        request.push_back(MarketItemQuantity{name, qty, app_by_name[name]});
    }

    Market market;
    auto books = market.buy_books_for_quantities(market_px, request, wallet->currency, country, jar);
    if (!books) {
        batch.error = "buy_books: " + books.error();
        return batch;
    }

    std::map<std::string, std::vector<MarketBuyLevel>> levels_by_name;
    std::map<std::string, std::size_t> level_index;
    std::map<std::string, std::int64_t> level_remaining;
    for (const auto& slice : *books) {
        batch.lines.push_back("book " + slice.market_hash_name + " req=" + std::to_string(slice.requested_quantity) +
                              " covered=" + std::to_string(slice.covered_quantity) +
                              " levels=" + std::to_string(slice.levels.size()));
        if (slice.levels.empty()) continue;
        levels_by_name[slice.market_hash_name] = slice.levels;
        level_index[slice.market_hash_name] = 0;
        level_remaining[slice.market_hash_name] = slice.levels.front().quantity;
    }

    const auto gap = options.listing_gap.count() > 0 ? options.listing_gap : std::chrono::milliseconds(0);
    for (const auto* item : to_sell) {
        auto found = levels_by_name.find(item->market_hash_name);
        if (found == levels_by_name.end() || found->second.empty()) {
            batch.lines.push_back("skip " + item->market_hash_name + " asset=" + item->asset_id + " (нет buy)");
            ++batch.skipped;
            continue;
        }
        auto& idx = level_index[item->market_hash_name];
        auto& rem = level_remaining[item->market_hash_name];
        auto& levels = found->second;
        while (rem <= 0 && idx + 1 < levels.size()) {
            ++idx;
            rem = levels[idx].quantity;
        }
        if (rem <= 0 || idx >= levels.size()) {
            batch.lines.push_back("skip " + item->market_hash_name + " asset=" + item->asset_id + " (стакан исчерпан)");
            ++batch.skipped;
            continue;
        }
        const auto buyer = levels[idx].buyer_pays_minor;
        --rem;

        auto sold = sell_item(market_px, *item, buyer, wallet->fees);
        if (!sold) {
            batch.lines.push_back("FAIL " + item->market_hash_name + " asset=" + item->asset_id + " [" +
                                  sold.error().step + "] " + sold.error().message);
            ++batch.failed;
            if (gap.count() > 0) std::this_thread::sleep_for(gap);
            continue;
        }
        batch.lines.push_back("OK " + item->market_hash_name + " asset=" + item->asset_id +
                              " buyer=" + std::to_string(sold->buyer_pays_minor) +
                              " receive=" + std::to_string(sold->receive_minor) +
                              " listing=" + (sold->listing_id.empty() ? "?" : sold->listing_id));
        ++batch.listed_ok;
        if (gap.count() > 0) std::this_thread::sleep_for(gap);
    }
    return batch;
}
