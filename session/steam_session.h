#pragma once

#include "http/proxy.h"
#include "market/market.h"
#include "session/inventory.h"
#include "tf2/team_fortress2.h"

#include <chrono>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

inline constexpr std::uint32_t k_cs2_app_id = 730;
inline constexpr std::uint32_t k_cs2_prime_package_id = 54029;

struct LoginFailure {
    std::string step;     ///< На каком шаге вход остановился.
    std::string message;  ///< Что ответили сеть или Steam, без пароля и токена.
};

/// Лицензии аккаунта из store dynamicstore/userdata (после сессии).
struct LicenseSnapshot {
    std::unordered_set<std::uint32_t> app_ids;
    std::unordered_set<std::uint32_t> package_ids;

    [[nodiscard]] bool owns_package(std::uint32_t package_id) const noexcept {
        return package_ids.contains(package_id);
    }
    [[nodiscard]] bool owns_app(std::uint32_t app_id) const noexcept { return app_ids.contains(app_id); }
    [[nodiscard]] bool has_cs2_prime() const noexcept { return owns_package(k_cs2_prime_package_id); }
};

/// Кошелёк + правила комиссии с /market/ (g_rgWalletInfo).
struct SteamWalletInfo {
    int currency = 1;
    std::string currency_iso;
    MarketFeeRules fees;
    std::int64_t balance_minor = 0;  ///< Доступный баланс (0, если источник не отдал сумму).
    std::int64_t pending_minor = 0;  ///< Hold / pending.
};

/// Результат выставления лота на Community Market.
struct MarketSellResult {
    std::string listing_id;
    std::int64_t buyer_pays_minor = 0;  ///< Цена покупателя (минорные единицы валюты кошелька).
    std::int64_t receive_minor = 0;     ///< Сколько упадёт на баланс после комиссии.
    int currency = 1;
    std::string currency_iso;
    bool needs_mobile_confirmation = false;
    bool confirmed = false;
};

struct SellByBuyOrdersOptions {
    std::chrono::milliseconds listing_gap{2000};  ///< Пауза между лотами одного аккаунта.
    /// Если задан — wallet / buy-book / sellitem / confirm идут через него.
    /// Вход и инвентарь остаются на session-прокси (аргумент sell_marketable_by_buy_orders).
    std::optional<Proxy> market_proxy;
};

/// Итог продажи marketable-инвентаря по buy-стакану (один аккаунт).
struct MarketSellBatchResult {
    std::string login;
    int listed_ok = 0;
    int failed = 0;
    int skipped = 0;
    int candidates = 0;
    std::string error;  ///< Ошибка на уровне аккаунта (вход/инвентарь/стакан); лоты тогда не считались.
    std::vector<std::string> lines;  ///< Короткие строки по предметам (без секретов).
};

/// Результат createbuyorder / мгновенного выкупа по ask.
struct MarketPurchaseResult {
    std::string buy_order_id;
    std::string market_hash_name;
    std::uint32_t app_id = 0;
    std::int64_t quantity_requested = 0;
    std::int64_t quantity_purchased = 0;
    std::int64_t unit_ask_minor = 0;     ///< Цена за 1 шт. (buyer pays).
    std::int64_t price_total_minor = 0;  ///< unit * quantity в createbuyorder.
    int currency = 1;
    std::string currency_iso;
    std::string source;
    bool confirmed = false;
};

struct BuyAtAskOptions {
    std::chrono::milliseconds purchase_gap{1500};
    std::int64_t max_unit_minor = 0;  ///< 0 = без потолка; иначе отказ, если ask выше.
    /// Надбавка к ask в ордере (при параллели глубина на точном ask мала — иначе ордер висит).
    std::int64_t bid_premium_minor = 0;
    /// Сколько ждать исполнения active-ордера до cancel.
    std::chrono::milliseconds fill_wait{std::chrono::seconds(90)};
    bool cancel_unfilled = true;
};

struct MarketBuyBatchResult {
    std::string login;
    int purchased_ok = 0;
    int failed = 0;
    int skipped = 0;
    std::string error;
    std::vector<std::string> lines;
};

struct DistributeBuyOptions {
    BuyAtAskOptions buy;
    int authorize_attempts = 4;
    std::chrono::milliseconds proxy_timeout{std::chrono::seconds(8)};
    int max_workers = 0;
    /// Потолок штук одного hash на аккаунт (0 = без лимита, пока хватает баланса).
    int max_per_item_per_account = 0;
};

struct AffordableBuyItem {
    std::string market_hash_name;
    std::uint32_t app_id = 440;
};

