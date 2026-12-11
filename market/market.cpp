#include "market/market.h"

#include "crypto/steam_crypto.h"
#include "http/http_client.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using SteadyClock = std::chrono::steady_clock;

namespace {

std::mutex g_nameid_mu;
std::unordered_map<std::string, std::string> g_item_nameids;
bool g_nameid_defaults_tried = false;

std::mutex g_book_cache_mu;
struct CachedOrderBook {
    MarketOrderBook book;
    SteadyClock::time_point expires_at{};
};
std::unordered_map<std::string, CachedOrderBook> g_book_cache;
constexpr auto k_book_cache_ttl = std::chrono::seconds(45);

std::string order_book_cache_key(std::uint32_t app_id, int currency, std::string_view country,
                                 std::string_view market_hash_name) {
    return std::to_string(app_id) + '|' + std::to_string(currency) + '|' + std::string(country) + '|' +
           std::string(market_hash_name);
}

std::optional<MarketOrderBook> book_cache_get(const std::string& key) {
    std::lock_guard lock(g_book_cache_mu);
    const auto it = g_book_cache.find(key);
    if (it == g_book_cache.end()) return std::nullopt;
    if (SteadyClock::now() >= it->second.expires_at) {
        g_book_cache.erase(it);
        return std::nullopt;
    }
    return it->second.book;
}

void book_cache_put(const std::string& key, MarketOrderBook book) {
    std::lock_guard lock(g_book_cache_mu);
    if (g_book_cache.size() > 4096) g_book_cache.clear();
    g_book_cache.insert_or_assign(key, CachedOrderBook{std::move(book), SteadyClock::now() + k_book_cache_ttl});
}

void ensure_default_nameid_maps_locked() {
    if (g_nameid_defaults_tried) return;
    g_nameid_defaults_tried = true;
    const char* env = std::getenv("STEAM_ITEM_NAMEIDS");
    const char* paths[] = {
        env,
        "testdata/cs2_item_names.json",
        "bin/testdata/cs2_item_names.json",
        "../testdata/cs2_item_names.json",
    };
    for (const char* path : paths) {
        if (path == nullptr || path[0] == '\0') continue;
        std::ifstream in(path, std::ios::binary);
        if (!in) continue;
        std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        // {"Name": 12345, ...} — ключ в кавычках, значение целое.
        std::size_t i = 0;
        while (i < body.size()) {
            while (i < body.size() && body[i] != '"') ++i;
            if (i >= body.size()) break;
            ++i;
            std::string key;
            while (i < body.size() && body[i] != '"') {
                if (body[i] == '\\' && i + 1 < body.size()) {
                    key.push_back(body[i + 1]);
                    i += 2;
                    continue;
                }
                key.push_back(body[i++]);
            }
            if (i >= body.size()) break;
            ++i;  // closing "
            while (i < body.size() && (std::isspace(static_cast<unsigned char>(body[i])) || body[i] == ':')) ++i;
            if (i >= body.size() || std::isdigit(static_cast<unsigned char>(body[i])) == 0) continue;
            const auto num_start = i;
            while (i < body.size() && std::isdigit(static_cast<unsigned char>(body[i])) != 0) ++i;
            if (!key.empty() && i > num_start) {
                g_item_nameids.emplace(std::move(key), body.substr(num_start, i - num_start));
            }
        }
        if (!g_item_nameids.empty()) return;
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

std::optional<bool> json_bool_field(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    std::size_t i = colon + 1;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    if (body.substr(i).starts_with("true")) return true;
    if (body.substr(i).starts_with("false")) return false;
    return std::nullopt;
}

}  // namespace

std::expected<std::int64_t, std::string> market_price_text_to_minor(std::string_view text, int currency) {
    // Цифры и . , ; пробелы/'/NBSP как тысячи просто выкидываем.
    std::string filtered;
    filtered.reserve(text.size());
    for (const unsigned char ch : text) {
        if (std::isdigit(ch) || ch == '.' || ch == ',') filtered.push_back(static_cast<char>(ch));
    }
    // «руб.» / «pуб.» оставляют хвостовую точку без цифр — это не десятичный разделитель.
    while (!filtered.empty() && (filtered.back() == '.' || filtered.back() == ',')) filtered.pop_back();
    if (filtered.empty()) return std::unexpected(std::string("в цене нет цифр"));

    const auto last_dot = filtered.rfind('.');
    const auto last_comma = filtered.rfind(',');
    char decimal_sep = 0;
    if (last_dot != std::string::npos && last_comma != std::string::npos) {
        // Оба есть: десятичный — тот, что правее ($1,234.56 или 1.234,56€).
        decimal_sep = last_dot > last_comma ? '.' : ',';
    } else if (last_dot != std::string::npos || last_comma != std::string::npos) {
        const char sep = last_dot != std::string::npos ? '.' : ',';
        const auto pos = last_dot != std::string::npos ? last_dot : last_comma;
        const auto frac_digits = filtered.size() - pos - 1;
        // 1–2 цифры после разделителя → дробная часть; 3+ → тысячи (1.234 / 1,234).
        if (frac_digits >= 1 && frac_digits <= 2) decimal_sep = sep;
        else decimal_sep = 0;
    }

    std::string int_digits;
    std::string frac_digits;
    bool in_frac = false;
    for (const char ch : filtered) {
        if (ch == '.' || ch == ',') {
            if (decimal_sep != 0 && ch == decimal_sep && !in_frac) {
                in_frac = true;
                continue;
            }
            // тысячный разделитель — пропускаем
            continue;
        }
        if (in_frac) frac_digits.push_back(ch);
        else int_digits.push_back(ch);
    }
    if (int_digits.empty()) int_digits = "0";

    std::int64_t whole = 0;
    {
        const auto [end, error] = std::from_chars(int_digits.data(), int_digits.data() + int_digits.size(), whole);
        if (error != std::errc{} || end != int_digits.data() + int_digits.size()) {
            return std::unexpected(std::string("не разобрать целую часть цены"));
        }
    }

    // JPY/KRW/VND/IDR/CLP на маркете — целые единицы без дробной части.
    if (!steam_currency_has_decimals(currency)) {
        if (whole <= 0) return std::unexpected(std::string("цена без положительной суммы"));
        return whole;
    }

    // Обычные валюты: минор = major * 100 + cents.
    while (frac_digits.size() < 2) frac_digits.push_back('0');
    if (frac_digits.size() > 2) frac_digits.resize(2);
    std::int64_t frac = 0;
    {
        const auto [end, error] = std::from_chars(frac_digits.data(), frac_digits.data() + frac_digits.size(), frac);
        if (error != std::errc{} || end != frac_digits.data() + frac_digits.size()) {
            return std::unexpected(std::string("не разобрать дробную часть цены"));
        }
    }
    if (whole < 0 || frac < 0) return std::unexpected(std::string("отрицательная цена"));
    const auto minor = whole * 100 + frac;
    if (minor <= 0) return std::unexpected(std::string("цена без положительной суммы"));
    return minor;
}

const char* steam_currency_iso(int currency_code) noexcept {
    switch (currency_code) {
        case 1: return "USD";
        case 2: return "GBP";
        case 3: return "EUR";
        case 4: return "CHF";
        case 5: return "RUB";
        case 6: return "PLN";
        case 7: return "BRL";
        case 8: return "JPY";
        case 9: return "NOK";
        case 10: return "IDR";
        case 11: return "MYR";
        case 12: return "PHP";
        case 13: return "SGD";
        case 14: return "THB";
        case 15: return "VND";
        case 16: return "KRW";
        case 17: return "TRY";
        case 18: return "UAH";
        case 19: return "MXN";
        case 20: return "CAD";
        case 21: return "AUD";
        case 22: return "NZD";
        case 23: return "CNY";
        case 24: return "INR";
        case 25: return "CLP";
        case 26: return "PEN";
        case 27: return "COP";
        case 28: return "ZAR";
        case 29: return "HKD";
        case 30: return "TWD";
        case 31: return "SAR";
        case 32: return "AED";
        case 34: return "ARS";
        case 35: return "ILS";
        case 36: return "BYN";
        case 37: return "KZT";
        case 38: return "KWD";
        case 39: return "QAR";
        case 40: return "CRC";
        case 41: return "UYU";
        default: return "XXX";
    }
}

int steam_currency_code(std::string_view currency_iso) noexcept {
    std::string iso(currency_iso);
    for (char& ch : iso) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    for (int code = 1; code <= 41; ++code) {
        if (iso == steam_currency_iso(code)) return code;
    }
    return 0;
}

bool steam_currency_has_decimals(int currency_code) noexcept {
    // Как Steam рисует priceoverview (bWholeUnitsOnly): без «центов» в строке.
    switch (currency_code) {
        case 8:   // JPY
        case 10:  // IDR
        case 15:  // VND
        case 16:  // KRW
        case 25:  // CLP
            return false;
        default:
            return true;
    }
}

std::expected<MarketSellPrice, std::string> Market::sell_price(const Proxy& proxy, std::string_view market_hash_name,
                                                              std::uint32_t app_id, int currency) const {
    if (proxy.host.empty() || proxy.port == 0) {
        return std::unexpected(std::string("для цены нужен прокси"));
    }
    if (market_hash_name.empty()) return std::unexpected(std::string("пустой market_hash_name"));
    if (app_id == 0) return std::unexpected(std::string("нужен app_id"));
    if (currency <= 0) currency = 1;
    if (std::string_view(steam_currency_iso(currency)) == "XXX") {
        return std::unexpected("неизвестный код валюты Steam: " + std::to_string(currency));
    }

    const std::string url =
        "https://steamcommunity.com/market/priceoverview/?appid=" + std::to_string(app_id) +
        "&currency=" + std::to_string(currency) + "&market_hash_name=" + url_encode(market_hash_name);

    HttpRequest request;
    request.method = "GET";
    request.url = url;
    request.proxy = proxy;
    request.connect_timeout_seconds = 6;
    request.timeout_seconds = 12;
    request.headers = {
        {"Referer", "https://steamcommunity.com/market/"},
        {"Accept", "application/json, text/javascript, */*; q=0.01"},
        {"X-Requested-With", "XMLHttpRequest"},
    };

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
        return std::unexpected("сеть: " + response.transport_error);
    }
    if (response.status < 200 || response.status >= 300) {
        return std::unexpected("priceoverview HTTP " + std::to_string(response.status));
    }

    if (const auto success = json_bool_field(response.body, "success"); success && !*success) {
        return std::unexpected(std::string("priceoverview success=false (нет листингов или имя неверно)"));
    }

    MarketSellPrice price;
    price.app_id = app_id;
    price.currency = currency;
    price.currency_iso = steam_currency_iso(currency);
    price.market_hash_name = std::string(market_hash_name);

    const auto to_major = [currency](std::int64_t minor) {
        return steam_currency_has_decimals(currency) ? static_cast<double>(minor) / 100.0
                                                     : static_cast<double>(minor);
    };

    if (const auto lowest = json_string_field(response.body, "lowest_price")) {
        auto minor = market_price_text_to_minor(*lowest, currency);
        if (!minor) return std::unexpected(minor.error());
        price.lowest_minor = *minor;
        price.lowest = to_major(*minor);
    }
    if (const auto median = json_string_field(response.body, "median_price")) {
        auto minor = market_price_text_to_minor(*median, currency);
        if (!minor) return std::unexpected(minor.error());
        price.median_minor = *minor;
        price.median = to_major(*minor);
    }
    if (price.lowest_minor <= 0 && price.median_minor <= 0) {
        return std::unexpected(std::string("priceoverview без lowest/median"));
    }
    if (price.lowest_minor <= 0) {
        price.lowest_minor = price.median_minor;
        price.lowest = price.median;
    }
    return price;
}

std::expected<MarketSellPrice, std::string> Market::sell_price_iso(const Proxy& proxy,
                                                                  std::string_view market_hash_name,
                                                                  std::string_view currency_iso,
                                                                  std::uint32_t app_id) const {
    const int code = steam_currency_code(currency_iso);
    if (code == 0) {
        return std::unexpected("неизвестная валюта ISO: " + std::string(currency_iso));
    }
    return sell_price(proxy, market_hash_name, app_id, code);
}

namespace {

std::optional<double> json_real_field(std::string_view body, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto key_at = body.find(pattern);
    if (key_at == std::string_view::npos) return std::nullopt;
    const auto colon = body.find(':', key_at + pattern.size());
    if (colon == std::string_view::npos) return std::nullopt;
    std::size_t i = colon + 1;
    while (i < body.size() && std::isspace(static_cast<unsigned char>(body[i]))) ++i;
    if (i < body.size() && body[i] == '"') ++i;
    if (i >= body.size()) return std::nullopt;
    const auto start = i;
    if (body[i] == '-' || body[i] == '+') ++i;
    bool seen_digit = false;
    while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
        seen_digit = true;
        ++i;
    }
    if (i < body.size() && body[i] == '.') {
        ++i;
        while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
            seen_digit = true;
            ++i;
        }
    }
    if (!seen_digit) return std::nullopt;
    try {
        return std::stod(std::string(body.substr(start, i - start)));
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::int64_t> json_int_field(std::string_view body, std::string_view key) {
    if (const auto real = json_real_field(body, key)) return static_cast<std::int64_t>(*real);
    return std::nullopt;
}

/// Как Steam ToValidMarketPrice / CalculateFeeAmount: floor(max(raw, fee_minimum)), с шагом валюты.
std::int64_t to_valid_market_price(std::int64_t price, const MarketFeeRules& rules) {
    const auto floor_min = std::max<std::int64_t>(rules.fee_minimum, 1);
    const auto increment = std::max<std::int64_t>(rules.currency_increment, 1);
    if (price <= floor_min) return floor_min;
    if (price <= increment) return increment;
    if (increment > 1) return ((price * 2 + increment) / (increment * 2)) * increment;
    return price;
}

std::int64_t fee_component(std::int64_t receive_minor, double percent, const MarketFeeRules& rules) {
    if (percent <= 0.0 || receive_minor <= 0) return 0;
    const auto raw = static_cast<std::int64_t>(std::floor(static_cast<long double>(receive_minor) * percent));
    return to_valid_market_price(raw, rules);
}

std::expected<MarketFeeBreakdown, std::string> fees_for_receive(std::int64_t receive_minor,
                                                               const MarketFeeRules& rules) {
    if (receive_minor <= 0) return std::unexpected(std::string("сумма на баланс должна быть > 0"));
    if (rules.currency <= 0 || std::string_view(steam_currency_iso(rules.currency)) == "XXX") {
        return std::unexpected("неизвестный код валюты Steam: " + std::to_string(rules.currency));
    }
    if (rules.publisher_percent < 0.0 || rules.publisher_percent > 1.0 || rules.steam_percent < 0.0 ||
        rules.steam_percent > 1.0) {
        return std::unexpected(std::string("проценты комиссии вне [0, 1]"));
    }
    if (rules.fee_minimum < 1) return std::unexpected(std::string("fee_minimum < 1"));

    MarketFeeBreakdown fees;
    fees.receive_minor = to_valid_market_price(receive_minor, rules);
    // Компоненты считаются от исходной суммы продавца (как в Steam JS), не от округлённой.
    fees.steam_fee_minor = fee_component(receive_minor, rules.steam_percent, rules);
    fees.publisher_fee_minor = fee_component(receive_minor, rules.publisher_percent, rules);
    fees.buyer_pays_minor = fees.receive_minor + fees.steam_fee_minor + fees.publisher_fee_minor;
    fees.currency = rules.currency;
    fees.currency_iso = steam_currency_iso(rules.currency);
    return fees;
}

long double fee_denominator(const MarketFeeRules& rules) {
    return 1.0L + static_cast<long double>(rules.steam_percent) +
           static_cast<long double>(rules.publisher_percent);
}

}  // namespace

MarketFeeRules default_market_fee_rules(int currency, double publisher_fee) noexcept {
    MarketFeeRules rules;
    rules.currency = currency;
    rules.steam_percent = 0.05;
    rules.publisher_percent = publisher_fee;
    // Типичные wallet_fee_minimum / wallet_market_minimum Steam (минорные единицы).
    // Нужны для лёгкого wallet без тяжёлой HTML /market/.
    switch (currency) {
        case 5:  // RUB
            rules.fee_minimum = 81;
            break;
        case 10:  // IDR (целые единицы на маркете)
            rules.fee_minimum = 1500;
            break;
        case 15:  // VND
            rules.fee_minimum = 20000;
            break;
        case 16:  // KRW
            rules.fee_minimum = 100;
            break;
        case 25:  // CLP
            rules.fee_minimum = 70;
            break;
        default:
            rules.fee_minimum = 1;
            break;
    }
    return rules;
}

std::expected<MarketFeeRules, std::string> parse_market_fee_rules(std::string_view wallet_info_json) {
    MarketFeeRules rules;
    if (const auto steam = json_real_field(wallet_info_json, "wallet_fee_percent")) rules.steam_percent = *steam;
    if (const auto publisher = json_real_field(wallet_info_json, "wallet_publisher_fee_percent_default")) {
        rules.publisher_percent = *publisher;
    }
    const auto market_minimum = json_int_field(wallet_info_json, "wallet_market_minimum");
    const auto fee_minimum = json_int_field(wallet_info_json, "wallet_fee_minimum");
    rules.fee_minimum = market_minimum.value_or(fee_minimum.value_or(1));
    if (rules.fee_minimum < 1) rules.fee_minimum = 1;
    if (const auto increment = json_int_field(wallet_info_json, "wallet_currency_increment")) {
        rules.currency_increment = std::max<std::int64_t>(*increment, 1);
    }
    if (const auto currency = json_int_field(wallet_info_json, "wallet_currency")) {
        rules.currency = static_cast<int>(*currency);
    }
    if (rules.currency <= 0 || std::string_view(steam_currency_iso(rules.currency)) == "XXX") {
        return std::unexpected(std::string("wallet_currency отсутствует или неизвестен"));
    }
    if (rules.steam_percent < 0.0 || rules.publisher_percent < 0.0) {
        return std::unexpected(std::string("wallet fee rules некорректны"));
    }
    return rules;
}

std::expected<MarketFeeBreakdown, std::string> Market::buyer_price_from_proceeds(
    std::int64_t receive_minor, const MarketFeeRules& rules) const {
    return fees_for_receive(receive_minor, rules);
}

std::expected<MarketFeeBreakdown, std::string> Market::proceeds_from_buyer_price(
    std::int64_t buyer_pays_minor, const MarketFeeRules& rules) const {
    if (buyer_pays_minor <= 0) return std::unexpected(std::string("цена покупателя должна быть > 0"));
    const long double denom = fee_denominator(rules);
    std::int64_t estimate = static_cast<std::int64_t>(static_cast<long double>(buyer_pays_minor) / denom);
    if (estimate < 1) estimate = 1;
    if (estimate >= buyer_pays_minor) estimate = buyer_pays_minor - 1;

    std::int64_t matched = -1;
    bool undershot = false;
    // При высоком fee_minimum оценка buyer/1.15 сильно завышена — ходим шире.
    for (int step = 0; step < 200; ++step) {
        auto fees = fees_for_receive(estimate, rules);
        if (!fees) return std::unexpected(fees.error());
        if (fees->buyer_pays_minor == buyer_pays_minor) {
            matched = estimate;
            break;
        }
        if (fees->buyer_pays_minor > buyer_pays_minor) {
            if (undershot) break;
            if (estimate <= 1) break;
            --estimate;
        } else {
            undershot = true;
            matched = estimate;
            ++estimate;
            if (estimate >= buyer_pays_minor) break;
        }
    }
    if (matched < 0) {
        return std::unexpected(std::string("цена покупателя не является шагом комиссии Steam"));
    }
    return fees_for_receive(matched, rules);
}

std::expected<MarketFeeBreakdown, std::string> Market::proceeds_at_or_below(
    std::int64_t buyer_ceiling_minor, const MarketFeeRules& rules) const {
    if (buyer_ceiling_minor <= 0) return std::unexpected(std::string("потолок цены должен быть > 0"));
    auto exact = proceeds_from_buyer_price(buyer_ceiling_minor, rules);
    if (exact) return exact;

    const long double denom = fee_denominator(rules);
    std::int64_t estimate = static_cast<std::int64_t>(static_cast<long double>(buyer_ceiling_minor) / denom);
    if (estimate < 1) estimate = 1;
    if (estimate >= buyer_ceiling_minor) estimate = buyer_ceiling_minor - 1;

    std::optional<MarketFeeBreakdown> best;
    for (int step = 0; step < 400; ++step) {
        auto fees = fees_for_receive(estimate, rules);
        if (!fees) return std::unexpected(fees.error());
        if (fees->buyer_pays_minor <= buyer_ceiling_minor) {
            best = *fees;
            ++estimate;
            if (estimate >= buyer_ceiling_minor) break;
            continue;
        }
        if (estimate <= 1) break;
        --estimate;
        if (best) break;
    }
    if (!best) return std::unexpected(std::string("цена ниже минимума маркета"));
    return *best;
}

namespace {

std::string market_listing_path_name(std::string_view name) {
    auto encoded = url_encode(name);
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '+') {
            encoded.replace(i, 1, "%20");
            i += 2;
        }
    }
    return encoded;
}

