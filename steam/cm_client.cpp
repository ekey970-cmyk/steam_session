#include "steam/cm_client.h"

#include "auth/protobuf.h"

#include <curl/curl.h>
#include <curl/websockets.h>
#include <zlib.h>

#include <cstring>
#include <random>

namespace {

CmError fail(std::string step, std::string message) {
    return CmError{std::move(step), std::move(message)};
}

void apply_proxy(CURL* easy, const Proxy* proxy) {
    if (!proxy || proxy->host.empty()) {
        curl_easy_setopt(easy, CURLOPT_PROXY, "");
        return;
    }
    const std::string scheme = proxy->scheme.empty() ? "http" : proxy->scheme;
    const std::string proxy_url = scheme + "://" + proxy->host + ":" + std::to_string(proxy->port);
    curl_easy_setopt(easy, CURLOPT_PROXY, proxy_url.c_str());
    if (!proxy->username.empty()) {
        const std::string auth = proxy->username + ":" + proxy->password;
        curl_easy_setopt(easy, CURLOPT_PROXYUSERPWD, auth.c_str());
    }
}

void append_u32_le(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v >> 16));
    out.push_back(static_cast<std::uint8_t>(v >> 24));
}

void append_u64_le(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

std::uint32_t read_u32_le(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::vector<std::uint8_t> gunzip_or_copy(std::span<const std::uint8_t> data, std::uint32_t size_unzipped) {
    if (size_unzipped == 0) return std::vector<std::uint8_t>(data.begin(), data.end());
    std::vector<std::uint8_t> out(size_unzipped);
    z_stream strm{};
    strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data.data()));
    strm.avail_in = static_cast<uInt>(data.size());
    strm.next_out = out.data();
    strm.avail_out = static_cast<uInt>(out.size());
    if (inflateInit2(&strm, 16 + MAX_WBITS) != Z_OK) return {};
    const int rc = inflate(&strm, Z_FINISH);
    inflateEnd(&strm);
    if (rc != Z_STREAM_END) return {};
    out.resize(strm.total_out);
    return out;
}

std::string parse_json_string_field(std::string_view json, std::string_view key) {
    const std::string pattern = "\"" + std::string(key) + "\"";
    const auto pos = json.find(pattern);
    if (pos == std::string_view::npos) return {};
    auto colon = json.find(':', pos + pattern.size());
    if (colon == std::string_view::npos) return {};
    auto q1 = json.find('"', colon + 1);
    if (q1 == std::string_view::npos) return {};
    auto q2 = json.find('"', q1 + 1);
    if (q2 == std::string_view::npos) return {};
    return std::string(json.substr(q1 + 1, q2 - q1 - 1));
}

}  // namespace

SteamCmClient::SteamCmClient() = default;

SteamCmClient::~SteamCmClient() { disconnect(); }

void SteamCmClient::disconnect() {
    logged_on_ = false;
    if (curl_) {
        curl_easy_cleanup(static_cast<CURL*>(curl_));
        curl_ = nullptr;
    }
}

std::expected<std::vector<std::string>, CmError> SteamCmClient::pick_cm_endpoints(const Proxy* proxy) {
    CURL* easy = curl_easy_init();
    if (!easy) return std::unexpected(fail("cm", "curl_easy_init"));
    std::string body;
    const auto write_cb = +[](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
        auto* s = static_cast<std::string*>(userdata);
        s->append(ptr, size * nmemb);
        return size * nmemb;
    };
    curl_easy_setopt(easy, CURLOPT_URL, "https://api.steampowered.com/ISteamDirectory/GetCMListForConnect/v1/?cellid=0");
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    apply_proxy(easy, proxy);
    const CURLcode rc = curl_easy_perform(easy);
    curl_easy_cleanup(easy);
    if (rc != CURLE_OK) return std::unexpected(fail("cm-list", curl_easy_strerror(rc)));

    std::vector<std::string> endpoints;
    std::size_t search = 0;
    while (endpoints.size() < 8) {
        const auto type_pos = body.find("\"type\":\"websockets\"", search);
        if (type_pos == std::string::npos) break;
        const auto obj_start = body.rfind('{', type_pos);
        const auto obj_end = body.find('}', type_pos);
        if (obj_start != std::string::npos && obj_end != std::string::npos) {
            const auto slice = std::string_view(body).substr(obj_start, obj_end - obj_start + 1);
            auto ep = parse_json_string_field(slice, "endpoint");
            if (!ep.empty()) endpoints.push_back(std::move(ep));
        }
        search = type_pos + 1;
    }
    if (endpoints.empty()) return std::unexpected(fail("cm-list", "нет websockets CM"));
    return endpoints;
}

