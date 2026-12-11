#pragma once

#include "http/proxy.h"

#include <string>
#include <utility>
#include <vector>

struct HttpResponse {
    int status = 0;
    std::string body;
    std::string eresult;                         ///< Код Steam из заголовка x-eresult. Пусто, если заголовка не было.
    std::vector<std::string> set_cookie;
    std::string location;
    std::string transport_error;                 ///< Ошибка сети. Пусто, если ответ дошёл.
};

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::string body;
    std::string content_type;
    std::vector<std::pair<std::string, std::string>> headers;
    Proxy proxy;
    int connect_timeout_seconds = 4;             ///< Сколько ждать установки соединения.
    int timeout_seconds = 8;                     ///< Сколько ждать весь запрос, включая ответ.
};

/// Один вызов — один сокет. Общего замка на время запроса нет, вызовы из разных потоков независимы.
[[nodiscard]] HttpResponse http_send(const HttpRequest& request);