/// SSR-группировка скинов: одна страница на все износы, в стакане по умолчанию часто Factory New.
std::optional<std::string> embedded_orderbook_item_name(std::string_view html) {
    const std::string_view markers[] = {
        "[\"market\",\"orderbook\",",
        "[\\\"market\\\",\\\"orderbook\\\",",
    };
    for (const auto marker : markers) {
        auto at = html.find(marker);
        if (at == std::string_view::npos) continue;
        at += marker.size();
        while (at < html.size() && (std::isdigit(static_cast<unsigned char>(html[at])) != 0 || html[at] == ',' ||
                                    html[at] == ' ' || html[at] == '\\')) {
            ++at;
        }
        if (at >= html.size() || (html[at] != '"' && html.substr(at, 2) != "\\\"")) continue;
        const bool escaped = html.substr(at, 2) == "\\\"";
        at += escaped ? 2 : 1;
        std::string name;
        while (at < html.size()) {
            if (escaped) {
                if (html.substr(at, 2) == "\\\"") break;
                if (html[at] == '\\' && at + 1 < html.size()) {
                    name.push_back(html[at + 1]);
                    at += 2;
                    continue;
                }
            } else if (html[at] == '"') {
                break;
            }
            name.push_back(html[at++]);
        }
        if (!name.empty()) return name;
    }
    return std::nullopt;
}