std::expected<void, CmError> SteamCmClient::ws_connect(std::string_view endpoint, const Proxy* proxy) {
    disconnect();
    CURL* easy = curl_easy_init();
    if (!easy) return std::unexpected(fail("ws", "curl_easy_init"));
    const std::string url = "wss://" + std::string(endpoint) + "/cmsocket/";
    curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy, CURLOPT_CONNECT_ONLY, 2L);  // WebSocket
    curl_easy_setopt(easy, CURLOPT_TIMEOUT, 30L);
    apply_proxy(easy, proxy);
    const CURLcode rc = curl_easy_perform(easy);
    if (rc != CURLE_OK) {
        curl_easy_cleanup(easy);
        return std::unexpected(fail("ws-connect", curl_easy_strerror(rc)));
    }
    curl_ = easy;
    recv_buf_.clear();
    return {};
}

std::expected<void, CmError> SteamCmClient::ws_send(std::span<const std::uint8_t> data) {
    if (!curl_) return std::unexpected(fail("ws-send", "нет соединения"));
    size_t sent = 0;
    const CURLcode rc =
        curl_ws_send(static_cast<CURL*>(curl_), data.data(), data.size(), &sent, 0, CURLWS_BINARY);
    if (rc != CURLE_OK) return std::unexpected(fail("ws-send", curl_easy_strerror(rc)));
    return {};
}

std::expected<std::vector<std::uint8_t>, CmError> SteamCmClient::ws_recv(std::chrono::milliseconds timeout) {
    if (!curl_) return std::unexpected(fail("ws-recv", "нет соединения"));
    curl_easy_setopt(static_cast<CURL*>(curl_), CURLOPT_TIMEOUT_MS, static_cast<long>(timeout.count()));
    std::vector<std::uint8_t> buf(256 * 1024);
    size_t nread = 0;
    const struct curl_ws_frame* meta = nullptr;
    const CURLcode rc = curl_ws_recv(static_cast<CURL*>(curl_), buf.data(), buf.size(), &nread, &meta);
    if (rc == CURLE_AGAIN || rc == CURLE_OPERATION_TIMEDOUT) return std::vector<std::uint8_t>{};
    if (rc != CURLE_OK) return std::unexpected(fail("ws-recv", curl_easy_strerror(rc)));
    if (meta && (meta->flags & CURLWS_CLOSE)) return std::unexpected(fail("ws-recv", "CM закрыл сокет"));
    buf.resize(nread);
    return buf;
}

std::expected<void, CmError> SteamCmClient::send_message(steam_cm::EMsg msg,
                                                         const std::vector<std::uint8_t>& body_proto,
                                                         bool with_session_header,
                                                         std::uint32_t routing_appid) {
    ProtobufWriter hdr;
    if (with_session_header) {
        if (steam_id64_ != 0) hdr.add_fixed64(1, steam_id64_);           // steamid
        hdr.add_varint_field(2, static_cast<std::uint64_t>(session_id_));  // client_sessionid
    } else {
        hdr.add_fixed64(1, 0);
        hdr.add_varint_field(2, 0);
    }
    if (routing_appid != 0) hdr.add_varint_field(3, routing_appid);  // routing_appid
    hdr.add_fixed64(10, steam_cm::k_jobid_none);                    // jobid_source
    hdr.add_fixed64(11, steam_cm::k_jobid_none);                    // jobid_target

    const auto& hdr_bytes = hdr.bytes();
    std::vector<std::uint8_t> packet;
    packet.reserve(8 + hdr_bytes.size() + body_proto.size());
    append_u32_le(packet, static_cast<std::uint32_t>(msg) | steam_cm::k_proto_mask);
    append_u32_le(packet, static_cast<std::uint32_t>(hdr_bytes.size()));
    packet.insert(packet.end(), hdr_bytes.begin(), hdr_bytes.end());
    packet.insert(packet.end(), body_proto.begin(), body_proto.end());
    return ws_send(packet);
}

