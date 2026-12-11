#include "http/proxy.h"

#include "http/http_client.h"

#include <cctype>
#include <string>
#include <vector>

namespace {

std::string trim(std::string_view value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    return std::string(value.substr(begin, end - begin));
}

std::string lower_copy(std::string value) {
    for (char& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

bool valid_scheme(std::string_view scheme) {
    return scheme == "http" || scheme == "https" || scheme == "socks5";
}

std::expected<std::uint16_t, std::string> parse_port(std::string_view text) {
    if (text.empty()) return std::unexpected(std::string("порт пустой"));
    unsigned int port = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return std::unexpected(std::string("порт не число"));
        port = port * 10 + static_cast<unsigned int>(ch - '0');
        if (port > 65535) return std::unexpected(std::string("порт больше 65535"));
    }
    if (port == 0) return std::unexpected(std::string("порт не может быть 0"));
    return static_cast<std::uint16_t>(port);
}

std::expected<Proxy, std::string> make_proxy(std::string scheme, std::string host, std::string_view port_text,
                                            std::string username, std::string password) {
    scheme = lower_copy(trim(scheme));
    host = trim(host);
    username = trim(username);
    if (scheme.empty()) scheme = "http";
    if (!valid_scheme(scheme)) return std::unexpected(std::string("схема прокси должна быть http, https или socks5"));
    if (host.empty()) return std::unexpected(std::string("адрес прокси пустой"));
    auto port = parse_port(trim(port_text));
    if (!port) return std::unexpected(port.error());
    if (username.empty() != password.empty()) return std::unexpected(std::string("логин и пароль прокси задаются вместе"));
    Proxy proxy;
    proxy.scheme = std::move(scheme);
    proxy.host = std::move(host);
    proxy.port = *port;
    proxy.username = std::move(username);
    proxy.password = std::move(password);
    return proxy;
}

std::vector<std::string> split(std::string_view text, char separator, std::size_t limit) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (parts.size() + 1 < limit) {
        const auto found = text.find(separator, start);
        if (found == std::string_view::npos) break;
        parts.emplace_back(text.substr(start, found - start));
        start = found + 1;
    }
    parts.emplace_back(text.substr(start));
    return parts;
}

std::expected<Proxy, std::string> from_url(std::string_view line) {
    const auto scheme_end = line.find("://");
    if (scheme_end == std::string_view::npos) return std::unexpected(std::string("в строке прокси нет схемы"));
    const auto scheme = line.substr(0, scheme_end);
    std::string_view rest = line.substr(scheme_end + 3);
    std::string username;
    std::string password;
    const auto at = rest.rfind('@');
    if (at != std::string_view::npos) {
        const auto credentials = rest.substr(0, at);
        const auto colon = credentials.find(':');
        if (colon == std::string_view::npos) return std::unexpected(std::string("в строке прокси нет пароля"));
        username = std::string(credentials.substr(0, colon));
        password = std::string(credentials.substr(colon + 1));
        rest.remove_prefix(at + 1);
    }
    const auto colon = rest.rfind(':');
    if (colon == std::string_view::npos) return std::unexpected(std::string("в строке прокси нет порта"));
    return make_proxy(std::string(scheme), std::string(rest.substr(0, colon)), rest.substr(colon + 1),
                      std::move(username), std::move(password));
}

}  // namespace

std::expected<Proxy, std::string> Proxy::from_fields(std::string_view scheme, std::string_view host,
                                                    std::string_view port, std::string_view username,
                                                    std::string_view password) {
    return make_proxy(std::string(scheme), std::string(host), port, std::string(username), std::string(password));
}

std::expected<Proxy, std::string> Proxy::from_line(std::string_view line) {
    const auto text = trim(line);
    if (text.empty()) return std::unexpected(std::string("строка прокси пустая"));
    if (text.find("://") != std::string::npos) return from_url(text);
    if (text.find(',') != std::string::npos) {
        const auto parts = split(text, ',', 5);
        if (parts.size() != 5) return std::unexpected(std::string("в CSV-строке прокси нужно 5 полей"));
        return from_fields(parts[0], parts[1], parts[2], parts[3], parts[4]);
    }
    // user:pass@host:port
    if (const auto at = text.find('@'); at != std::string::npos) {
        return from_url(std::string("http://") + text);
    }
    const auto parts = split(text, ':', 4);
    if (parts.size() == 2) return from_fields("http", parts[0], parts[1], "", "");
    if (parts.size() == 4) return from_fields("http", parts[0], parts[1], parts[2], parts[3]);
    return std::unexpected(std::string("строка прокси не разобрана"));
}

bool Proxy::check() const {
    HttpRequest request;
    request.method = "GET";
    request.url = "http://connectivitycheck.gstatic.com/generate_204";
    request.proxy = *this;
    request.connect_timeout_seconds = 2;
    request.timeout_seconds = 3;
    const HttpResponse response = http_send(request);
    return response.transport_error.empty() && response.status == 204;
}