std::optional<int> embedded_listing_currency(std::string_view html) {
    const std::string_view keys[] = {"\"eCurrency\":", "\\\"eCurrency\\\":"};
    for (const auto key : keys) {
        auto at = html.find(key);
        if (at == std::string_view::npos) continue;
        at += key.size();
        while (at < html.size() && std::isspace(static_cast<unsigned char>(html[at]))) ++at;
        if (at >= html.size() || std::isdigit(static_cast<unsigned char>(html[at])) == 0) continue;
        int value = 0;
        while (at < html.size() && std::isdigit(static_cast<unsigned char>(html[at])) != 0) {
            value = value * 10 + (html[at] - '0');
            ++at;
        }
        if (value > 0) return value;
    }
    return std::nullopt;
}

std::optional<std::string> parse_item_nameid(std::string_view html) {
    const std::string_view needles[] = {
        "Market_LoadOrderSpread(", "ItemActivityTicker.Start(", "item_nameid\":\"", "item_nameid\":", "item_nameid=",
    };
    for (const auto needle : needles) {
        auto pos = html.find(needle);
        if (pos == std::string_view::npos) continue;
        pos += needle.size();
        while (pos < html.size() && (html[pos] == ' ' || html[pos] == '"' || html[pos] == '\'')) ++pos;
        if (pos >= html.size() || std::isdigit(static_cast<unsigned char>(html[pos])) == 0) continue;
        auto end = pos;
        while (end < html.size() && std::isdigit(static_cast<unsigned char>(html[end])) != 0) ++end;
        if (end - pos >= 3) return std::string(html.substr(pos, end - pos));
    }
    return std::nullopt;
}

