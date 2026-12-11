#include "tf2/team_fortress2.h"

#include "auth/protobuf.h"

#include <cstring>

namespace {

void append_u16_le(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
}

void append_u64_le(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void append_i16_le(std::vector<std::uint8_t>& out, std::int16_t v) {
    append_u16_le(out, static_cast<std::uint16_t>(v));
}

Tf2EconItem parse_econ_item(std::span<const std::uint8_t> bytes) {
    Tf2EconItem item;
    ProtobufReader r(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    std::uint32_t field = 0, wire = 0;
    while (r.next(field, wire)) {
        if (field == 1 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.id = v;
        } else if (field == 2 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.account_id = static_cast<std::uint32_t>(v);
        } else if (field == 3 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.inventory = static_cast<std::uint32_t>(v);
        } else if (field == 4 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.def_index = static_cast<std::uint32_t>(v);
        } else if (field == 5 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.quantity = static_cast<std::uint32_t>(v);
        } else if (field == 6 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.level = static_cast<std::uint32_t>(v);
        } else if (field == 7 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.quality = static_cast<std::uint32_t>(v);
        } else if (field == 8 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.flags = static_cast<std::uint32_t>(v);
        } else if (field == 9 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) item.origin = static_cast<std::uint32_t>(v);
        } else if (field == 10 && wire == 2) {
            if (!r.read_string(item.custom_name)) break;
        } else if (!r.skip(wire)) {
            break;
        }
    }
    const bool is_new = ((item.inventory >> 30) & 1u) != 0;
    item.position = is_new ? 0 : (item.inventory & 0xFFFFu);
    return item;
}

struct SoSingle {
    int type_id = 0;
    std::vector<std::uint8_t> object_data;
};

SoSingle parse_so_single(std::span<const std::uint8_t> body) {
    SoSingle out;
    ProtobufReader r(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
    std::uint32_t field = 0, wire = 0;
    while (r.next(field, wire)) {
        if (field == 2 && wire == 0) {
            std::uint64_t v = 0;
            if (r.read_varint(v)) out.type_id = static_cast<int>(v);
        } else if (field == 3 && wire == 2) {
            if (!r.read_bytes(out.object_data)) break;
        } else if (!r.skip(wire)) {
            break;
        }
    }
    return out;
}

}  // namespace

TeamFortress2::TeamFortress2(SteamCmClient& cm) : cm_(cm) {
    cm_.set_gc_handler([this](std::uint32_t app_id, std::uint32_t msg_type, std::vector<std::uint8_t> payload) {
        on_gc_message(app_id, msg_type, std::move(payload));
    });
}

const std::vector<Tf2EconItem>& TeamFortress2::backpack() const {
    static const std::vector<Tf2EconItem> empty;
    return backpack_ ? *backpack_ : empty;
}

void TeamFortress2::debug(std::string_view msg) {
    if (on_debug_) on_debug_(msg);
}

bool TeamFortress2::send_proto(std::uint32_t msg_type, const std::vector<std::uint8_t>& body) {
    return static_cast<bool>(cm_.send_to_gc(tf2_lang::k_app_id, msg_type, true, body));
}

bool TeamFortress2::send_raw(std::uint32_t msg_type, std::span<const std::uint8_t> body) {
    return static_cast<bool>(cm_.send_to_gc(tf2_lang::k_app_id, msg_type, false, body));
}

std::expected<void, CmError> TeamFortress2::start() {
    const std::uint32_t apps[] = {tf2_lang::k_app_id};
    if (auto ok = cm_.games_played(apps); !ok) return ok;
    in_tf2_ = true;
    have_gc_session_ = false;
    backpack_.reset();
    hello_armed_ = true;
    next_hello_ = std::chrono::steady_clock::now();
    maybe_send_hello();
    return {};
}

void TeamFortress2::stop() {
    hello_armed_ = false;
    in_tf2_ = false;
    have_gc_session_ = false;
    if (cm_.connected()) {
        (void)cm_.games_played(std::span<const std::uint32_t>{});
    }
}

void TeamFortress2::maybe_send_hello() {
    if (!hello_armed_ || !in_tf2_ || have_gc_session_) return;
    const auto now = std::chrono::steady_clock::now();
    if (now < next_hello_) return;
    debug("ClientHello → TF2 GC");
    ProtobufWriter hello;  // CMsgClientHello — пустое/version опционален
    hello.add_varint_field(1, 0);  // version
    (void)send_proto(tf2_lang::ClientHello, hello.bytes());
    next_hello_ = now + std::chrono::seconds(5);
}

std::expected<void, CmError> TeamFortress2::poll(std::chrono::milliseconds timeout) {
    maybe_send_hello();
    return cm_.poll(timeout);
}

std::expected<void, CmError> TeamFortress2::wait_ready(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (have_gc_session_ && backpack_) return {};
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        const auto slice = left.count() < 1000 ? left : std::chrono::milliseconds(1000);
        if (auto ok = poll(slice); !ok) return ok;
    }
    if (!have_gc_session_) return std::unexpected(CmError{"tf2", "таймаут ClientWelcome"});
    if (!backpack_) return std::unexpected(CmError{"tf2", "таймаут SO backpack"});
    return {};
}

void TeamFortress2::open_crate(std::uint64_t key_id, std::uint64_t crate_id) {
    std::vector<std::uint8_t> buf;
    buf.reserve(16);
    append_u64_le(buf, key_id);
    append_u64_le(buf, crate_id);
    debug("UnlockCrate");
    (void)send_raw(tf2_lang::UnlockCrate, buf);
}

void TeamFortress2::delete_item(std::uint64_t item_id) {
    std::vector<std::uint8_t> buf;
    append_u64_le(buf, item_id);
    (void)send_raw(tf2_lang::Delete, buf);
}

void TeamFortress2::use_item(std::uint64_t item_id) {
    ProtobufWriter body;
    body.add_varint_field(1, item_id);  // CMsgUseItem.item_id
    (void)send_proto(tf2_lang::UseItemRequest, body.bytes());
}

void TeamFortress2::craft(std::span<const std::uint64_t> item_ids, std::int16_t recipe) {
    std::vector<std::uint8_t> buf;
    buf.reserve(4 + item_ids.size() * 8);
    append_i16_le(buf, recipe);
    append_u16_le(buf, static_cast<std::uint16_t>(item_ids.size()));
    for (const auto id : item_ids) append_u64_le(buf, id);
    (void)send_raw(tf2_lang::Craft, buf);
}

void TeamFortress2::on_gc_message(std::uint32_t app_id, std::uint32_t msg_type, std::vector<std::uint8_t> payload) {
    if (app_id != tf2_lang::k_app_id) return;
    switch (msg_type) {
        case tf2_lang::ClientWelcome: {
            have_gc_session_ = true;
            hello_armed_ = false;
            std::uint32_t version = 0;
            ProtobufReader r(std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()));
            std::uint32_t field = 0, wire = 0;
            while (r.next(field, wire)) {
                if (field == 1 && wire == 0) {
                    std::uint64_t v = 0;
                    if (r.read_varint(v)) version = static_cast<std::uint32_t>(v);
                } else if (!r.skip(wire)) {
                    break;
                }
            }
            debug("connectedToGC");
            if (on_connected_) on_connected_(version);
            break;
        }
        case tf2_lang::ClientGoodbye:
            have_gc_session_ = false;
            if (in_tf2_) {
                hello_armed_ = true;
                next_hello_ = std::chrono::steady_clock::now();
            }
            debug("disconnectedFromGC");
            break;
        case tf2_lang::SO_CacheSubscriptionCheck:
            handle_so_subscription_check(payload);
            break;
        case tf2_lang::SO_CacheSubscribed:
            handle_so_subscribed(payload);
            break;
        case tf2_lang::SO_Create:
            handle_so_create(payload);
            break;
        case tf2_lang::SO_Destroy:
            handle_so_destroy(payload);
            break;
        case tf2_lang::SO_Update:
            handle_so_update(payload);
            break;
        case tf2_lang::SO_UpdateMultiple:
            handle_so_update_multiple(payload);
            break;
        default:
            break;
    }
}