/// Состояния trade offer (Steam ETradeOfferState).
inline constexpr int k_trade_state_invalid = 1;
inline constexpr int k_trade_state_active = 2;
inline constexpr int k_trade_state_accepted = 3;
inline constexpr int k_trade_state_expired = 5;
inline constexpr int k_trade_state_canceled = 6;
inline constexpr int k_trade_state_declined = 7;
inline constexpr int k_trade_state_needs_confirmation = 9;
inline constexpr int k_trade_state_in_escrow = 11;

struct TradeOptions {
    std::string message;
    std::chrono::milliseconds confirm_gap{1500};
};

struct TradeResult {
    std::string trade_offer_id;
    std::string trade_id;
    int state = 0;
    bool sender_confirmed = false;
    bool receiver_confirmed = false;
    bool in_escrow = false;
};

/// Токены и куки, которые Steam выдаёт после успешного входа.
struct SteamLoginResult {
    std::string steam_id;                                             ///< Номер аккаунта, привязанный к этим токенам.
    std::string access_token;                                         ///< Короткий пропуск для инвентаря, маркета и магазина.
    std::string refresh_token;                                        ///< Долгий пропуск для нового access_token без пароля.
    std::string session_id;                                           ///< Кука сообщества для запросов инвентаря и маркета.
    std::map<std::string, std::string> cookies;                       ///< Куки после finalizelogin / transfer.
    std::chrono::system_clock::time_point access_token_expires_at{};  ///< Конец срока access_token. Ноль — срок неизвестен.
};

/// Аккаунт. Результат входа отсутствует, пока вход не выполнен.
struct SteamSession {
    std::string login;                             ///< Имя входа и ключ строки в базе.
    std::string password;                          ///< Пароль первого запроса авторизации.
    std::string shared_secret;                     ///< Секрет одноразового кода мобильного Guard.
    std::string identity_secret;                   ///< Секрет подтверждения продажи и обмена.
    std::string steam_id;                          ///< Номер из базы, если он известен до входа.
    std::string region;                            ///< ISO страны (UA/US/…), из store/cookies. Пусто, пока неизвестен.
    std::optional<SteamLoginResult> login_result;  ///< Результат входа. Пусто, пока вход не выполнен.
    std::optional<InventorySnapshot> inventory;    ///< Последний снятый инвентарь. Пусто, пока не вызывали fetch.

    /// Поля по отдельности. email и revocation в сессию не входят.
    [[nodiscard]] static std::expected<SteamSession, std::string> from_fields(
        std::string_view login, std::string_view password, std::string_view shared_secret,
        std::string_view identity_secret, std::string_view steam_id = {});

    /// CSV: login,password,shared_secret,identity_secret[,email,email_pass,revocation,steam_id]
    [[nodiscard]] static std::expected<SteamSession, std::string> from_csv_line(std::string_view line);

    /// Истина, когда результат входа уже содержит access_token.
    [[nodiscard]] bool signed_in() const noexcept;

    /// Локально: токен есть и JWT `exp` ещё не наступил (с запасом `skew`).
    /// Если `exp` неизвестен (0) — считаем usable, пока есть access_token.
    [[nodiscard]] bool session_usable(
        std::chrono::seconds skew = std::chrono::seconds(120)) const noexcept;

    /// Входит в Steam через уже выданный прокси и записывает login_result.
    /// Всегда полный логин. Неудача не стирает прежний результат.
    [[nodiscard]] std::expected<void, LoginFailure> sign_in(const Proxy& proxy);

    /// Если `session_usable()` — ничего не делает; иначе полный `sign_in`.
    [[nodiscard]] std::expected<void, LoginFailure> ensure_signed_in(const Proxy& proxy);

    /// Лицензии магазина по текущей сессии (`/dynamicstore/userdata/`). Нужен успешный sign_in.
    [[nodiscard]] std::expected<LicenseSnapshot, LoginFailure> fetch_licenses(const Proxy& proxy);

    /// CS2 Prime по сессии: пакет 54029 в лицензиях store.
    [[nodiscard]] std::expected<bool, LoginFailure> has_prime(const Proxy& proxy);

    /// Инвентарь по сессии (по умолчанию CS2 730/2 + trade-protected 16). Пишет в inventory.
    /// `include_trade_protected=false` — не ходить в context 16 (для продажи на маркет не нужен).
    [[nodiscard]] std::expected<InventorySnapshot, LoginFailure> fetch_inventory(
        const Proxy& proxy, std::uint32_t app_id = 730, std::string_view context_id = "2",
        bool include_trade_protected = true);

    /// Обновляет region из cookies / лёгкого запроса в store. Нужен sign_in.
    [[nodiscard]] std::expected<std::string, LoginFailure> fetch_region(const Proxy& proxy);