std::optional<std::int64_t> histogram_minor_field(std::string_view body, std::string_view key) {
    if (const auto as_string = json_string_field(body, key)) {
        std::int64_t value = 0;
        const auto [end, error] = std::from_chars(as_string->data(), as_string->data() + as_string->size(), value);
        if (error == std::errc{} && end == as_string->data() + as_string->size() && value > 0) return value;
    }
    if (const auto as_int = json_int_field(body, key); as_int && *as_int > 0) return *as_int;
    return std::nullopt;
}

std::int64_t major_to_minor(double major, int currency) {
    if (!steam_currency_has_decimals(currency)) {
        return static_cast<std::int64_t>(std::llround(major));
    }
    return static_cast<std::int64_t>(std::llround(major * 100.0));
}

std::vector<MarketBuyLevel> parse_compact_buy_orders(std::string_view html) {
    std::vector<MarketBuyLevel> levels;
    const auto key_at = html.find("rgCompactBuyOrders");
    if (key_at == std::string_view::npos) return levels;
    const auto bracket = html.find('[', key_at);
    if (bracket == std::string_view::npos || bracket > key_at + 80) return levels;
    std::vector<std::int64_t> numbers;
    for (std::size_t i = bracket + 1; i < html.size() && html[i] != ']' && numbers.size() < 200; ++i) {
        if (std::isdigit(static_cast<unsigned char>(html[i])) == 0) continue;
        std::int64_t number = 0;
        while (i < html.size() && std::isdigit(static_cast<unsigned char>(html[i])) != 0) {
            number = number * 10 + (html[i] - '0');
            ++i;
        }
        numbers.push_back(number);
        if (i < html.size() && html[i] == ']') break;
    }
    for (std::size_t i = 0; i + 1 < numbers.size(); i += 2) {
        if (numbers[i] <= 0 || numbers[i + 1] <= 0) continue;
        levels.push_back(MarketBuyLevel{numbers[i], numbers[i + 1]});
    }
    return levels;
}