void TeamFortress2::handle_so_subscription_check(std::span<const std::uint8_t> /*body*/) {
    debug("SO_CacheSubscriptionRefresh");
    ProtobufWriter refresh;
    refresh.add_fixed64(1, cm_.steam_id64());  // owner
    (void)send_proto(tf2_lang::SO_CacheSubscriptionRefresh, refresh.bytes());
}

void TeamFortress2::handle_so_subscribed(std::span<const std::uint8_t> body) {
    // CMsgSOCacheSubscribed.objects = repeated SubscribedType { type_id=1, object_data=2 }
    ProtobufReader r(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
    std::uint32_t field = 0, wire = 0;
    while (r.next(field, wire)) {
        if (field == 2 && wire == 2) {
            std::vector<std::uint8_t> nested;
            if (!r.read_bytes(nested)) break;
            int type_id = 0;
            std::vector<std::vector<std::uint8_t>> objects;
            ProtobufReader nr(std::string_view(reinterpret_cast<const char*>(nested.data()), nested.size()));
            std::uint32_t nf = 0, nw = 0;
            while (nr.next(nf, nw)) {
                if (nf == 1 && nw == 0) {
                    std::uint64_t v = 0;
                    if (nr.read_varint(v)) type_id = static_cast<int>(v);
                } else if (nf == 2 && nw == 2) {
                    std::vector<std::uint8_t> obj;
                    if (!nr.read_bytes(obj)) break;
                    objects.push_back(std::move(obj));
                } else if (!nr.skip(nw)) {
                    break;
                }
            }
            if (type_id == tf2_lang::k_so_type_item) {
                std::vector<Tf2EconItem> items;
                items.reserve(objects.size());
                for (const auto& obj : objects) items.push_back(parse_econ_item(obj));
                backpack_ = std::move(items);
                debug("backpackLoaded");
                if (on_backpack_loaded_) on_backpack_loaded_();
            } else if (type_id == tf2_lang::k_so_type_account) {
                debug("accountLoaded");
            }
        } else if (!r.skip(wire)) {
            break;
        }
    }
}

void TeamFortress2::handle_so_create(std::span<const std::uint8_t> body) {
    const auto so = parse_so_single(body);
    if (so.type_id != tf2_lang::k_so_type_item || !backpack_) return;
    auto item = parse_econ_item(so.object_data);
    item.position = item.inventory & 0xFFFFu;
    backpack_->push_back(item);
    debug("itemAcquired");
    if (on_item_acquired_) on_item_acquired_(item);
}

void TeamFortress2::handle_so_destroy(std::span<const std::uint8_t> body) {
    const auto so = parse_so_single(body);
    if (so.type_id != tf2_lang::k_so_type_item || !backpack_) return;
    const auto item = parse_econ_item(so.object_data);
    for (auto it = backpack_->begin(); it != backpack_->end(); ++it) {
        if (it->id == item.id) {
            const Tf2EconItem removed = *it;
            backpack_->erase(it);
            if (on_item_removed_) on_item_removed_(removed);
            return;
        }
    }
}

void TeamFortress2::handle_so_update(std::span<const std::uint8_t> body) {
    const auto so = parse_so_single(body);
    apply_so_update(so.type_id, so.object_data);
}

void TeamFortress2::handle_so_update_multiple(std::span<const std::uint8_t> body) {
    // CMsgSOMultipleObjects.objects = repeated SingleObject { type_id=1, object_data=2 }
    ProtobufReader r(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()));
    std::uint32_t field = 0, wire = 0;
    while (r.next(field, wire)) {
        if (field == 2 && wire == 2) {
            std::vector<std::uint8_t> nested;
            if (!r.read_bytes(nested)) break;
            int type_id = 0;
            std::vector<std::uint8_t> object_data;
            ProtobufReader nr(std::string_view(reinterpret_cast<const char*>(nested.data()), nested.size()));
            std::uint32_t nf = 0, nw = 0;
            while (nr.next(nf, nw)) {
                if (nf == 1 && nw == 0) {
                    std::uint64_t v = 0;
                    if (nr.read_varint(v)) type_id = static_cast<int>(v);
                } else if (nf == 2 && nw == 2) {
                    if (!nr.read_bytes(object_data)) break;
                } else if (!nr.skip(nw)) {
                    break;
                }
            }
            apply_so_update(type_id, object_data);
        } else if (!r.skip(wire)) {
            break;
        }
    }
}

void TeamFortress2::apply_so_update(int type_id, std::span<const std::uint8_t> object_data) {
    if (type_id != tf2_lang::k_so_type_item || !backpack_) return;
    auto item = parse_econ_item(object_data);
    item.position = item.inventory & 0xFFFFu;
    for (auto& existing : *backpack_) {
        if (existing.id == item.id) {
            const Tf2EconItem old = existing;
            existing = item;
            if (on_item_changed_) on_item_changed_(old, item);
            return;
        }
    }
}

std::expected<Tf2Session, CmError> Tf2Session::connect(std::string_view refresh_token, std::uint64_t steam_id64,
                                                       const Proxy* proxy) {
    Tf2Session session;
    session.cm_ = std::make_unique<SteamCmClient>();
    if (auto ok = session.cm_->connect_and_logon(refresh_token, steam_id64, proxy); !ok) {
        return std::unexpected(ok.error());
    }
    session.tf2_ = std::make_unique<TeamFortress2>(*session.cm_);
    if (auto ok = session.tf2_->start(); !ok) return std::unexpected(ok.error());
    if (auto ok = session.tf2_->wait_ready(std::chrono::seconds(45)); !ok) return std::unexpected(ok.error());
    return session;
}
