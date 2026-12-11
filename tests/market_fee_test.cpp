#include "market/market.h"

#include <cstdlib>
#include <iostream>

namespace {

int fails = 0;

void check(bool ok, std::string_view label) {
    if (!ok) {
        std::cerr << "FAIL " << label << '\n';
        ++fails;
    }
}

}  // namespace

int main() {
    Market market;
    const auto usd = default_market_fee_rules(1);

    auto cheap = market.buyer_price_from_proceeds(1, usd);
    check(cheap && cheap->buyer_pays_minor == 3 && cheap->steam_fee_minor == 1 && cheap->publisher_fee_minor == 1,
          "USD receive 1 → buyer 3");

    auto dollar = market.buyer_price_from_proceeds(100, usd);
    check(dollar && dollar->buyer_pays_minor == 115 && dollar->receive_minor == 100, "USD receive 100 → buyer 115");

    auto back = market.proceeds_from_buyer_price(115, usd);
    check(back && back->receive_minor == 100 && back->buyer_pays_minor == 115, "USD buyer 115 → receive 100");

    auto under = market.proceeds_at_or_below(114, usd);
    check(under && under->buyer_pays_minor <= 114 && under->receive_minor > 0, "USD at_or_below 114");

    auto bad = market.proceeds_from_buyer_price(2, usd);
    check(!bad, "USD buyer 2 is not a fee step");

    // RUB: wallet_fee_minimum ≈ 81 — как на скрине 2,12 → 3,74.
    MarketFeeRules rub = default_market_fee_rules(5);
    rub.fee_minimum = 81;
    auto listed = market.buyer_price_from_proceeds(212, rub);
    check(listed && listed->buyer_pays_minor == 374 && listed->steam_fee_minor == 81 &&
              listed->publisher_fee_minor == 81,
          "RUB receive 212 → buyer 374 (min 81)");

    auto from_buyer = market.proceeds_from_buyer_price(374, rub);
    check(from_buyer && from_buyer->receive_minor == 212, "RUB buyer 374 → receive 212");

    const char* wallet_json =
        R"({"wallet_currency":5,"wallet_fee_percent":"0.05","wallet_publisher_fee_percent_default":"0.10",)"
        R"("wallet_fee_minimum":"81","wallet_market_minimum":81,"wallet_currency_increment":1})";
    auto parsed = parse_market_fee_rules(wallet_json);
    check(parsed && parsed->currency == 5 && parsed->fee_minimum == 81, "parse g_rgWalletInfo RUB");

    if (fails) {
        std::cerr << "failed=" << fails << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "market_fee_test ok\n";
    return EXIT_SUCCESS;
}