std::optional<std::int64_t> embedded_order_amount(std::string_view html, std::string_view key) {
    const auto plain = std::string(key) + "\":";
    const auto escaped = std::string(key) + "\\\":";
    auto at = html.find(plain);
    if (at == std::string_view::npos) at = html.find(escaped);
    if (at == std::string_view::npos) return std::nullopt;
    at = html.find(':', at);
    if (at == std::string_view::npos) return std::nullopt;
    ++at;
    while (at < html.size() &&
           (html[at] == ' ' || html[at] == '"' || html[at] == '\\' || html[at] == '\'')) {
        ++at;
    }
    if (at >= html.size() || std::isdigit(static_cast<unsigned char>(html[at])) == 0) return std::nullopt;
    std::int64_t value = 0;
    while (at < html.size() && std::isdigit(static_cast<unsigned char>(html[at])) != 0) {
        value = value * 10 + (html[at] - '0');
        ++at;
    }
    return value > 0 ? std::optional{value} : std::nullopt;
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

HttpResponse http_get_market(const Proxy& proxy, std::string url, std::string_view referer,
                             const std::map<std::string, std::string>& cookies) {
    HttpRequest request;
    request.method = "GET";
    request.url = std::move(url);
    request.proxy = proxy;
    request.connect_timeout_seconds = 8;
    request.timeout_seconds = 20;
    request.headers = {
        {"Referer", std::string(referer)},
        {"Accept", "text/html,application/xhtml+xml,application/json;q=0.9,*/*;q=0.8"},
        {"User-Agent",
         "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36"},
    };
    if (!cookies.empty()) request.headers.emplace_back("Cookie", cookie_header(cookies));
    return http_send(request);
}

std::expected<HttpResponse, std::string> http_get_market_follow(const Proxy& proxy, std::string url,
                                                                std::string_view referer,
                                                                const std::map<std::string, std::string>& cookies) {
    HttpResponse response;
    for (int hop = 0; hop < 5; ++hop) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            response = http_get_market(proxy, url, referer, cookies);
            if (response.status == 429) {
                std::this_thread::sleep_for(std::chrono::seconds(6));
                continue;
            }
            break;
        }
        if (!response.transport_error.empty()) {
            return std::unexpected("сеть: " + response.transport_error);
        }
        if (response.status == 301 || response.status == 302 || response.status == 303 || response.status == 307 ||
            response.status == 308) {
            if (response.location.empty()) return std::unexpected(std::string("redirect без Location"));
            if (response.location.find("login") != std::string::npos) {
                return std::unexpected(std::string("Steam отправил на логин"));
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
        return response;
    }
    return std::unexpected(std::string("слишком много redirect"));
}

}  // namespace

