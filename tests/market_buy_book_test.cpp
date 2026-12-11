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
    const char* graph =
        R"({"success":1,"lowest_sell_order":"912","highest_buy_order":"906",)"
        R"("buy_order_graph":[[9.06,2,"a"],[9.00,5,"b"],[8.50,12,"c"]]})";

    auto levels = parse_buy_order_graph(graph, 5);  // RUB
    check(levels.size() == 3, "3 buy levels");
    check(levels.size() >= 1 && levels[0].buyer_pays_minor == 906 && levels[0].quantity == 2, "top 9.06 x2");
    check(levels.size() >= 2 && levels[1].buyer_pays_minor == 900 && levels[1].quantity == 3, "next 9.00 x3");
    check(levels.size() >= 3 && levels[2].buyer_pays_minor == 850 && levels[2].quantity == 7, "next 8.50 x7");

    auto slice = trim_buy_levels_to_quantity(levels, 4);
    check(slice.requested_quantity == 4 && slice.covered_quantity == 4, "cover 4");
    check(slice.levels.size() == 2, "2 trimmed levels");
    check(slice.levels.size() >= 1 && slice.levels[0].buyer_pays_minor == 906 && slice.levels[0].quantity == 2,
          "take 2 @906");
    check(slice.levels.size() >= 2 && slice.levels[1].buyer_pays_minor == 900 && slice.levels[1].quantity == 2,
          "take 2 @900");

    auto short_slice = trim_buy_levels_to_quantity(levels, 100);
    check(short_slice.covered_quantity == 12 && short_slice.requested_quantity == 100, "thin book covered=12");

    if (fails) {
        std::cerr << "failed=" << fails << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "market_buy_book_test ok\n";
    return EXIT_SUCCESS;
}
