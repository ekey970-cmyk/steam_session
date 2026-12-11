#include "session/steam_session.h"

#include "auth/protobuf.h"
#include "crypto/steam_crypto.h"
#include "http/http_client.h"

#include <cctype>
#include <chrono>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr char kUserAgent[] =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";

struct Attempt {
    std::string client_id;
    std::string request_id;
    std::string steam_id;
    bool wants_device_code = false;
    bool wants_email_code = false;
};

struct Tokens {
    std::string access_token;
    std::string refresh_token;
};

LoginFailure fail(std::string step, std::string message) {
    return LoginFailure{std::move(step), std::move(message)};
}

bool transport_failed(const HttpResponse& response) {
    return !response.transport_error.empty() || response.status == 0;
}

void pause_after_response() {
    thread_local std::mt19937 generator{std::random_device{}()};
    std::uniform_int_distribution<int> gap_ms(300, 500);
    std::this_thread::sleep_for(std::chrono::milliseconds(gap_ms(generator)));
}

std::optional<std::string> json_string(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    const auto quote = body.find('"', colon + 1);
    if (quote == std::string_view::npos) return std::nullopt;
    std::string value;
    for (std::size_t i = quote + 1; i < body.size(); ++i) {
        if (body[i] == '\\' && i + 1 < body.size()) {
            value.push_back(body[++i]);
            continue;
        }
        if (body[i] == '"') return value;
        value.push_back(body[i]);
    }
    return std::nullopt;
}

bool looks_like_json(std::string_view body) {
    std::size_t i = 0;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    return i < body.size() && body[i] == '{';
}

std::optional<std::uint64_t> parse_u64(std::string_view text) {
    if (text.empty()) return std::nullopt;
    std::uint64_t value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return std::nullopt;
        value = value * 10 + static_cast<std::uint64_t>(ch - '0');
    }
    return value;
}

std::string form_field(std::string_view name, std::string_view value) {
    return std::string(name) + "=" + url_encode(value);
}

HttpResponse send_once(const Proxy& proxy, std::string method, std::string url, std::string body,
                       std::vector<std::pair<std::string, std::string>> headers) {
    HttpRequest request;
    request.method = std::move(method);
    request.url = std::move(url);
    request.body = std::move(body);
    request.proxy = proxy;
    request.headers = std::move(headers);
    request.headers.emplace_back("User-Agent", kUserAgent);
    request.headers.emplace_back("Accept", "*/*");
    if (!request.body.empty()) request.content_type = "application/x-www-form-urlencoded";
    return http_send(request);
}

std::expected<HttpResponse, LoginFailure> send_step(std::string_view step, const Proxy& proxy, std::string method,
                                                    std::string url, std::string body,
                                                    std::vector<std::pair<std::string, std::string>> headers,
                                                    bool pause_before) {
    if (pause_before) pause_after_response();
    HttpResponse response = send_once(proxy, method, url, body, headers);
    if (transport_failed(response)) response = send_once(proxy, method, url, body, headers);
    if (transport_failed(response)) return std::unexpected(fail(std::string(step), response.transport_error));
    if (!response.eresult.empty() && response.eresult != "1") {
        return std::unexpected(fail(std::string(step), "Steam вернул код " + response.eresult));
    }
    return response;
}

std::expected<std::int64_t, LoginFailure> query_time_offset(const Proxy& proxy) {
    auto response = send_step("время Steam", proxy, "POST", "https://api.steampowered.com/ITwoFactorService/QueryTime/v0001/",
                              {}, {}, false);
    if (!response) return std::unexpected(response.error());
    const auto local = unix_seconds();
    if (looks_like_json(response->body)) {
        if (const auto server = json_string(response->body, "server_time")) {
            if (const auto parsed = parse_u64(*server)) return static_cast<std::int64_t>(*parsed) - local;
        }
    }
    ProtobufReader reader(response->body);
    std::uint32_t field = 0;
    std::uint32_t wire = 0;
    while (reader.next(field, wire)) {
        if (field == 1 && wire == 0) {
            std::uint64_t server = 0;
            if (!reader.read_varint(server)) break;
            return static_cast<std::int64_t>(server) - local;
        }
        if (!reader.skip(wire)) break;
    }
    return 0;
}

struct RsaKey {
    std::string modulus;
    std::string exponent;
    std::string timestamp;
};

std::expected<RsaKey, LoginFailure> fetch_rsa_key(const Proxy& proxy, std::string_view login) {
    ProtobufWriter writer;
    writer.add_string(1, login);
    const auto encoded = encode_base64(writer.bytes());
    const std::string url = "https://api.steampowered.com/IAuthenticationService/GetPasswordRSAPublicKey/v1?account_name=" +
                            url_encode(login) + "&input_protobuf_encoded=" + url_encode(encoded);
    auto response = send_step("ключ пароля", proxy, "GET", url, {}, {}, true);
    if (!response) return std::unexpected(response.error());

    RsaKey key;
    if (looks_like_json(response->body)) {
        if (auto modulus = json_string(response->body, "publickey_mod")) key.modulus = std::move(*modulus);
        if (auto exponent = json_string(response->body, "publickey_exp")) key.exponent = std::move(*exponent);
        if (auto timestamp = json_string(response->body, "timestamp")) key.timestamp = std::move(*timestamp);
    } else {
        ProtobufReader reader(response->body);
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        while (reader.next(field, wire)) {
            if (field == 1 && wire == 2) {
                if (!reader.read_string(key.modulus)) break;
            } else if (field == 2 && wire == 2) {
                if (!reader.read_string(key.exponent)) break;
            } else if (field == 3 && wire == 0) {
                std::uint64_t timestamp = 0;
                if (!reader.read_varint(timestamp)) break;
                key.timestamp = std::to_string(timestamp);
            } else if (!reader.skip(wire)) {
                break;
            }
        }
    }
    if (key.modulus.empty() || key.exponent.empty() || key.timestamp.empty()) {
        return std::unexpected(fail("ключ пароля", "Steam не прислал ключ шифрования"));
    }
    return key;
}

