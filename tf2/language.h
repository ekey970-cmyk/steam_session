#pragma once

#include <cstdint>

/// Message IDs как в DoctorMcKay/node-tf2 language.js (TF2 GC).
namespace tf2_lang {

inline constexpr std::uint32_t SO_Create = 21;
inline constexpr std::uint32_t SO_Update = 22;
inline constexpr std::uint32_t SO_Destroy = 23;
inline constexpr std::uint32_t SO_CacheSubscribed = 24;
inline constexpr std::uint32_t SO_CacheUnsubscribed = 25;
inline constexpr std::uint32_t SO_UpdateMultiple = 26;
inline constexpr std::uint32_t SO_CacheSubscriptionCheck = 27;
inline constexpr std::uint32_t SO_CacheSubscriptionRefresh = 28;

inline constexpr std::uint32_t Craft = 1002;
inline constexpr std::uint32_t CraftResponse = 1003;
inline constexpr std::uint32_t Delete = 1004;
inline constexpr std::uint32_t UnlockCrate = 1007;
inline constexpr std::uint32_t UseItemRequest = 1025;
inline constexpr std::uint32_t UpdateItemSchema = 1049;

inline constexpr std::uint32_t ClientWelcome = 4004;
inline constexpr std::uint32_t ClientHello = 4006;
inline constexpr std::uint32_t ClientGoodbye = 4008;

inline constexpr std::uint32_t k_app_id = 440;
inline constexpr int k_so_type_item = 1;
inline constexpr int k_so_type_account = 7;

}  // namespace tf2_lang
