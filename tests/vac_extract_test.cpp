#include "db/database.h"
#include "session/account_pool.h"
#include "steam/player_bans.h"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    const std::string accounts_path =
        argc > 1 ? argv[1]
                 : "/home/e2key/Projects/cpp_language/steam-accs-parser/old/build-gui/db/accounts.csv";
    const std::string config_path =
        argc > 2 ? argv[2]
                 : "/home/e2key/Projects/cpp_language/steam-accs-parser/old/build-gui/config/config.cfg";

    auto api_key = read_steam_api_key(config_path);
    if (!api_key) {
        std::cerr << "api key: " << api_key.error() << '\n';
        return EXIT_FAILURE;
    }

    AccountPool pool;
    auto loaded = Database::load_accounts(accounts_path, pool);
    if (!loaded) {
        std::cerr << "load: " << loaded.error() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "csv lines=" << loaded->lines_seen << " imported=" << loaded->imported
              << " rejected=" << loaded->rejected << " pool_size=" << pool.size() << '\n';
    if (loaded->rejected > 0) std::cout << "first_reject=" << loaded->first_error << '\n';

    PlayerBansOptions options;
    options.batch_size = 100;
    options.parallel_requests = 8;
    options.max_attempts = 3;

    const auto started = std::chrono::steady_clock::now();
    auto split = pool.extract_banned(*api_key, options);
    const auto wall =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    if (!split) {
        std::cerr << "extract_banned: " << split.error() << '\n';
        return EXIT_FAILURE;
    }

    std::cout << "checked=" << split->checked << " banned_moved=" << split->banned_moved
              << " clean_remaining=" << split->clean_remaining
              << " skipped_no_steam_id=" << split->skipped_no_steam_id << " requests=" << split->requests
              << " retries=" << split->retries << " api_wall_ms=" << split->wall_time.count()
              << " total_wall_ms=" << wall.count() << '\n';
    std::cout << "pool_now=" << pool.size() << " banned_pool=" << split->banned_pool.size() << '\n';
    return EXIT_SUCCESS;
}