std::expected<void, CmError> SteamCmClient::connect_and_logon(std::string_view refresh_token,
                                                              std::uint64_t steam_id64,
                                                              const Proxy* proxy) {
    if (refresh_token.empty() || steam_id64 == 0) {
        return std::unexpected(fail("logon", "нужны refresh_token и steam_id64"));
    }
    steam_id64_ = steam_id64;
    session_id_ = 0;
    logged_on_ = false;

    auto endpoints = pick_cm_endpoints(proxy);
    if (!endpoints) return std::unexpected(endpoints.error());

    std::vector<std::uint8_t> machine_id(64);
    {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<int> dist(0, 255);
        for (auto& b : machine_id) b = static_cast<std::uint8_t>(dist(gen));
    }

    CmError last = fail("logon", "нет CM");
    for (const auto& endpoint : *endpoints) {
        logged_on_ = false;
        session_id_ = 0;
        if (auto ok = ws_connect(endpoint, proxy); !ok) {
            last = ok.error();
            continue;
        }

        {
            ProtobufWriter hello;
            hello.add_varint_field(1, steam_cm::k_protocol_version);
            // ClientHello: hdr без steamid
            if (auto ok = send_message(steam_cm::EMsg::ClientHello, hello.bytes(), false); !ok) {
                last = ok.error();
                disconnect();
                continue;
            }
        }

        {
            // ClientLogon: в hdr нужен steamid из JWT (как node-steam-user _tempSteamID).
            ProtobufWriter logon;
            logon.add_varint_field(1, steam_cm::k_protocol_version);
            logon.add_varint_field(3, 0);  // cell_id
            logon.add_string(6, "english");
            logon.add_varint_field(7, 16);  // client_os_type Linux
            logon.add_bool(8, true);       // should_remember_password
            logon.add_bytes(30, machine_id);
            logon.add_string(96, "steam-session");  // machine_name
            logon.add_bool(102, true);               // supports_rate_limit_response
            logon.add_varint_field(33, 2);            // chat_mode = new chat
            logon.add_string(108, refresh_token);     // access_token = refresh JWT
            // with_session_header=true → hdr.steamid=steam_id64_, session=0
            if (auto ok = send_message(steam_cm::EMsg::ClientLogon, logon.bytes(), true); !ok) {
                last = ok.error();
                disconnect();
                continue;
            }
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < deadline && !logged_on_) {
            auto frame = ws_recv(std::chrono::milliseconds(2000));
            if (!frame) {
                last = frame.error();
                break;
            }
            if (frame->empty()) continue;
            handle_net_message(*frame);
        }
        if (logged_on_) {
            next_heartbeat_ = std::chrono::steady_clock::now() + std::chrono::seconds(heartbeat_seconds_);
            return {};
        }
        if (!recv_buf_.empty() && recv_buf_.size() < 64) {
            last = fail("logon", std::string(recv_buf_.begin(), recv_buf_.end()));
        } else if (last.message.empty() || last.step == "logon") {
            last = fail("logon", "таймаут/отказ ClientLogOnResponse @ " + endpoint);
        }
        disconnect();
    }
    return std::unexpected(last);
}

std::expected<void, CmError> SteamCmClient::games_played(std::span<const std::uint32_t> app_ids) {
    if (!logged_on_) return std::unexpected(fail("gamesPlayed", "не залогинены в CM"));
    ProtobufWriter body;
    for (const auto app : app_ids) {
        ProtobufWriter game;
        game.add_fixed64(2, app);  // game_id
        body.add_bytes(1, game.bytes());  // games_played (length-delimited message)
    }
    body.add_varint_field(2, 16);  // client_os_type
    return send_message(steam_cm::EMsg::ClientGamesPlayedWithDataBlob, body.bytes(), true);
}

