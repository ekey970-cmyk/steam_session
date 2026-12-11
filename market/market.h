#pragma once

#include "http/proxy.h"

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Правила комиссии из `g_rgWalletInfo` (минимумы зависят от валюты кошелька).
struct MarketFeeRules {
    double steam_percent = 0.05;
    double publisher_percent = 0.10;
    std::int64_t fee_minimum = 1;         ///< wallet_fee_minimum (у RUB часто ~81, не 1).
    std::int64_t currency_increment = 1;  ///< wallet_currency_increment.
    int currency = 1;
};

/// Разложение цены маркета: buyer платит, seller получает на кошелёк.
struct MarketFeeBreakdown {
    std::int64_t receive_minor = 0;       ///< Сколько упадёт на баланс.
    std::int64_t steam_fee_minor = 0;
    std::int64_t publisher_fee_minor = 0;
    std::int64_t buyer_pays_minor = 0;    ///< Цена листинга / то, что видит покупатель.
    int currency = 1;
    std::string currency_iso;
};

/// Уровень buy-стакана: цена покупателя → сколько штук на этом уровне.
struct MarketBuyLevel {
    std::int64_t buyer_pays_minor = 0;
    std::int64_t quantity = 0;
};

/// Живой стакан (itemordershistogram), минорные единицы валюты запроса.
struct MarketOrderBook {
    std::int64_t lowest_sell_minor = 0;   ///< Самый дешёвый sell-ордер.
    std::int64_t highest_buy_minor = 0;   ///< Самый дорогой buy-ордер (0 — нет заявок).
    int currency = 1;
    std::string currency_iso;
    std::uint32_t app_id = 730;
    std::string market_hash_name;
    std::string item_nameid;
    /// Buy-уровни от дорогих к дешёвым (из buy_order_graph), без обрезки.
    std::vector<MarketBuyLevel> buy_levels;
};

/// Сколько одинаковых предметов нужно «пробить» в buy-стакане.
struct MarketItemQuantity {
    std::string market_hash_name;
    std::int64_t quantity = 0;
    std::uint32_t app_id = 730;
};

/// Верх buy-стакана, обрезанный под `requested_quantity` (дорого → дёшево).
struct MarketBuyBookSlice {
    std::string market_hash_name;
    std::uint32_t app_id = 730;
    int currency = 1;
    std::string currency_iso;
    std::int64_t requested_quantity = 0;
    std::int64_t covered_quantity = 0;  ///< Может быть < requested, если спроса мало.
    std::vector<MarketBuyLevel> levels;
};

/// Цена для выставления (то, что платит покупатель), один из трёх способов.
struct MarketQuote {
    std::int64_t buyer_pays_minor = 0;
    int currency = 1;
    std::string currency_iso;
    std::uint32_t app_id = 730;
    std::string market_hash_name;
    /// "overview_lowest" | "highest_buy" | "lowest_sell"
    std::string source;
};

/// Ответ priceoverview (lowest + median) — сырой overview, не один из трёх quote-способов.
struct MarketSellPrice {
    double lowest = 0;
    double median = 0;
    std::int64_t lowest_minor = 0;
    std::int64_t median_minor = 0;
    int currency = 1;
    std::string currency_iso;
    std::uint32_t app_id = 730;
    std::string market_hash_name;
};

[[nodiscard]] const char* steam_currency_iso(int currency_code) noexcept;
[[nodiscard]] int steam_currency_code(std::string_view currency_iso) noexcept;
[[nodiscard]] bool steam_currency_has_decimals(int currency_code) noexcept;

[[nodiscard]] std::expected<std::int64_t, std::string> market_price_text_to_minor(std::string_view text,
                                                                                  int currency);

[[nodiscard]] std::expected<MarketFeeRules, std::string> parse_market_fee_rules(std::string_view wallet_info_json);
[[nodiscard]] MarketFeeRules default_market_fee_rules(int currency, double publisher_fee = 0.10) noexcept;