// EAuthTokenPlatformType: SteamClient=1, WebBrowser=2.
std::expected<Attempt, LoginFailure> begin_auth(const Proxy& proxy, std::string_view login, std::string_view password,
                                                const RsaKey& key, int platform_type = 2) {
    std::string crypto_error;
    const auto encrypted = rsa_encrypt_password_base64(key.modulus, key.exponent, password, crypto_error);
    if (encrypted.empty()) return std::unexpected(fail("начало входа", crypto_error));

    const char* website = (platform_type == 1) ? "Client" : "Community";
    ProtobufWriter details;
    details.add_string(1, "steam-session");
    details.add_varint_field(2, static_cast<std::uint64_t>(platform_type));
    details.add_varint_field(3, 16);  // os_type Linux-ish
    ProtobufWriter writer;
    writer.add_string(1, "steam-session");
    writer.add_string(2, login);
    writer.add_string(3, encrypted);
    if (const auto timestamp = parse_u64(key.timestamp)) writer.add_varint_field(4, *timestamp);
    writer.add_bool(5, true);
    writer.add_varint_field(6, static_cast<std::uint64_t>(platform_type));
    writer.add_varint_field(7, 1);
    writer.add_string(8, website);
    writer.add_bytes(9, details.bytes());

    auto response = send_step("начало входа", proxy, "POST",
                              "https://api.steampowered.com/IAuthenticationService/BeginAuthSessionViaCredentials/v1/",
                              form_field("input_protobuf_encoded", encode_base64(writer.bytes())), {}, true);
    if (!response) return std::unexpected(response.error());

    Attempt attempt;
    auto read_confirmation = [](std::string_view nested, Attempt& target) {
        ProtobufReader inner(nested);
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        while (inner.next(field, wire)) {
            if (field == 1 && wire == 0) {
                std::uint64_t type = 0;
                if (!inner.read_varint(type)) return;
                if (type == 3) target.wants_device_code = true;
                if (type == 2) target.wants_email_code = true;
            } else if (!inner.skip(wire)) {
                return;
            }
        }
    };
    if (looks_like_json(response->body)) {
        if (auto client = json_string(response->body, "client_id")) attempt.client_id = std::move(*client);
        if (auto request = json_string(response->body, "request_id")) attempt.request_id = std::move(*request);
        if (auto steam = json_string(response->body, "steamid")) attempt.steam_id = std::move(*steam);
        if (response->body.find("\"confirmation_type\":3") != std::string::npos ||
            response->body.find("\"confirmation_type\": 3") != std::string::npos) {
            attempt.wants_device_code = true;
        }
    } else {
        ProtobufReader reader(response->body);
        std::uint32_t field = 0;
        std::uint32_t wire = 0;
        while (reader.next(field, wire)) {
            if (field == 1 && wire == 0) {
                std::uint64_t client_id = 0;
                if (!reader.read_varint(client_id)) break;
                attempt.client_id = std::to_string(client_id);
            } else if (field == 2 && wire == 2) {
                std::vector<std::uint8_t> request_id;
                if (!reader.read_bytes(request_id)) break;
                attempt.request_id = encode_base64(request_id);
            } else if (field == 4 && wire == 2) {
                std::vector<std::uint8_t> nested;
                if (!reader.read_bytes(nested)) break;
                read_confirmation(std::string_view(reinterpret_cast<const char*>(nested.data()), nested.size()), attempt);
            } else if (field == 5 && (wire == 0 || wire == 1)) {
                std::uint64_t steam_id = 0;
                const bool ok = wire == 0 ? reader.read_varint(steam_id) : reader.read_fixed64(steam_id);
                if (!ok) break;
                attempt.steam_id = std::to_string(steam_id);
            } else if (!reader.skip(wire)) {
                break;
            }
        }
    }
    if (attempt.client_id.empty() || attempt.request_id.empty() || attempt.steam_id.empty()) {
        return std::unexpected(fail("начало входа", "Steam не принял логин и пароль"));
    }
    return attempt;
}

std::expected<void, LoginFailure> submit_guard(const Proxy& proxy, const Attempt& attempt, std::string_view code) {
    ProtobufWriter writer;
    if (const auto client = parse_u64(attempt.client_id)) writer.add_varint_field(1, *client);
    if (const auto steam = parse_u64(attempt.steam_id)) writer.add_fixed64(2, *steam);
    writer.add_string(3, code);
    writer.add_varint_field(4, 3);
    auto response = send_step("код Guard", proxy, "POST",
                              "https://api.steampowered.com/IAuthenticationService/UpdateAuthSessionWithSteamGuardCode/v1/",
                              form_field("input_protobuf_encoded", encode_base64(writer.bytes())), {}, true);
    if (!response) return std::unexpected(response.error());
    return {};
}

