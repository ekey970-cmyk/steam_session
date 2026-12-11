#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

/// Один прокси. Поля проверяются при создании. Доступность в сеть — отдельным вызовом check.
struct Proxy {
    std::string scheme = "http";  ///< Схема соединения с прокси: http, https или socks5.
    std::string host;             ///< Адрес прокси.
    std::uint16_t port = 0;       ///< Порт прокси.
    std::string username;         ///< Логин прокси. Пустой, если авторизации нет.
    std::string password;         ///< Пароль прокси. Пустой, если авторизации нет.

    /// Пять полей по отдельности: схема, адрес, порт, логин, пароль.
    [[nodiscard]] static std::expected<Proxy, std::string> from_fields(std::string_view scheme, std::string_view host,
                                                                       std::string_view port, std::string_view username,
                                                                       std::string_view password);

    /// Одна строка: `схема://логин:пароль@адрес:порт`, `адрес:порт:логин:пароль` или CSV `схема,адрес,порт,логин,пароль`.
    [[nodiscard]] static std::expected<Proxy, std::string> from_line(std::string_view line);

    /// Короткий запрос через прокси. Истина, если прокси дошёл до сети и получил пустой ответ 204.
    [[nodiscard]] bool check() const;
};
