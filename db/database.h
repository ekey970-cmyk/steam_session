#pragma once

#include "http/proxy_pool.h"
#include "session/account_pool.h"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>

/// Отчёт одной загрузки с диска в пул.
struct ImportReport {
    std::size_t lines_seen = 0;      ///< Непустых строк в файле, без заголовка.
    std::size_t imported = 0;        ///< Успешно добавлено в пул.
    std::size_t rejected = 0;        ///< Строки с ошибкой разбора или дубликаты.
    std::string first_error;         ///< Первая ошибка, если rejected > 0.
};

/// Мост «диск → пулы». Сам ничего не выдаёт в работу и пулы между собой не связывает.
class Database {
public:
    /// CSV `scheme,host,port,user,pass` или по одной прокси-строке на линию.
    [[nodiscard]] static std::expected<ImportReport, std::string> load_proxies(const std::filesystem::path& path,
                                                                               ProxyPool& pool);

    /// CSV `login,password,shared_secret,identity_secret,...,steam_id`.
    [[nodiscard]] static std::expected<ImportReport, std::string> load_accounts(const std::filesystem::path& path,
                                                                                AccountPool& pool);

    /// Загрузить оба каталога из папки: accounts.csv и proxies.csv.
    [[nodiscard]] static std::expected<void, std::string> load_directory(const std::filesystem::path& directory,
                                                                         AccountPool& accounts, ProxyPool& proxies);
};