    /// Смена страны витрины и валюты кошелька (если Steam ещё не зафиксировал wallet).
    /// Делает POST /country/setcountry (store+checkout) и /account/setcountry, затем
    /// проверяет `fetch_wallet`: для известных стран валюта должна совпасть (UA→UAH, RU→RUB, …).
    /// `proxy` обязан выходить из целевой страны — иначе Steam снова подставит валюту по IP.
    /// Нужен sign_in. Успех = region cookie + (если маппинг известен) валюта кошелька.
    [[nodiscard]] std::expected<std::string, LoginFailure> change_wallet_region(const Proxy& proxy,
                                                                                std::string_view country_code);

    /// Валюта и комиссии кошелька: сначала лёгкий store JSON, иначе g_rgWalletInfo с /market/.
    [[nodiscard]] std::expected<SteamWalletInfo, LoginFailure> fetch_wallet(const Proxy& proxy);

    /// Выставить предмет на маркет. `buyer_pays_minor` — цена покупателя (как в priceoverview).
    /// `rules` — из fetch_wallet(); POST price = сумма на баланс; затем mobile confirm при необходимости.
    [[nodiscard]] std::expected<MarketSellResult, LoginFailure> sell_item(const Proxy& proxy,
                                                                          const InventoryItem& item,
                                                                          std::int64_t buyer_pays_minor,
                                                                          const MarketFeeRules& rules);

    /// Сырой `/market/mylistings/render/` (для поиска listing id по asset/имени).
    [[nodiscard]] std::expected<std::string, LoginFailure> fetch_my_listings_render(const Proxy& proxy,
                                                                                    int start = 0,
                                                                                    int count = 100);

    /// Снять лот с маркета (`POST /market/removelisting/{id}`).
    [[nodiscard]] std::expected<void, LoginFailure> remove_market_listing(const Proxy& proxy,
                                                                          std::string_view listing_id);

    /// Инвентарь → buy_books_for_quantities (свой запрос к маркету) → sell_item по уровням стакана.
    [[nodiscard]] MarketSellBatchResult sell_marketable_by_buy_orders(
        const Proxy& proxy, const SellByBuyOrdersOptions& options = {});

    /// Мгновенный закуп по ask (минимум продавцов): createbuyorder на price_by_listing_ask.
    /// Любой app_id / market_hash_name. `quantity` штук; потолок цены за 1 шт. — ask (±0).
    [[nodiscard]] std::expected<MarketPurchaseResult, LoginFailure> buy_item_at_ask(
        const Proxy& proxy, std::string_view market_hash_name, std::uint32_t app_id = 440,
        std::int64_t quantity = 1, const BuyAtAskOptions& options = {});

    /// Трейд с другой активной сессией: `give` — предметы this → partner, `receive` — partner → this.
    /// Обе сессии должны быть signed_in (метод сам сделает ensure_signed_in).
    /// Пустой `receive` = односторонний оффер. Нужны identity_secret с обеих сторон для confirm.
    [[nodiscard]] std::expected<TradeResult, LoginFailure> trade_with(
        const Proxy& proxy, SteamSession& partner, const Proxy& partner_proxy,
        std::span<const InventoryItem> give, std::span<const InventoryItem> receive = {},
        const TradeOptions& options = {});

    /// Односторонний оффер по trade URL (partner account id + token), без accept партнёра.
    /// Для market.csgo P2P: trade-request-give-p2p → send → mobile confirm → trade-ready.
    [[nodiscard]] std::expected<TradeResult, LoginFailure> send_trade_offer(
        const Proxy& proxy, std::string_view partner_account_id, std::string_view trade_token,
        std::span<const InventoryItem> give, const TradeOptions& options = {});

    /// DoctorMcKay/node-tf2: CM WebSocket + TF2 GC (ClientHello / backpack / itemAcquired).
    /// Нужен `login_result.refresh_token` после sign_in. Move-only сессия GC.
    [[nodiscard]] std::expected<Tf2Session, CmError> connect_tf2(const Proxy* proxy = nullptr) const;

    /// SteamClient refresh JWT (aud∋client) для CM logon. Без него ClientLogon → eresult=5.
    [[nodiscard]] std::expected<std::string, CmError> fetch_client_refresh_token(
        const Proxy& proxy) const;

    /// CM WebSocket logon (idle / free license / games played). caller владеет клиентом.
    [[nodiscard]] std::expected<std::unique_ptr<SteamCmClient>, CmError> connect_cm(
        const Proxy* proxy = nullptr) const;

    /// Trade URL вида `https://steamcommunity.com/tradeoffer/new/?partner=…&token=…`.
    [[nodiscard]] std::expected<std::string, LoginFailure> fetch_trade_offer_url(const Proxy& proxy);
};
