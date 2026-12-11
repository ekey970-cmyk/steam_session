#include "db/database.h"

#include <cctype>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace {

std::string trim(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    return std::string(value.substr(begin, end - begin));
}

void note_error(ImportReport& report, std::string message) {
    ++report.rejected;
    if (report.first_error.empty()) report.first_error = std::move(message);
}

}  // namespace

std::expected<ImportReport, std::string> Database::load_proxies(const std::filesystem::path& path, ProxyPool& pool) {
    std::ifstream file(path);
    if (!file) return std::unexpected("не открыть файл прокси: " + path.string());

    ImportReport report;
    std::string line;
    std::vector<Proxy> batch;
    batch.reserve(1024);

    const auto flush = [&] {
        if (batch.empty()) return;
        pool.add_many(batch);
        report.imported += batch.size();
        batch.clear();
    };

    while (std::getline(file, line)) {
        const auto text = trim(line);
        if (text.empty()) continue;
        if (text.starts_with("scheme,")) continue;
        ++report.lines_seen;
        auto proxy = Proxy::from_line(text);
        if (!proxy) {
            note_error(report, proxy.error());
            continue;
        }
        batch.push_back(std::move(*proxy));
        if (batch.size() >= 1024) flush();
    }
    flush();
    return report;
}

std::expected<ImportReport, std::string> Database::load_accounts(const std::filesystem::path& path,
                                                                AccountPool& pool) {
    std::ifstream file(path);
    if (!file) return std::unexpected("не открыть файл аккаунтов: " + path.string());

    ImportReport report;
    std::string line;
    std::vector<SteamSession> batch;
    batch.reserve(256);

    const auto flush = [&]() -> std::expected<void, std::string> {
        if (batch.empty()) return {};
        const auto added = batch.size();
        auto result = pool.add_many(batch);
        if (!result) {
            note_error(report, account_acquire_error_name(result.error()));
            return std::unexpected(report.first_error);
        }
        report.imported += added;
        batch.clear();
        return {};
    };

    while (std::getline(file, line)) {
        const auto text = trim(line);
        if (text.empty()) continue;
        if (text.starts_with("login,")) continue;
        ++report.lines_seen;
        auto account = SteamSession::from_csv_line(text);
        if (!account) {
            note_error(report, account.error());
            continue;
        }
        batch.push_back(std::move(*account));
        if (batch.size() >= 256) {
            if (auto flushed = flush(); !flushed) return std::unexpected(flushed.error());
        }
    }
    if (auto flushed = flush(); !flushed) return std::unexpected(flushed.error());
    return report;
}

std::expected<void, std::string> Database::load_directory(const std::filesystem::path& directory,
                                                          AccountPool& accounts, ProxyPool& proxies) {
    auto loaded_accounts = load_accounts(directory / "accounts.csv", accounts);
    if (!loaded_accounts) return std::unexpected(loaded_accounts.error());
    auto loaded_proxies = load_proxies(directory / "proxies.csv", proxies);
    if (!loaded_proxies) return std::unexpected(loaded_proxies.error());
    if (loaded_accounts->imported == 0) return std::unexpected(std::string("в accounts.csv нет рабочих аккаунтов"));
    if (loaded_proxies->imported == 0) return std::unexpected(std::string("в proxies.csv нет рабочих прокси"));
    return {};
}
