#include "http/proxy.h"

#include <cstdlib>
#include <iostream>

int main() {
    const auto fields = Proxy::from_fields("http", "10.0.0.1", "10000", "user", "secret");
    const auto url = Proxy::from_line("http://user:secret@10.0.0.1:10000");
    const auto csv = Proxy::from_line("http,10.0.0.1,10000,user,secret");
    const auto colon = Proxy::from_line("10.0.0.1:10000:user:secret");
    const auto bad = Proxy::from_line("http://10.0.0.1");

    if (!fields || !url || !csv || !colon) {
        std::cerr << "ожидался успешный разбор прокси\n";
        return EXIT_FAILURE;
    }
    if (bad) {
        std::cerr << "неполная строка не должна разбираться\n";
        return EXIT_FAILURE;
    }
    if (fields->port != 10000 || url->host != "10.0.0.1" || csv->username != "user" ||
        colon->password != "secret") {
        std::cerr << "поля прокси разобрались неверно\n";
        return EXIT_FAILURE;
    }
    std::cout << "proxy_parse_test ok\n";
    return EXIT_SUCCESS;
}
