#include "db/database.h"
#include "session/work_lease.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

int main() {
    const fs::path root = fs::temp_directory_path() / "steam-combine-db-test";
    fs::create_directories(root);
    {
        std::ofstream accounts(root / "accounts.csv");
        accounts << "login,password,shared_secret,identity_secret,email,email_pass,revocation_code,steam_id\n";
        accounts << "alpha,pass1,shared1,identity1,a@b.c,mail,R1,76561198000000001\n";
        accounts << "beta,pass2,shared2,identity2,b@b.c,mail,R2,76561198000000002\n";
    }
    {
        std::ofstream proxies(root / "proxies.csv");
        proxies << "scheme,host,port,user,pass\n";
        proxies << "http,10.0.0.1,10000,user1,pass1\n";
        proxies << "http,10.0.0.2,10001,user2,pass2\n";
        proxies << "10.0.0.3:10002:user3:pass3\n";
    }

    AccountPool accounts;
    ProxyPool proxies;
    if (auto loaded = Database::load_directory(root, accounts, proxies); !loaded) {
        std::cerr << loaded.error() << '\n';
        return EXIT_FAILURE;
    }
    if (accounts.size() != 2 || proxies.size() != 3) {
        std::cerr << "импорт посчитал неверно\n";
        return EXIT_FAILURE;
    }

    std::size_t proxy_index = 0;
    {
        auto work = acquire_work_for(accounts, proxies, "alpha", std::chrono::milliseconds(100));
        if (!work) {
            std::cerr << "не удалось взять пару аккаунт+прокси\n";
            return EXIT_FAILURE;
        }
        if (work->session().login != "alpha" || work->proxy_value().host.empty()) {
            std::cerr << "пара собрана неверно\n";
            return EXIT_FAILURE;
        }
        proxy_index = work->proxy.index();
    }

    auto again = acquire_work_for(accounts, proxies, "alpha", std::chrono::milliseconds(100));
    if (!again || again->proxy.index() != proxy_index) {
        std::cerr << "закрепление прокси за аккаунтом не сработало\n";
        return EXIT_FAILURE;
    }

    auto any = acquire_work(accounts, proxies, std::chrono::milliseconds(100));
    if (!any) {
        std::cerr << "свободная пара не выдалась\n";
        return EXIT_FAILURE;
    }
    if (any->session().login == "alpha") {
        std::cerr << "второй поток не должен был получить уже занятый alpha\n";
        return EXIT_FAILURE;
    }

    std::cout << "database_work_test ok\n";
    return EXIT_SUCCESS;
}
