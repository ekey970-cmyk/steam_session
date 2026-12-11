#include "market/market.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

int fails = 0;

void expect_minor(std::string_view text, int currency, std::int64_t want, std::string_view label) {
    auto got = market_price_text_to_minor(text, currency);
    if (!got) {
        std::cerr << "FAIL " << label << ": parse error: " << got.error() << " text=[" << text << "]\n";
        ++fails;
        return;
    }
    if (*got != want) {
        std::cerr << "FAIL " << label << ": got " << *got << " want " << want << " text=[" << text << "]\n";
        ++fails;
        return;
    }
}

}  // namespace

int main() {
    // USD / EUR / RUB / UAH — дробные
    expect_minor("$0.12", 1, 12, "usd cents");
    expect_minor("$1,234.56", 1, 123456, "usd thousands");
    expect_minor("261,35€", 3, 26135, "eur comma");
    expect_minor("1.234,56€", 3, 123456, "eur thousands");
    expect_minor("8,88 руб.", 5, 888, "rub");
    expect_minor("7₴", 18, 700, "uah whole major");
    expect_minor("5,07₴", 18, 507, "uah frac");
    expect_minor("1 234,50 pуб.", 5, 123450, "rub space thousands");

    // Whole-unit market display
    expect_minor("¥100", 8, 100, "jpy");
    expect_minor("¥1,234", 8, 1234, "jpy thousands");
    expect_minor("₩12,000", 16, 12000, "krw");
    expect_minor("Rp 15.000", 10, 15000, "idr dot thousands");

    // ISO map smoke
    if (steam_currency_code("uah") != 18 || steam_currency_code("USD") != 1) {
        std::cerr << "FAIL iso map\n";
        ++fails;
    }
    if (steam_currency_has_decimals(1) != true || steam_currency_has_decimals(8) != false) {
        std::cerr << "FAIL decimals flags\n";
        ++fails;
    }

    if (fails) {
        std::cerr << "failed=" << fails << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "market_parse_test ok\n";
    return EXIT_SUCCESS;
}