std::expected<Tokens, LoginFailure> poll_tokens(const Proxy& proxy, const Attempt& attempt) {
    ProtobufWriter writer;
    if (const auto client = parse_u64(attempt.client_id)) writer.add_varint_field(1, *client);
    auto request_id = decode_base64(attempt.request_id);
    if (request_id.empty()) request_id.assign(attempt.request_id.begin(), attempt.request_id.end());
    writer.add_bytes(2, request_id);
    const auto body = form_field("input_protobuf_encoded", encode_base64(writer.bytes()));

    for (int attempt_number = 0; attempt_number < 4; ++attempt_number) {
        if (attempt_number > 0) std::this_thread::sleep_for(std::chrono::seconds(1));
        auto response = send_step("токены", proxy, "POST",
                                  "https://api.steampowered.com/IAuthenticationService/PollAuthSessionStatus/v1/", body, {},
                                  attempt_number == 0);
        if (!response) return std::unexpected(response.error());
        Tokens tokens;
        if (looks_like_json(response->body)) {
            if (auto refresh = json_string(response->body, "refresh_token")) tokens.refresh_token = std::move(*refresh);
            if (auto access = json_string(response->body, "access_token")) tokens.access_token = std::move(*access);
        } else if (!response->body.empty()) {
            ProtobufReader reader(response->body);
            std::uint32_t field = 0;
            std::uint32_t wire = 0;
            while (reader.next(field, wire)) {
                if (field == 3 && wire == 2) {
                    if (!reader.read_string(tokens.refresh_token)) break;
                } else if (field == 4 && wire == 2) {
                    if (!reader.read_string(tokens.access_token)) break;
                } else if (!reader.skip(wire)) {
                    break;
                }
            }
        }
        if (!tokens.access_token.empty() || !tokens.refresh_token.empty()) return tokens;
    }
    return std::unexpected(fail("токены", "Steam не выдал токен входа"));
}

std::string cookie_header(const std::map<std::string, std::string>& jar) {
    std::string header;
    for (const auto& [name, value] : jar) {
        if (!header.empty()) header += "; ";
        header += name + "=" + value;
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

std::string region_from_steam_country(std::string_view value) {
    std::string code;
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' || value[i] == '|') break;
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (std::isalpha(ch)) code.push_back(static_cast<char>(std::toupper(ch)));
        else if (!code.empty()) break;
    }
    return code.size() == 2 ? code : std::string{};
}

void apply_region_from_cookies(SteamSession& account) {
    if (!account.login_result) return;
    const auto found = account.login_result->cookies.find("steamCountry");
    if (found == account.login_result->cookies.end()) return;
    const auto code = region_from_steam_country(found->second);
    if (!code.empty()) account.region = code;
}

std::chrono::system_clock::time_point expiry_from_access_token(std::string_view token) {
    const auto first = token.find('.');
    if (first == std::string_view::npos) return {};
    const auto second = token.find('.', first + 1);
    if (second == std::string_view::npos) return {};
    std::string payload(token.substr(first + 1, second - first - 1));
    for (char& ch : payload) {
        if (ch == '-') ch = '+';
        else if (ch == '_') ch = '/';
    }
    while (payload.size() % 4 != 0) payload.push_back('=');
    const auto json = decode_base64(payload);
    const std::string text(json.begin(), json.end());
    const auto exp = text.find("\"exp\"");
    if (exp == std::string::npos) return {};
    const auto colon = text.find(':', exp);
    if (colon == std::string::npos) return {};
    std::size_t i = colon + 1;
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    std::uint64_t seconds = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        seconds = seconds * 10 + static_cast<std::uint64_t>(text[i] - '0');
        ++i;
    }
    if (seconds == 0) return {};
    return std::chrono::system_clock::time_point{std::chrono::seconds(seconds)};
}

struct FinalizedSession {
    std::string session_id;
    std::map<std::string, std::string> cookies;
};