bool market_load_item_nameids(std::string_view json_path) {
    std::ifstream in(std::string(json_path), std::ios::binary);
    if (!in) return false;
    std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::size_t added = 0;
    std::size_t i = 0;
    while (i < body.size()) {
        while (i < body.size() && body[i] != '"') ++i;
        if (i >= body.size()) break;
        ++i;
        std::string key;
        while (i < body.size() && body[i] != '"') {
            if (body[i] == '\\' && i + 1 < body.size()) {
                key.push_back(body[i + 1]);
                i += 2;
                continue;
            }
            key.push_back(body[i++]);
        }
        if (i >= body.size()) break;
        ++i;
        while (i < body.size() && (std::isspace(static_cast<unsigned char>(body[i])) || body[i] == ':')) ++i;
        if (i >= body.size() || std::isdigit(static_cast<unsigned char>(body[i])) == 0) continue;
        const auto num_start = i;
        while (i < body.size() && std::isdigit(static_cast<unsigned char>(body[i])) != 0) ++i;
        if (key.empty() || i == num_start) continue;
        std::lock_guard lock(g_nameid_mu);
        g_nameid_defaults_tried = true;
        g_item_nameids.insert_or_assign(std::move(key), body.substr(num_start, i - num_start));
        ++added;
    }
    return added > 0;
}

void market_set_item_nameid(std::string_view market_hash_name, std::string_view item_nameid) {
    if (market_hash_name.empty() || item_nameid.empty()) return;
    std::lock_guard lock(g_nameid_mu);
    g_nameid_defaults_tried = true;
    g_item_nameids.insert_or_assign(std::string(market_hash_name), std::string(item_nameid));
}

std::optional<std::string> market_lookup_item_nameid(std::string_view market_hash_name) {
    std::lock_guard lock(g_nameid_mu);
    ensure_default_nameid_maps_locked();
    const auto it = g_item_nameids.find(std::string(market_hash_name));
    if (it == g_item_nameids.end()) return std::nullopt;
    return it->second;
}