std::expected<SteamCmClient::FreeLicenseResult, CmError> SteamCmClient::request_free_license(
    std::span<const std::uint32_t> app_ids, std::chrono::milliseconds timeout) {
    if (!logged_on_) return std::unexpected(fail("freeLicense", "не залогинены в CM"));
    if (app_ids.empty()) return std::unexpected(fail("freeLicense", "пустой app_ids"));

    ProtobufWriter body;
    for (const auto app : app_ids) body.add_varint_field(1, app);  // repeated app_ids = 1

    free_license_pending_ = true;
    free_license_result_ = {};
    if (auto ok = send_message(steam_cm::EMsg::ClientRequestFreeLicense, body.bytes(), true); !ok) {
        free_license_pending_ = false;
        return std::unexpected(ok.error());
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (free_license_pending_ && std::chrono::steady_clock::now() < deadline) {
        auto polled = poll(std::chrono::milliseconds(500));
        if (!polled) {
            free_license_pending_ = false;
            return std::unexpected(polled.error());
        }
    }
    if (free_license_pending_) {
        free_license_pending_ = false;
        return std::unexpected(fail("freeLicense", "таймаут ответа"));
    }
    return free_license_result_;
}

std::expected<void, CmError> SteamCmClient::send_to_gc(std::uint32_t app_id, std::uint32_t msg_type, bool is_protobuf,
                                                       std::span<const std::uint8_t> payload) {
    if (!logged_on_) return std::unexpected(fail("sendToGC", "не залогинены в CM"));

    std::uint32_t wire_type = msg_type;
    std::vector<std::uint8_t> gc_payload;
    if (is_protobuf) {
        wire_type = msg_type | steam_cm::k_proto_mask;
        ProtobufWriter gc_hdr;
        gc_hdr.add_fixed64(10, steam_cm::k_jobid_none);  // jobid_source
        gc_hdr.add_fixed64(11, steam_cm::k_jobid_none);  // jobid_target
        const auto& h = gc_hdr.bytes();
        append_u32_le(gc_payload, wire_type);
        append_u32_le(gc_payload, static_cast<std::uint32_t>(h.size()));
        gc_payload.insert(gc_payload.end(), h.begin(), h.end());
        gc_payload.insert(gc_payload.end(), payload.begin(), payload.end());
    } else {
        // Non-protobuf GC header: ver(u16)=1, targetJob(u64)=NONE, sourceJob(u64)=NONE
        append_u32_le(gc_payload, 0);  // placeholder — real layout starts with u16; rebuild:
        gc_payload.clear();
        gc_payload.push_back(1);
        gc_payload.push_back(0);  // header version = 1
        append_u64_le(gc_payload, steam_cm::k_jobid_none);
        append_u64_le(gc_payload, steam_cm::k_jobid_none);
        gc_payload.insert(gc_payload.end(), payload.begin(), payload.end());
        // msgtype без proto mask кладётся в CMsgGCClient.msgtype; payload уже с 18-byte header
        wire_type = msg_type;
        // Для non-proto path: CMsgGCClient.msgtype = msg_type, payload = 18-byte hdr + body
        // Пересобираем: gc_payload уже hdr+body. OK.
        (void)wire_type;
    }

    // CMsgGCClient
    ProtobufWriter gc_client;
    gc_client.add_varint_field(1, app_id);
    gc_client.add_varint_field(2, is_protobuf ? (msg_type | steam_cm::k_proto_mask) : msg_type);
    gc_client.add_bytes(3, gc_payload);

    return send_message(steam_cm::EMsg::ClientToGC, gc_client.bytes(), true, app_id);
}

void SteamCmClient::maybe_heartbeat() {
    if (!logged_on_) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < next_heartbeat_) return;
    ProtobufWriter hb;
    (void)send_message(steam_cm::EMsg::ClientHeartBeat, hb.bytes(), true);
    next_heartbeat_ = now + std::chrono::seconds(heartbeat_seconds_);
}

std::expected<void, CmError> SteamCmClient::poll(std::chrono::milliseconds timeout) {
    maybe_heartbeat();
    auto frame = ws_recv(timeout);
    if (!frame) return std::unexpected(frame.error());
    if (!frame->empty()) handle_net_message(*frame);
    return {};
}