std::expected<FinalizedSession, LoginFailure> finalize_session(const Proxy& proxy, const Tokens& tokens,
                                                               std::string_view steam_id) {
    auto community = send_step("кука сообщества", proxy, "GET", "https://steamcommunity.com/", {}, {}, true);
    std::map<std::string, std::string> jar;
    if (community) absorb_cookies(jar, community->set_cookie);
    if (!jar.contains("sessionid")) jar["sessionid"] = random_hex(12);

    auto headers = std::vector<std::pair<std::string, std::string>>{
        {"Origin", "https://steamcommunity.com"},
        {"Referer", "https://steamcommunity.com/"},
        {"Cookie", cookie_header(jar)},
    };
    const std::string body = form_field("nonce", tokens.refresh_token) + "&" + form_field("sessionid", jar["sessionid"]) +
                             "&redir=" + url_encode("https://steamcommunity.com/login/home/?goto=");
    auto finalized = send_step("завершение входа", proxy, "POST", "https://login.steampowered.com/jwt/finalizelogin", body,
                               headers, true);
    if (!finalized) return std::unexpected(finalized.error());
    absorb_cookies(jar, finalized->set_cookie);

    std::size_t search = 0;
    while (search < finalized->body.size()) {
        const auto url_key = finalized->body.find("\"url\"", search);
        if (url_key == std::string::npos) break;
        const auto url = json_string(std::string_view(finalized->body).substr(url_key), "url");
        const auto nonce = json_string(std::string_view(finalized->body).substr(url_key), "nonce");
        const auto auth = json_string(std::string_view(finalized->body).substr(url_key), "auth");
        search = url_key + 5;
        if (!url || !nonce || !auth || !url->starts_with("https://")) continue;
        const auto slash = url->find('/', 8);
        if (slash == std::string::npos) continue;
        const std::string transfer_body =
            form_field("nonce", *nonce) + "&" + form_field("auth", *auth) + "&" + form_field("steamID", steam_id);
        auto transferred = send_step("куки сайта", proxy, "POST", *url, transfer_body, headers, true);
        if (transferred) absorb_cookies(jar, transferred->set_cookie);
    }
    FinalizedSession out;
    out.session_id = jar["sessionid"];
    out.cookies = std::move(jar);
    return out;
}

void collect_uint_ids(std::string_view array_body, std::unordered_set<std::uint32_t>& output) {
    std::uint32_t value = 0;
    bool in_number = false;
    for (const char ch : array_body) {
        if (ch >= '0' && ch <= '9') {
            if (!in_number) {
                in_number = true;
                value = 0;
            }
            value = value * 10u + static_cast<std::uint32_t>(ch - '0');
        } else if (in_number) {
            if (value != 0) output.insert(value);
            in_number = false;
        }
    }
    if (in_number && value != 0) output.insert(value);
}

std::optional<std::string_view> json_array_after(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto bracket = body.find('[', key_at + pattern.size());
    if (bracket == std::string_view::npos) return std::nullopt;
    const auto end = body.find(']', bracket);
    if (end == std::string_view::npos) return std::nullopt;
    return body.substr(bracket, end - bracket + 1);
}

std::expected<LicenseSnapshot, LoginFailure> parse_store_userdata(std::string_view body) {
    LicenseSnapshot snapshot;
    if (const auto apps = json_array_after(body, "rgOwnedApps")) collect_uint_ids(*apps, snapshot.app_ids);
    if (const auto packages = json_array_after(body, "rgOwnedPackages")) {
        collect_uint_ids(*packages, snapshot.package_ids);
    }
    if (snapshot.app_ids.empty() && snapshot.package_ids.empty() && body.find("rgOwnedPackages") == std::string_view::npos) {
        return std::unexpected(fail("лицензии", "ответ store userdata без rgOwnedPackages"));
    }
    return snapshot;
}

std::expected<SteamLoginResult, LoginFailure> establish_login(const SteamSession& account, const Proxy& proxy) {
    if (account.login.empty() || account.password.empty()) {
        return std::unexpected(fail("данные аккаунта", "нужны логин и пароль"));
    }
    if (account.shared_secret.empty()) {
        return std::unexpected(fail("данные аккаунта", "нужен shared_secret мобильного Guard"));
    }
    // Пустой host/port = direct (без прокси). Нужно для массового фарма без пула прокси.
    auto offset = query_time_offset(proxy);
    if (!offset) return std::unexpected(offset.error());
    auto key = fetch_rsa_key(proxy, account.login);
    if (!key) return std::unexpected(key.error());
    auto attempt = begin_auth(proxy, account.login, account.password, *key);
    if (!attempt) return std::unexpected(attempt.error());
    if (attempt->wants_email_code && !attempt->wants_device_code) {
        return std::unexpected(fail("код Guard", "Steam просит код с почты, а не мобильный Guard"));
    }
    if (attempt->wants_device_code) {
        const auto code = steam_guard_code(account.shared_secret, unix_seconds() + *offset);
        if (code.empty()) return std::unexpected(fail("код Guard", "shared_secret не дал код"));
        if (auto guard = submit_guard(proxy, *attempt, code); !guard) return std::unexpected(guard.error());
    }
    auto tokens = poll_tokens(proxy, *attempt);
    if (!tokens) return std::unexpected(tokens.error());
    auto finalized = finalize_session(proxy, *tokens, attempt->steam_id);
    if (!finalized) return std::unexpected(finalized.error());

    SteamLoginResult result;
    result.steam_id = attempt->steam_id;
    result.access_token = std::move(tokens->access_token);
    result.refresh_token = std::move(tokens->refresh_token);
    result.session_id = std::move(finalized->session_id);
    result.cookies = std::move(finalized->cookies);
    if (!result.access_token.empty()) result.access_token_expires_at = expiry_from_access_token(result.access_token);
    if (result.access_token.empty() && result.refresh_token.empty()) {
        return std::unexpected(fail("токены", "Steam не выдал токен входа"));
    }
    return result;
}

std::string trim_copy(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    return std::string(value.substr(begin, end - begin));
}

std::vector<std::string> split_csv(std::string_view text, std::size_t limit) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (parts.size() + 1 < limit) {
        const auto found = text.find(',', start);
        if (found == std::string_view::npos) break;
        parts.emplace_back(trim_copy(text.substr(start, found - start)));
        start = found + 1;
    }
    parts.emplace_back(trim_copy(text.substr(start)));
    return parts;
}

}  // namespace