std::expected<MarketOrderBook, std::string> Market::order_book(const Proxy& proxy, std::string_view market_hash_name,
                                                               std::uint32_t app_id, int currency,
                                                               std::string_view country,
                                                               const std::map<std::string, std::string>& cookies) const {
    if (proxy.host.empty() || proxy.port == 0) return std::unexpected(std::string("для стакана нужен прокси"));
    if (market_hash_name.empty()) return std::unexpected(std::string("пустой market_hash_name"));
    if (app_id == 0) return std::unexpected(std::string("нужен app_id"));
    if (currency <= 0 || std::string_view(steam_currency_iso(currency)) == "XXX") {
        return std::unexpected("неизвестный код валюты Steam: " + std::to_string(currency));
    }
    const std::string cc = country.empty() ? "US" : std::string(country);
    const std::string cache_key = order_book_cache_key(app_id, currency, cc, market_hash_name);
    if (auto hit = book_cache_get(cache_key)) return *hit;

    const std::string listing_url = "https://steamcommunity.com/market/listings/" + std::to_string(app_id) + "/" +
                                    market_listing_path_name(market_hash_name);
    const std::string market_referer = "https://steamcommunity.com/market/";

    MarketOrderBook book;
    book.app_id = app_id;
    book.currency = currency;
    book.currency_iso = steam_currency_iso(currency);
    book.market_hash_name = std::string(market_hash_name);

    // 1) item_nameid: карта (CS2 dump) → иначе HTML листинга (старый Market_LoadOrderSpread).
    if (const auto cached = market_lookup_item_nameid(market_hash_name)) {
        book.item_nameid = *cached;
    }

    bool histogram_ok = false;
    std::optional<HttpResponse> page;
    auto fetch_listing_page = [&]() -> bool {
        if (page) return page->status >= 200 && page->status < 300;
        auto fetched = http_get_market_follow(proxy, listing_url, market_referer, cookies);
        if (!fetched) return false;
        page = std::move(*fetched);
        return page->status >= 200 && page->status < 300;
    };

    // Тяжёлую SSR-страницу листинга качаем только если nameid неизвестен.
    if (book.item_nameid.empty() && fetch_listing_page()) {
        if (const auto nameid = parse_item_nameid(page->body)) {
            book.item_nameid = *nameid;
            market_set_item_nameid(market_hash_name, *nameid);
        }
    }

    // 2) Живой buy/sell стакан только из itemordershistogram (highest_buy_order / buy_order_graph).
    if (!book.item_nameid.empty()) {
        const std::string histogram_url =
            "https://steamcommunity.com/market/itemordershistogram?country=" + url_encode(cc) +
            "&currency=" + std::to_string(currency) + "&language=english&item_nameid=" + url_encode(book.item_nameid) +
            "&two_factor=0";
        auto histogram = http_get_market_follow(proxy, histogram_url, market_referer, cookies);
        if (histogram && histogram->status >= 200 && histogram->status < 300) {
            const auto success = json_bool_field(histogram->body, "success");
            if (!success || *success) {
                histogram_ok = true;
                if (const auto sell = histogram_minor_field(histogram->body, "lowest_sell_order")) {
                    book.lowest_sell_minor = *sell;
                }
                if (const auto buy = histogram_minor_field(histogram->body, "highest_buy_order")) {
                    book.highest_buy_minor = *buy;
                }
                book.buy_levels = parse_buy_order_graph(histogram->body, currency);
            }
        }
    }

    // 3) SSR-страница — только если histogram недоступен (нет nameid / сбой). Не дублируем при пустом buy.
    if (!histogram_ok && (book.buy_levels.empty() || book.highest_buy_minor <= 0) && fetch_listing_page()) {
        const auto page_order_name = embedded_orderbook_item_name(page->body);
        const auto page_currency = embedded_listing_currency(page->body);
        const bool page_orders_trusted =
            page_order_name && *page_order_name == market_hash_name && page_currency && *page_currency == currency;
        if (page_orders_trusted) {
            if (book.lowest_sell_minor <= 0) {
                if (const auto sell = embedded_order_amount(page->body, "amtMinSellOrder"))
                    book.lowest_sell_minor = *sell;
            }
            if (book.highest_buy_minor <= 0) {
                if (const auto buy = embedded_order_amount(page->body, "amtMaxBuyOrder"))
                    book.highest_buy_minor = *buy;
            }
            if (book.buy_levels.empty()) book.buy_levels = parse_compact_buy_orders(page->body);
        }
    }

    if (book.buy_levels.empty() && book.highest_buy_minor > 0) {
        book.buy_levels.push_back(MarketBuyLevel{book.highest_buy_minor, 1});
    }
    if (book.highest_buy_minor <= 0 && !book.buy_levels.empty()) {
        book.highest_buy_minor = book.buy_levels.front().buyer_pays_minor;
    }

    // 4) priceoverview = lowest ask. Только если ещё нет ни buy, ни sell (не для автобая).
    if (book.lowest_sell_minor <= 0 && book.highest_buy_minor <= 0) {
        auto overview = sell_price(proxy, market_hash_name, app_id, currency);
        if (!overview) return std::unexpected(overview.error());
        if (overview->lowest_minor > 0) book.lowest_sell_minor = overview->lowest_minor;
    }

    if (book.lowest_sell_minor <= 0 && book.highest_buy_minor <= 0) {
        return std::unexpected(std::string("стакан пуст: нет sell/buy ордеров"));
    }
    book_cache_put(cache_key, book);
    return book;
}

std::vector<MarketBuyLevel> parse_buy_order_graph(std::string_view histogram_json, int currency) {
    std::vector<MarketBuyLevel> levels;
    const auto key_at = histogram_json.find("\"buy_order_graph\"");
    if (key_at == std::string_view::npos) return levels;
    const auto array_at = histogram_json.find('[', key_at);
    if (array_at == std::string_view::npos) return levels;

    std::int64_t previous_cumulative = 0;
    std::size_t i = array_at + 1;
    while (i < histogram_json.size()) {
        while (i < histogram_json.size() &&
               (std::isspace(static_cast<unsigned char>(histogram_json[i])) || histogram_json[i] == ',')) {
            ++i;
        }
        if (i >= histogram_json.size() || histogram_json[i] == ']') break;
        if (histogram_json[i] != '[') break;
        ++i;
        while (i < histogram_json.size() && std::isspace(static_cast<unsigned char>(histogram_json[i]))) ++i;
        // price (major units, possibly float)
        const auto price_start = i;
        if (i < histogram_json.size() && (histogram_json[i] == '-' || histogram_json[i] == '+')) ++i;
        while (i < histogram_json.size() &&
               ((histogram_json[i] >= '0' && histogram_json[i] <= '9') || histogram_json[i] == '.')) {
            ++i;
        }
        double price_major = 0;
        try {
            price_major = std::stod(std::string(histogram_json.substr(price_start, i - price_start)));
        } catch (...) {
            break;
        }
        while (i < histogram_json.size() &&
               (std::isspace(static_cast<unsigned char>(histogram_json[i])) || histogram_json[i] == ',')) {
            ++i;
        }
        const auto qty_start = i;
        if (i < histogram_json.size() && (histogram_json[i] == '-' || histogram_json[i] == '+')) ++i;
        while (i < histogram_json.size() &&
               ((histogram_json[i] >= '0' && histogram_json[i] <= '9') || histogram_json[i] == '.')) {
            ++i;
        }
        double cumulative = 0;
        try {
            cumulative = std::stod(std::string(histogram_json.substr(qty_start, i - qty_start)));
        } catch (...) {
            break;
        }
        const auto total = static_cast<std::int64_t>(std::llround(cumulative));
        const auto qty = total - previous_cumulative;
        previous_cumulative = total;
        const auto minor = major_to_minor(price_major, currency);
        if (minor > 0 && qty > 0) levels.push_back(MarketBuyLevel{minor, qty});

        // skip rest of point array until ']'
        while (i < histogram_json.size() && histogram_json[i] != ']') ++i;
        if (i < histogram_json.size() && histogram_json[i] == ']') ++i;
    }
    return levels;
}