/// Разбор buy_order_graph / обрезка под объём (для тестов и внутреннего использования).
[[nodiscard]] std::vector<MarketBuyLevel> parse_buy_order_graph(std::string_view histogram_json, int currency);
[[nodiscard]] MarketBuyBookSlice trim_buy_levels_to_quantity(std::vector<MarketBuyLevel> levels,
                                                            std::int64_t requested_quantity);

/// Подгрузить карту `market_hash_name → item_nameid` (CS2/TF2 JSON). Нужна для histogram после SSR-маркетa.
[[nodiscard]] bool market_load_item_nameids(std::string_view json_path);
/// Ручная подстановка nameid (тесты / точечный фикс без полного дампа).
void market_set_item_nameid(std::string_view market_hash_name, std::string_view item_nameid);
[[nodiscard]] std::optional<std::string> market_lookup_item_nameid(std::string_view market_hash_name);

/// Каталог цен маркета (прокси + публичный API + математика fees). Без аккаунтов.
class Market {
public:
    Market() = default;

    // --- три способа получить цену выставления (buyer pays, minor) ---

    /// 1) priceoverview → lowest_price (может отставать от стакана).
    [[nodiscard]] std::expected<MarketQuote, std::string> price_by_overview_lowest(
        const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id = 730, int currency = 1) const;

    /// 2) лучшая (максимальная) заявка на покупку → мгновенный матч при выставлении.
    [[nodiscard]] std::expected<MarketQuote, std::string> price_by_highest_buy(
        const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id = 730, int currency = 1,
        std::string_view country = "US", const std::map<std::string, std::string>& cookies = {}) const;

    /// 3) минимальная заявка на продажу из живого стакана.
    [[nodiscard]] std::expected<MarketQuote, std::string> price_by_lowest_sell(
        const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id = 730, int currency = 1,
        std::string_view country = "US", const std::map<std::string, std::string>& cookies = {}) const;

    /// Цена мгновенного выкупа: минимум, с которого продавцы выставляют (ask).
    /// Сначала живой lowest_sell, иначе priceoverview.lowest. Любой app_id.
    [[nodiscard]] std::expected<MarketQuote, std::string> price_by_listing_ask(
        const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id = 730, int currency = 1,
        std::string_view country = "US", const std::map<std::string, std::string>& cookies = {}) const;

    // --- стакан и комиссии ---

    [[nodiscard]] std::expected<MarketOrderBook, std::string> order_book(
        const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id = 730, int currency = 1,
        std::string_view country = "US", const std::map<std::string, std::string>& cookies = {}) const;

    /// Верх buy-стакана под объёмы: на каждый предмет — уровни (цена → qty), сумма qty ≈ запросу.
    /// Порядок выхода = порядку входа. Уровни отсортированы от дорогих к дешёвым.
    [[nodiscard]] std::expected<std::vector<MarketBuyBookSlice>, std::string> buy_books_for_quantities(
        const Proxy& proxy, const std::vector<MarketItemQuantity>& items, int currency,
        std::string_view country = "US", const std::map<std::string, std::string>& cookies = {}) const;

    [[nodiscard]] std::expected<MarketFeeBreakdown, std::string> proceeds_from_buyer_price(
        std::int64_t buyer_pays_minor, const MarketFeeRules& rules) const;

    [[nodiscard]] std::expected<MarketFeeBreakdown, std::string> proceeds_at_or_below(
        std::int64_t buyer_ceiling_minor, const MarketFeeRules& rules) const;

    [[nodiscard]] std::expected<MarketFeeBreakdown, std::string> buyer_price_from_proceeds(
        std::int64_t receive_minor, const MarketFeeRules& rules) const;

    /// Сырой priceoverview (lowest + median). Для отладки; для продажи — `price_by_*`.
    [[nodiscard]] std::expected<MarketSellPrice, std::string> sell_price(
        const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id = 730, int currency = 1) const;

    [[nodiscard]] std::expected<MarketSellPrice, std::string> sell_price_iso(
        const Proxy& proxy, std::string_view market_hash_name, std::string_view currency_iso,
        std::uint32_t app_id = 730) const;
};