std::expected<SteamSession, std::string> SteamSession::from_fields(std::string_view login, std::string_view password,
                                                                   std::string_view shared_secret,
                                                                   std::string_view identity_secret,
                                                                   std::string_view steam_id) {
    SteamSession account;
    account.login = trim_copy(login);
    account.password = std::string(password);
    account.shared_secret = trim_copy(shared_secret);
    account.identity_secret = trim_copy(identity_secret);
    account.steam_id = trim_copy(steam_id);
    if (account.login.empty()) return std::unexpected(std::string("логин пустой"));
    if (account.password.empty()) return std::unexpected(std::string("пароль пустой"));
    if (account.shared_secret.empty()) return std::unexpected(std::string("shared_secret пустой"));
    if (account.identity_secret.empty()) return std::unexpected(std::string("identity_secret пустой"));
    return account;
}

std::expected<SteamSession, std::string> SteamSession::from_csv_line(std::string_view line) {
    const auto text = trim_copy(line);
    if (text.empty()) return std::unexpected(std::string("строка аккаунта пустая"));
    if (text.starts_with("login,")) return std::unexpected(std::string("заголовок CSV"));
    const auto parts = split_csv(text, 8);
    if (parts.size() < 4) return std::unexpected(std::string("в CSV аккаунта нужно минимум 4 поля"));
    const std::string steam_id = parts.size() >= 8 ? parts[7] : std::string{};
    return from_fields(parts[0], parts[1], parts[2], parts[3], steam_id);
}

bool SteamSession::signed_in() const noexcept {
    return login_result.has_value() && !login_result->access_token.empty();
}

bool SteamSession::session_usable(std::chrono::seconds skew) const noexcept {
    if (!signed_in() || !login_result) return false;
    const auto exp = login_result->access_token_expires_at;
    if (exp.time_since_epoch().count() == 0) return true;  // exp неизвестен — не форсим релогин
    return std::chrono::system_clock::now() + skew < exp;
}

std::expected<void, LoginFailure> SteamSession::sign_in(const Proxy& proxy) {
    auto established = establish_login(*this, proxy);
    if (!established) return std::unexpected(established.error());
    if (!established->steam_id.empty()) steam_id = established->steam_id;
    login_result = std::move(*established);
    return {};
}

std::expected<void, LoginFailure> SteamSession::ensure_signed_in(const Proxy& proxy) {
    if (session_usable()) return {};
    return sign_in(proxy);
}

std::expected<LicenseSnapshot, LoginFailure> SteamSession::fetch_licenses(const Proxy& proxy) {
    if (!signed_in() || !login_result) {
        return std::unexpected(fail("лицензии", "нужна активная сессия (сначала sign_in)"));
    }
    // direct OK

    const std::string sid = !login_result->steam_id.empty() ? login_result->steam_id : steam_id;
    if (sid.empty() || login_result->access_token.empty()) {
        return std::unexpected(fail("лицензии", "в сессии нет steam_id или access_token"));
    }

    if (!login_result->session_id.empty()) login_result->cookies["sessionid"] = login_result->session_id;
    // Store ownership читает steamLoginSecure = steamid||access_token (JWT сессии).
    login_result->cookies["steamLoginSecure"] = sid + "%7C%7C" + login_result->access_token;

    auto headers = std::vector<std::pair<std::string, std::string>>{
        {"Referer", "https://store.steampowered.com/"},
        {"Origin", "https://store.steampowered.com"},
        {"Cookie", cookie_header(login_result->cookies)},
        {"Accept", "application/json, text/plain, */*"},
    };

    auto response = send_step("лицензии", proxy, "GET", "https://store.steampowered.com/dynamicstore/userdata/", {},
                              headers, true);
    if (!response) return std::unexpected(response.error());
    absorb_cookies(login_result->cookies, response->set_cookie);
    apply_region_from_cookies(*this);
    if (response->status == 401 || response->status == 403) {
        return std::unexpected(fail("лицензии", "store отклонил сессию"));
    }
    if (response->status < 200 || response->status >= 300) {
        return std::unexpected(fail("лицензии", "store userdata HTTP " + std::to_string(response->status)));
    }
    if (!response->location.empty() && response->location.find("login") != std::string::npos) {
        return std::unexpected(fail("лицензии", "store отправил на логин"));
    }
    return parse_store_userdata(response->body);
}

std::expected<bool, LoginFailure> SteamSession::has_prime(const Proxy& proxy) {
    auto licenses = fetch_licenses(proxy);
    if (!licenses) return std::unexpected(licenses.error());
    return licenses->has_cs2_prime();
}

