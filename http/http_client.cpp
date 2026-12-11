#include "http/http_client.h"

#include <curl/curl.h>

#include <mutex>

namespace {

std::once_flag g_curl_once;

void ensure_curl() {
    std::call_once(g_curl_once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::size_t write_body(char* data, std::size_t size, std::size_t count, void* user) {
    auto* body = static_cast<std::string*>(user);
    body->append(data, size * count);
    return size * count;
}

std::size_t write_header(char* data, std::size_t size, std::size_t count, void* user) {
    auto* response = static_cast<HttpResponse*>(user);
    const std::string line(data, size * count);
    const auto colon = line.find(':');
    if (colon == std::string::npos) return size * count;
    auto name = line.substr(0, colon);
    for (char& ch : name) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    auto value = line.substr(colon + 1);
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n' || value.back() == ' ')) value.pop_back();
    while (!value.empty() && value.front() == ' ') value.erase(value.begin());
    if (name == "x-eresult") response->eresult = value;
    else if (name == "set-cookie") response->set_cookie.push_back(value);
    else if (name == "location") response->location = value;
    return size * count;
}

}  // namespace

HttpResponse http_send(const HttpRequest& request) {
    ensure_curl();
    HttpResponse response;
    CURL* easy = curl_easy_init();
    if (!easy) {
        response.transport_error = "не удалось создать HTTP-клиент";
        return response;
    }

    curl_slist* headers = nullptr;
    for (const auto& [name, value] : request.headers) {
        headers = curl_slist_append(headers, (name + ": " + value).c_str());
    }
    if (!request.content_type.empty()) {
        headers = curl_slist_append(headers, ("Content-Type: " + request.content_type).c_str());
    }

    const std::string scheme = request.proxy.scheme.empty() ? "http" : request.proxy.scheme;
    const std::string proxy = request.proxy.host.empty()
                                  ? std::string{}
                                  : scheme + "://" + request.proxy.host + ":" + std::to_string(request.proxy.port);
    const std::string proxy_auth = request.proxy.username.empty()
                                       ? std::string{}
                                       : request.proxy.username + ":" + request.proxy.password;

    curl_easy_setopt(easy, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, static_cast<long>(request.connect_timeout_seconds));
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, static_cast<long>(request.timeout_seconds));
    // Пустая строка = все поддерживаемые кодировки; curl сам шлёт Accept-Encoding и распаковывает.
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &response.body);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, write_header);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, &response);
    if (proxy.empty()) {
        curl_easy_setopt(easy, CURLOPT_PROXY, "");
    } else {
        curl_easy_setopt(easy, CURLOPT_PROXY, proxy.c_str());
        if (!proxy_auth.empty()) curl_easy_setopt(easy, CURLOPT_PROXYUSERPWD, proxy_auth.c_str());
    }
    if (request.method == "POST") {
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDS, request.body.c_str());
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE, static_cast<long>(request.body.size()));
    } else {
        curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
    }

    const CURLcode code = curl_easy_perform(easy);
    if (code != CURLE_OK) {
        response.transport_error = curl_easy_strerror(code);
    } else {
        long status = 0;
        curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);
        response.status = static_cast<int>(status);
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(easy);
    return response;
}