MarketBuyBookSlice trim_buy_levels_to_quantity(std::vector<MarketBuyLevel> levels, std::int64_t requested_quantity) {
    MarketBuyBookSlice slice;
    slice.requested_quantity = requested_quantity;
    if (requested_quantity <= 0) return slice;
    std::int64_t left = requested_quantity;
    for (const auto& level : levels) {
        if (level.buyer_pays_minor <= 0 || level.quantity <= 0) continue;
        const auto take = std::min(level.quantity, left);
        slice.levels.push_back(MarketBuyLevel{level.buyer_pays_minor, take});
        slice.covered_quantity += take;
        left -= take;
        if (left <= 0) break;
    }
    return slice;
}

std::expected<std::vector<MarketBuyBookSlice>, std::string> Market::buy_books_for_quantities(
    const Proxy& proxy, const std::vector<MarketItemQuantity>& items, int currency, std::string_view country,
    const std::map<std::string, std::string>& cookies) const {
    if (items.empty()) return std::unexpected(std::string("пустой список предметов"));
    if (currency <= 0 || std::string_view(steam_currency_iso(currency)) == "XXX") {
        return std::unexpected("неизвестный код валюты Steam: " + std::to_string(currency));
    }

    std::vector<MarketBuyBookSlice> out;
    out.reserve(items.size());
    for (const auto& item : items) {
        if (item.market_hash_name.empty()) {
            return std::unexpected(std::string("пустой market_hash_name в запросе стакана"));
        }
        if (item.quantity <= 0) {
            return std::unexpected("quantity <= 0 для " + item.market_hash_name);
        }
        const auto app_id = item.app_id == 0 ? 730u : item.app_id;
        auto book = order_book(proxy, item.market_hash_name, app_id, currency, country, cookies);
        if (!book) {
            return std::unexpected(item.market_hash_name + ": " + book.error());
        }
        auto slice = trim_buy_levels_to_quantity(book->buy_levels, item.quantity);
        slice.market_hash_name = book->market_hash_name;
        slice.app_id = book->app_id;
        slice.currency = book->currency;
        slice.currency_iso = book->currency_iso;
        out.push_back(std::move(slice));
    }
    return out;
}

std::expected<MarketQuote, std::string> Market::price_by_overview_lowest(const Proxy& proxy,
                                                                        std::string_view market_hash_name,
                                                                        std::uint32_t app_id, int currency) const {
    auto overview = sell_price(proxy, market_hash_name, app_id, currency);
    if (!overview) return std::unexpected(overview.error());
    if (overview->lowest_minor <= 0) {
        return std::unexpected(std::string("overview lowest_price пустой"));
    }
    MarketQuote quote;
    quote.buyer_pays_minor = overview->lowest_minor;
    quote.currency = overview->currency;
    quote.currency_iso = overview->currency_iso;
    quote.app_id = overview->app_id;
    quote.market_hash_name = overview->market_hash_name;
    quote.source = "overview_lowest";
    return quote;
}

std::expected<MarketQuote, std::string> Market::price_by_highest_buy(
    const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id, int currency,
    std::string_view country, const std::map<std::string, std::string>& cookies) const {
    auto book = order_book(proxy, market_hash_name, app_id, currency, country, cookies);
    if (!book) return std::unexpected(book.error());
    if (book->highest_buy_minor <= 0) {
        return std::unexpected(std::string("нет buy-ордера в стакане"));
    }
    MarketQuote quote;
    quote.buyer_pays_minor = book->highest_buy_minor;
    quote.currency = book->currency;
    quote.currency_iso = book->currency_iso;
    quote.app_id = book->app_id;
    quote.market_hash_name = book->market_hash_name;
    quote.source = "highest_buy";
    return quote;
}

std::expected<MarketQuote, std::string> Market::price_by_lowest_sell(
    const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id, int currency,
    std::string_view country, const std::map<std::string, std::string>& cookies) const {
    auto book = order_book(proxy, market_hash_name, app_id, currency, country, cookies);
    if (!book) return std::unexpected(book.error());
    if (book->lowest_sell_minor <= 0) {
        return std::unexpected(std::string("нет sell-ордера в стакане"));
    }
    MarketQuote quote;
    quote.buyer_pays_minor = book->lowest_sell_minor;
    quote.currency = book->currency;
    quote.currency_iso = book->currency_iso;
    quote.app_id = book->app_id;
    quote.market_hash_name = book->market_hash_name;
    quote.source = "lowest_sell";
    return quote;
}

std::expected<MarketQuote, std::string> Market::price_by_listing_ask(
    const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id, int currency,
    std::string_view country, const std::map<std::string, std::string>& cookies) const {
    auto live = price_by_lowest_sell(proxy, market_hash_name, app_id, currency, country, cookies);
    if (live) {
        live->source = "listing_ask";
        return live;
    }
    auto overview = price_by_overview_lowest(proxy, market_hash_name, app_id, currency);
    if (!overview) {
        return std::unexpected(live.error() + "; overview: " + overview.error());
    }
    overview->source = "listing_ask_overview";
    return overview;
}