std::expected<std::string, LoginFailure> SteamSession::fetch_region(const Proxy& proxy) {
    if (!signed_in() || !login_result) {
        return std::unexpected(fail("регион", "нужна активная сессия (сначала sign_in)"));
    }
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(fail("прокси", "для региона нужен прокси"));
    }
    const std::string sid = !login_result->steam_id.empty() ? login_result->steam_id : steam_id;
    if (sid.empty() || login_result->access_token.empty()) {
        return std::unexpected(fail("регион", "в сессии нет steam_id или access_token"));
    }
    if (!login_result->session_id.empty()) login_result->cookies["sessionid"] = login_result->session_id;
    login_result->cookies["steamLoginSecure"] = sid + "%7C%7C" + login_result->access_token;

    apply_region_from_cookies(*this);
    if (!region.empty()) return region;

    auto headers = std::vector<std::pair<std::string, std::string>>{
        {"Referer", "https://store.steampowered.com/"},
        {"Cookie", cookie_header(login_result->cookies)},
        {"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
    };
    auto response = send_step("регион", proxy, "GET", "https://store.steampowered.com/", {}, headers, true);
    if (!response) return std::unexpected(response.error());
    absorb_cookies(login_result->cookies, response->set_cookie);
    apply_region_from_cookies(*this);
    if (region.empty()) return std::unexpected(fail("регион", "Steam не отдал steamCountry"));
    return region;
}