void SteamCmClient::handle_multi(std::span<const std::uint8_t> body) {
    ProtobufReader reader(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
    std::uint32_t size_unzipped = 0;
    std::vector<std::uint8_t> message_body;
    std::uint32_t field = 0, wire = 0;
    while (reader.next(field, wire)) {
        if (field == 1 && wire == 0) {
            std::uint64_t v = 0;
            if (!reader.read_varint(v)) break;
            size_unzipped = static_cast<std::uint32_t>(v);
        } else if (field == 2 && wire == 2) {
            if (!reader.read_bytes(message_body)) break;
        } else if (!reader.skip(wire)) {
            break;
        }
    }
    auto payload = gunzip_or_copy(message_body, size_unzipped);
    std::size_t off = 0;
    while (off + 4 <= payload.size()) {
        const auto sub = read_u32_le(payload.data() + off);
        off += 4;
        if (off + sub > payload.size()) break;
        handle_net_message(std::span<const std::uint8_t>(payload.data() + off, sub));
        off += sub;
    }
}

void SteamCmClient::handle_net_message(std::span<const std::uint8_t> buffer) {
    if (buffer.size() < 8) return;
    const std::uint32_t raw_msg = read_u32_le(buffer.data());
    const bool is_proto = (raw_msg & steam_cm::k_proto_mask) != 0;
    const auto msg = static_cast<steam_cm::EMsg>(raw_msg & ~steam_cm::k_proto_mask);

    std::span<const std::uint8_t> body;
    if (is_proto) {
        const std::uint32_t hdr_len = read_u32_le(buffer.data() + 4);
        if (buffer.size() < 8u + hdr_len) return;
        // session id from header (field 2) — optional parse
        ProtobufReader hdr(std::string_view(reinterpret_cast<const char*>(buffer.data() + 8), hdr_len));
        std::uint32_t field = 0, wire = 0;
        while (hdr.next(field, wire)) {
            if (field == 2 && wire == 0) {
                std::uint64_t v = 0;
                if (hdr.read_varint(v)) session_id_ = static_cast<int>(v);
            } else if (!hdr.skip(wire)) {
                break;
            }
        }
        body = buffer.subspan(8 + hdr_len);
    } else {
        // extended header — skip minimal parse; body after fixed layout (~36+)
        if (buffer.size() < 36) return;
        body = buffer.subspan(36);  // approximate; rare for our path
    }

    if (msg == steam_cm::EMsg::Multi) {
        handle_multi(body);
        return;
    }

    if (msg == steam_cm::EMsg::ClientLogOnResponse) {
        ProtobufReader r(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
        std::uint32_t field = 0, wire = 0;
        std::int32_t eresult = 2;
        while (r.next(field, wire)) {
            if (field == 1 && wire == 0) {
                std::uint64_t v = 0;
                if (r.read_varint(v)) eresult = static_cast<std::int32_t>(v);
            } else if (field == 3 && wire == 0) {
                std::uint64_t v = 0;
                if (r.read_varint(v)) heartbeat_seconds_ = static_cast<int>(v > 0 ? v : 10);
            } else if (!r.skip(wire)) {
                break;
            }
        }
        logged_on_ = (eresult == 1);  // OK
        if (!logged_on_) {
            // Сохраним код в recv_buf_ как текстовый маркер для диагностики (коротко).
            const std::string mark = "eresult=" + std::to_string(eresult);
            recv_buf_.assign(mark.begin(), mark.end());
        }
        return;
    }

    if (msg == steam_cm::EMsg::ClientRequestFreeLicenseResponse) {
        FreeLicenseResult out;
        ProtobufReader r(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
        std::uint32_t field = 0, wire = 0;
        while (r.next(field, wire)) {
            if (field == 1 && wire == 0) {
                std::uint64_t v = 0;
                if (r.read_varint(v)) out.eresult = static_cast<int>(v);
            } else if (field == 2 && wire == 0) {
                std::uint64_t v = 0;
                if (r.read_varint(v)) out.granted_app_ids.push_back(static_cast<std::uint32_t>(v));
            } else if (field == 3 && wire == 0) {
                std::uint64_t v = 0;
                if (r.read_varint(v)) out.granted_package_ids.push_back(static_cast<std::uint32_t>(v));
            } else if (!r.skip(wire)) {
                break;
            }
        }
        free_license_result_ = std::move(out);
        free_license_pending_ = false;
        return;
    }

    if (msg == steam_cm::EMsg::ClientFromGC && gc_handler_) {
        ProtobufReader r(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
        std::uint32_t app_id = 0;
        std::uint32_t msg_type = 0;
        std::vector<std::uint8_t> payload;
        std::uint32_t field = 0, wire = 0;
        while (r.next(field, wire)) {
            if (field == 1 && wire == 0) {
                std::uint64_t v = 0;
                if (r.read_varint(v)) app_id = static_cast<std::uint32_t>(v);
            } else if (field == 2 && wire == 0) {
                std::uint64_t v = 0;
                if (r.read_varint(v)) msg_type = static_cast<std::uint32_t>(v);
            } else if (field == 3 && wire == 2) {
                if (!r.read_bytes(payload)) break;
            } else if (!r.skip(wire)) {
                break;
            }
        }
        // Strip GC protobuf/non-proto header from payload (как node-steam-user).
        std::vector<std::uint8_t> inner;
        const std::uint32_t bare_type = msg_type & ~steam_cm::k_proto_mask;
        if ((msg_type & steam_cm::k_proto_mask) && payload.size() >= 8) {
            const std::uint32_t hdr_len = read_u32_le(payload.data() + 4);
            if (payload.size() >= 8u + hdr_len) {
                inner.assign(payload.begin() + 8 + hdr_len, payload.end());
            }
        } else if (payload.size() >= 18) {
            inner.assign(payload.begin() + 18, payload.end());
        } else {
            inner = payload;
        }
        gc_handler_(app_id, bare_type, std::move(inner));
        return;
    }
}
