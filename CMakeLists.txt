cmake_minimum_required(VERSION 3.20)
project(steam_session LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Сборка и тесты лежат в bin/ у корня new/.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/bin)

find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)
find_package(ZLIB REQUIRED)

add_library(steam_session
    session/steam_session.cpp
    session/account_pool.cpp
    session/inventory.cpp
    session/market_sell.cpp
    session/market_buy.cpp
    session/trade.cpp
    session/work_lease.cpp
    db/database.cpp
    http/http_client.cpp
    http/proxy.cpp
    http/proxy_pool.cpp
    crypto/steam_crypto.cpp
    auth/protobuf.cpp
    steam/player_bans.cpp
    steam/cm_client.cpp
    tf2/team_fortress2.cpp
    market/market.cpp
)
add_library(steam_session::steam_session ALIAS steam_session)
target_include_directories(steam_session PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(steam_session PUBLIC OpenSSL::Crypto CURL::libcurl ZLIB::ZLIB)

include(GNUInstallDirs)
install(TARGETS steam_session
    EXPORT steam_sessionTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
install(DIRECTORY
    auth crypto db http market session steam tf2
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)
install(EXPORT steam_sessionTargets
    FILE steam_sessionTargets.cmake
    NAMESPACE steam_session::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/steam_session
)
include(CMakePackageConfigHelpers)
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/steam_sessionConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/steam_sessionConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/steam_session
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/steam_sessionConfigVersion.cmake
    VERSION 1.0.0
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/steam_sessionConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/steam_sessionConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/steam_session
)

enable_testing()
add_executable(proxy_parse_test tests/proxy_parse_test.cpp)
target_link_libraries(proxy_parse_test PRIVATE steam_session)
add_test(NAME proxy_parse_test COMMAND proxy_parse_test)

add_executable(proxy_pool_test tests/proxy_pool_test.cpp)
target_link_libraries(proxy_pool_test PRIVATE steam_session)
add_test(NAME proxy_pool_test COMMAND proxy_pool_test)

add_executable(account_pool_test tests/account_pool_test.cpp)
target_link_libraries(account_pool_test PRIVATE steam_session)
add_test(NAME account_pool_test COMMAND account_pool_test)

add_executable(database_work_test tests/database_work_test.cpp)
target_link_libraries(database_work_test PRIVATE steam_session)
add_test(NAME database_work_test COMMAND database_work_test)

add_executable(sign_in_10_test tests/sign_in_10_test.cpp)
target_link_libraries(sign_in_10_test PRIVATE steam_session)

add_executable(sign_in_100_test tests/sign_in_100_test.cpp)
target_link_libraries(sign_in_100_test PRIVATE steam_session)

add_executable(vac_extract_test tests/vac_extract_test.cpp)
target_link_libraries(vac_extract_test PRIVATE steam_session)

add_executable(prime_check_test tests/prime_check_test.cpp)
target_link_libraries(prime_check_test PRIVATE steam_session)

add_executable(prime_filter_test tests/prime_filter_test.cpp)
target_link_libraries(prime_filter_test PRIVATE steam_session)

add_executable(farm_ready_filter_test tests/farm_ready_filter_test.cpp)
target_link_libraries(farm_ready_filter_test PRIVATE steam_session)

add_executable(inventory_fetch_test tests/inventory_fetch_test.cpp)
target_link_libraries(inventory_fetch_test PRIVATE steam_session)

add_executable(market_price_test tests/market_price_test.cpp)
target_link_libraries(market_price_test PRIVATE steam_session)

add_executable(market_parse_test tests/market_parse_test.cpp)
target_link_libraries(market_parse_test PRIVATE steam_session)
add_test(NAME market_parse_test COMMAND market_parse_test)

add_executable(market_fee_test tests/market_fee_test.cpp)
target_link_libraries(market_fee_test PRIVATE steam_session)
add_test(NAME market_fee_test COMMAND market_fee_test)

add_executable(market_buy_book_test tests/market_buy_book_test.cpp)
target_link_libraries(market_buy_book_test PRIVATE steam_session)
add_test(NAME market_buy_book_test COMMAND market_buy_book_test)

add_executable(market_sell_test tests/market_sell_test.cpp)
target_link_libraries(market_sell_test PRIVATE steam_session)

add_executable(market_sell_all_test tests/market_sell_all_test.cpp)
target_link_libraries(market_sell_all_test PRIVATE steam_session)

add_executable(market_sell_pool_test tests/market_sell_pool_test.cpp)
target_link_libraries(market_sell_pool_test PRIVATE steam_session)

add_executable(market_buy_test tests/market_buy_test.cpp)
target_link_libraries(market_buy_test PRIVATE steam_session)

add_executable(market_buy_pool_test tests/market_buy_pool_test.cpp)
target_link_libraries(market_buy_pool_test PRIVATE steam_session)

add_executable(trade_two_way_test tests/trade_two_way_test.cpp)
target_link_libraries(trade_two_way_test PRIVATE steam_session)

add_executable(trade_farm_collect_test tests/trade_farm_collect_test.cpp)
target_link_libraries(trade_farm_collect_test PRIVATE steam_session)

add_executable(wallet_cis_scan_test tests/wallet_cis_scan_test.cpp)
target_link_libraries(wallet_cis_scan_test PRIVATE steam_session)

add_executable(region_change_test tests/region_change_test.cpp)
target_link_libraries(region_change_test PRIVATE steam_session)

add_executable(region_change_batch_test tests/region_change_batch_test.cpp)
target_link_libraries(region_change_batch_test PRIVATE steam_session)

add_executable(region_change_capture tests/region_change_capture.cpp)
target_link_libraries(region_change_capture PRIVATE steam_session)

add_executable(tf2_keys_tradable_test tests/tf2_keys_tradable_test.cpp)
target_link_libraries(tf2_keys_tradable_test PRIVATE steam_session)

add_executable(proxy_load_check tests/proxy_load_check.cpp)
target_link_libraries(proxy_load_check PRIVATE steam_session)

add_executable(tf2_gc_smoke_test tests/tf2_gc_smoke_test.cpp)
target_link_libraries(tf2_gc_smoke_test PRIVATE steam_session)
add_test(NAME tf2_gc_smoke_test COMMAND tf2_gc_smoke_test)

add_executable(tf2_premium_farm_run tests/tf2_premium_farm_run.cpp)
target_link_libraries(tf2_premium_farm_run PRIVATE steam_session)

add_executable(cs2_rich_trade_links tests/cs2_rich_trade_links.cpp)
target_link_libraries(cs2_rich_trade_links PRIVATE steam_session)

add_executable(cs2_inventory_value_scan tests/cs2_inventory_value_scan.cpp)
target_link_libraries(cs2_inventory_value_scan PRIVATE steam_session)