std::expected<std::string, LoginFailure> SteamSession::change_wallet_region(const Proxy& proxy,
                                                                            std::string_view country_code) {
    // UI addfunds: CrossDomainPost store+checkout /country/setcountry.
    // Дополнительно: /account/setcountry (часто используют скрипты смены региона).
    // Критерий успеха — не только cookie steamCountry, но и валюта кошелька (если маппинг известен).
    if (!signed_in() || !login_result) {
        return std::unexpected(fail("регион", "нужна активная сессия (сначала sign_in)"));
    }
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(fail("прокси", "для смены региона нужен прокси"));
    }

    std::string cc;
    cc.reserve(country_code.size());
    for (const unsigned char ch : country_code) {
        if (std::isspace(ch)) continue;
        if (!std::isalpha(ch)) {
            return std::unexpected(fail("регион", "country_code должен быть ISO2, например UA"));
        }
        cc.push_back(static_cast<char>(std::toupper(ch)));
    }
    if (cc.size() != 2) {
        return std::unexpected(fail("регион", "country_code должен быть ISO2, например UA"));
    }

    // Ожидаемая валюта кошелька для частых стран. Пусто = не проверяем валюту жёстко.
    auto expected_currency = [](std::string_view country) -> std::string {
        if (country == "RU") return "RUB";
        if (country == "UA") return "UAH";
        if (country == "KZ") return "KZT";
        if (country == "BY") return "USD";  // BY часто USD на store
        if (country == "US") return "USD";
        if (country == "IN") return "INR";
        if (country == "TR") return "TRY";
        if (country == "AR") return "USD";
        if (country == "BR") return "BRL";
        if (country == "CN") return "CNY";
        if (country == "PL") return "PLN";
        if (country == "EU" || country == "DE" || country == "FR") return "EUR";
        if (country == "GB") return "GBP";
        return {};
    };
    const std::string want_currency = expected_currency(cc);

    const std::string sid = !login_result->steam_id.empty() ? login_result->steam_id : steam_id;
    if (sid.empty() || login_result->access_token.empty()) {
        return std::unexpected(fail("регион", "в сессии нет steam_id или access_token"));
    }
    if (!login_result->session_id.empty()) login_result->cookies["sessionid"] = login_result->session_id;
    login_result->cookies["steamLoginSecure"] = sid + "%7C%7C" + login_result->access_token;

    auto warm = [&](std::string_view url, std::string_view step) -> std::expected<void, LoginFailure> {
        auto headers = std::vector<std::pair<std::string, std::string>>{
            {"Referer", "https://store.steampowered.com/account/"},
            {"Cookie", cookie_header(login_result->cookies)},
            {"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
        };
        auto page = send_step(step, proxy, "GET", std::string(url), {}, headers, true);
        if (!page) return std::unexpected(page.error());
        absorb_cookies(login_result->cookies, page->set_cookie);
        if (!login_result->session_id.empty()) login_result->cookies["sessionid"] = login_result->session_id;
        if (page->status == 401 || page->status == 403) {
            return std::unexpected(fail("регион", "store отклонил сессию на warm"));
        }
        if (!page->location.empty() && page->location.find("login") != std::string::npos) {
            return std::unexpected(fail("регион", "store отправил на логин"));
        }
        return {};
    };

    if (auto w = warm("https://store.steampowered.com/steamaccount/addfunds", "регион/warm"); !w) {
        return std::unexpected(w.error());
    }
    // Страница официальной смены страны (не всегда даёт POST, но прогревает session/cookies).
    (void)warm("https://store.steampowered.com/account/change_country/", "регион/warm_change_country");

    const auto session_it = login_result->cookies.find("sessionid");
    if (session_it == login_result->cookies.end() || session_it->second.empty()) {
        return std::unexpected(fail("регион", "нет store sessionid"));
    }
    const std::string body = form_field("sessionid", session_it->second) + "&" + form_field("cc", cc);

    auto post_setcountry = [&](std::string_view host_url, std::string_view origin,
                               std::string_view step) -> std::expected<std::string, LoginFailure> {
        auto headers = std::vector<std::pair<std::string, std::string>>{
            {"Referer", "https://store.steampowered.com/steamaccount/addfunds"},
            {"Origin", std::string(origin)},
            {"Cookie", cookie_header(login_result->cookies)},
            {"Accept", "*/*"},
            {"X-Requested-With", "XMLHttpRequest"},
        };
        auto response = send_step(step, proxy, "POST", std::string(host_url), body, headers, true);
        if (!response) return std::unexpected(response.error());
        absorb_cookies(login_result->cookies, response->set_cookie);
        apply_region_from_cookies(*this);
        // 302 на account/setcountry — норма.
        if (response->status == 401 || response->status == 403) {
            return std::unexpected(fail("регион", std::string(step) + " отклонил сессию"));
        }
        if (!(response->status == 302 || response->status == 303 || response->status == 307 ||
              response->status == 308 || (response->status >= 200 && response->status < 300))) {
            return std::unexpected(fail(
                "регион", std::string(step) + " HTTP " + std::to_string(response->status) + " @ " +
                              std::string(host_url) + " " + response->body.substr(0, 120)));
        }
        std::string trimmed = response->body;
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front())))
            trimmed.erase(trimmed.begin());
        while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) trimmed.pop_back();
        if (trimmed == "false" || trimmed == "0") {
            return std::unexpected(fail("регион", std::string(step) + " отказал: " + trimmed));
        }
        return trimmed;
    };

    auto apply_all = [&]() -> std::expected<void, LoginFailure> {
        auto store_body = post_setcountry("https://store.steampowered.com/country/setcountry",
                                          "https://store.steampowered.com", "регион/setcountry_store");
        if (!store_body) return std::unexpected(store_body.error());

        auto checkout_body = post_setcountry("https://checkout.steampowered.com/country/setcountry",
                                             "https://checkout.steampowered.com", "регион/setcountry_checkout");
        if (!checkout_body) return std::unexpected(checkout_body.error());

        // Legacy/account endpoint (скрипты смены региона).
        auto account_body = post_setcountry("https://store.steampowered.com/account/setcountry",
                                            "https://store.steampowered.com", "регион/setcountry_account");
        if (!account_body) {
            // Не все аккаунты принимают этот URL — не валим весь процесс, если store+checkout уже ок.
            // Но если тело явно false — уже вернули ошибку выше; сюда HTTP/сеть.
        }

        // Повторный warm addfunds после смены — Steam пересобирает кошелёк/цены.
        if (auto w = warm("https://store.steampowered.com/steamaccount/addfunds", "регион/warm_after"); !w) {
            return std::unexpected(w.error());
        }
        return {};
    };

    if (auto applied = apply_all(); !applied) return std::unexpected(applied.error());

    auto verify_region_cookie = [&]() -> std::expected<void, LoginFailure> {
        region.clear();
        login_result->cookies.erase("steamCountry");
        auto headers = std::vector<std::pair<std::string, std::string>>{
            {"Referer", "https://store.steampowered.com/steamaccount/addfunds"},
            {"Cookie", cookie_header(login_result->cookies)},
            {"Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8"},
        };
        auto check =
            send_step("регион/verify", proxy, "GET", "https://store.steampowered.com/", {}, headers, true);
        if (!check) return std::unexpected(check.error());
        absorb_cookies(login_result->cookies, check->set_cookie);
        apply_region_from_cookies(*this);
        if (region != cc) {
            return std::unexpected(fail("регион", "после setcountry регион=" +
                                                      (region.empty() ? "?" : region) + ", ждали " + cc));
        }
        return {};
    };

    if (auto v = verify_region_cookie(); !v) {
        // один повтор полного цикла
        if (auto applied = apply_all(); !applied) return std::unexpected(applied.error());
        if (auto v2 = verify_region_cookie(); !v2) return std::unexpected(v2.error());
    }

    if (!want_currency.empty()) {
        auto wallet = fetch_wallet(proxy);
        if (!wallet) {
            return std::unexpected(fail("регион/валюта", "region=" + region + " но кошелёк: [" +
                                                            wallet.error().step + "] " + wallet.error().message));
        }
        if (wallet->currency_iso != want_currency) {
            // Повтор: иногда валюта догоняет после второго warm/setcountry.
            if (auto applied = apply_all(); !applied) return std::unexpected(applied.error());
            (void)verify_region_cookie();
            wallet = fetch_wallet(proxy);
            if (!wallet) {
                return std::unexpected(fail("регион/валюта", "повтор: кошелёк [" + wallet.error().step + "] " +
                                                                wallet.error().message));
            }
            if (wallet->currency_iso != want_currency) {
                return std::unexpected(fail(
                    "регион/валюта",
                    "region=" + region + " currency=" + wallet->currency_iso + " ждали " + want_currency +
                        " (прокси должен быть из " + cc + "; иначе Steam оставляет валюту по IP)"));
            }
        }
    }
    return region;
}


