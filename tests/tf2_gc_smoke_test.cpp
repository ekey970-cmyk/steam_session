#include "steam/cm_types.h"
#include "tf2/language.h"
#include "tf2/team_fortress2.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <string>

// Компиляционный smoke: типы/API порта node-tf2. Живой CM — только с refresh_token.
int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    std::printf("tf2_lang::k_app_id=%u ClientHello=%u SO_Create=%u PROTO_MASK=0x%x protocol=%u\n",
                tf2_lang::k_app_id, tf2_lang::ClientHello, tf2_lang::SO_Create, steam_cm::k_proto_mask,
                steam_cm::k_protocol_version);

    const char* refresh = std::getenv("STEAM_REFRESH_TOKEN");
    const char* sid = std::getenv("STEAM_ID64");
    if (!refresh || !sid) {
        std::printf("ok (no STEAM_REFRESH_TOKEN/STEAM_ID64 — skip live CM)\n");
        return 0;
    }

    std::uint64_t steam_id64 = 0;
    try {
        steam_id64 = std::stoull(sid);
    } catch (...) {
        std::fprintf(stderr, "bad STEAM_ID64\n");
        return 1;
    }

    auto session = Tf2Session::connect(refresh, steam_id64, nullptr);
    if (!session) {
        std::fprintf(stderr, "connect failed: %s: %s\n", session.error().step.c_str(),
                     session.error().message.c_str());
        return 2;
    }
    std::printf("GC ready, backpack=%zu\n", session->tf2().backpack().size());
    session->tf2().set_on_item_acquired([](const Tf2EconItem& item) {
        std::printf("itemAcquired id=%llu def=%u\n", static_cast<unsigned long long>(item.id), item.def_index);
    });
    for (int i = 0; i < 5; ++i) {
        if (auto ok = session->tf2().poll(std::chrono::milliseconds(1000)); !ok) {
            std::fprintf(stderr, "poll: %s: %s\n", ok.error().step.c_str(), ok.error().message.c_str());
            return 3;
        }
    }
    std::printf("ok\n");
    return 0;
}