std::expected<std::string, CmError> fetch_steam_client_refresh_token(const SteamSession& account, const Proxy& proxy) {
    // Web refresh_token (aud=web) → CM ClientLogon eresult=5. Нужен токен platform=SteamClient.
    if (account.login.empty() || account.password.empty() || account.shared_secret.empty()) {
        return std::unexpected(CmError{"tf2-auth", "нужны login/password/shared_secret для SteamClient token"});
    }
    auto offset = query_time_offset(proxy);
    if (!offset) return std::unexpected(CmError{offset.error().step, offset.error().message});
    auto key = fetch_rsa_key(proxy, account.login);
    if (!key) return std::unexpected(CmError{key.error().step, key.error().message});
    auto attempt = begin_auth(proxy, account.login, account.password, *key, /*SteamClient*/ 1);
    if (!attempt) return std::unexpected(CmError{attempt.error().step, attempt.error().message});
    if (attempt->wants_email_code && !attempt->wants_device_code) {
        return std::unexpected(CmError{"tf2-auth", "нужен email Guard, а не mobile"});
    }
    if (attempt->wants_device_code) {
        // После web sign_in тот же 30s-код часто даёт EResult 88 — ждём следующее окно.
        const auto now = unix_seconds() + *offset;
        const auto wait = static_cast<int>(30 - (now % 30));
        if (wait > 0 && wait < 30) std::this_thread::sleep_for(std::chrono::seconds(wait + 1));
        const auto code = steam_guard_code(account.shared_secret, unix_seconds() + *offset);
        if (code.empty()) return std::unexpected(CmError{"tf2-auth", "shared_secret не дал код"});
        if (auto guard = submit_guard(proxy, *attempt, code); !guard) {
            return std::unexpected(CmError{guard.error().step, guard.error().message});
        }
    }
    auto tokens = poll_tokens(proxy, *attempt);
    if (!tokens) return std::unexpected(CmError{tokens.error().step, tokens.error().message});
    if (tokens->refresh_token.empty()) return std::unexpected(CmError{"tf2-auth", "нет client refresh_token"});

    // Проверка aud: CM принимает только refresh с aud∋client (iss=steam).
    auto b64url_pad = [](std::string s) {
        while (s.size() % 4) s.push_back('=');
        for (char& c : s) {
            if (c == '-') c = '+';
            else if (c == '_') c = '/';
        }
        return s;
    };
    const auto& tok = tokens->refresh_token;
    const auto d1 = tok.find('.');
    const auto d2 = d1 == std::string::npos ? std::string::npos : tok.find('.', d1 + 1);
    if (d1 != std::string::npos && d2 != std::string::npos) {
        const auto payload_b64 = b64url_pad(tok.substr(d1 + 1, d2 - d1 - 1));
        std::string decoded;
        // минимальный base64 decode
        static const std::string chars =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::vector<int> T(256, -1);
        for (int i = 0; i < 64; ++i) T[static_cast<unsigned char>(chars[i])] = i;
        int val = 0, valb = -8;
        for (unsigned char c : payload_b64) {
            if (T[c] == -1) break;
            val = (val << 6) + T[c];
            valb += 6;
            if (valb >= 0) {
                decoded.push_back(static_cast<char>((val >> valb) & 0xFF));
                valb -= 8;
            }
        }
        if (decoded.find("\"client\"") == std::string::npos) {
            return std::unexpected(CmError{"tf2-auth", "refresh без aud=client: " + decoded.substr(0, 200)});
        }
        if (decoded.find("\"iss\":\"steam\"") == std::string::npos &&
            decoded.find("\"iss\": \"steam\"") == std::string::npos) {
            return std::unexpected(CmError{"tf2-auth", "refresh iss!=steam: " + decoded.substr(0, 200)});
        }
    }
    return tokens->refresh_token;
}

std::expected<Tf2Session, CmError> SteamSession::connect_tf2(const Proxy* proxy) const {
    const std::string& sid = login_result && !login_result->steam_id.empty() ? login_result->steam_id : steam_id;
    const auto steam_id64 = parse_u64(sid);
    if (!steam_id64 || *steam_id64 == 0) return std::unexpected(CmError{"tf2", "нет/битый steam_id"});

    Proxy direct;
    const Proxy& auth_proxy = proxy ? *proxy : direct;
    auto client_refresh = fetch_steam_client_refresh_token(*this, auth_proxy);
    if (!client_refresh) {
        // fallback: старый web refresh (часто eresult=5)
        if (login_result && !login_result->refresh_token.empty()) {
            auto session = Tf2Session::connect(login_result->refresh_token, *steam_id64, proxy);
            if (session) return session;
            return std::unexpected(CmError{
                "tf2", client_refresh.error().step + ": " + client_refresh.error().message +
                           " | web-logon: " + session.error().step + ": " + session.error().message});
        }
        return std::unexpected(client_refresh.error());
    }
    return Tf2Session::connect(*client_refresh, *steam_id64, proxy);
}

std::expected<std::string, CmError> SteamSession::fetch_client_refresh_token(const Proxy& proxy) const {
    return fetch_steam_client_refresh_token(*this, proxy);
}

std::expected<std::unique_ptr<SteamCmClient>, CmError> SteamSession::connect_cm(const Proxy* proxy) const {
    const std::string& sid = login_result && !login_result->steam_id.empty() ? login_result->steam_id : steam_id;
    const auto steam_id64 = parse_u64(sid);
    if (!steam_id64 || *steam_id64 == 0) return std::unexpected(CmError{"cm", "нет/битый steam_id"});

    Proxy direct;
    const Proxy& auth_proxy = proxy ? *proxy : direct;
    auto client_refresh = fetch_steam_client_refresh_token(*this, auth_proxy);
    if (!client_refresh) return std::unexpected(client_refresh.error());

    auto cm = std::make_unique<SteamCmClient>();
    if (auto ok = cm->connect_and_logon(*client_refresh, *steam_id64, proxy); !ok) {
        return std::unexpected(ok.error());
    }
    return cm;
}
