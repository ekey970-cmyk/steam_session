#pragma once

#include <cstdint>

namespace steam_cm {

inline constexpr std::uint32_t k_proto_mask = 0x80000000u;
inline constexpr std::uint64_t k_jobid_none = 0xFFFFFFFFFFFFFFFFull;
inline constexpr std::uint32_t k_protocol_version = 65580;

// Подмножество EMsg, нужное для CM logon + GC + free license / idle.
enum class EMsg : std::uint32_t {
    Multi = 1,
    ClientHeartBeat = 703,
    ClientGamesPlayedWithDataBlob = 5410,
    ClientRequestFreeLicense = 5430,
    ClientRequestFreeLicenseResponse = 5431,
    ClientToGC = 5452,
    ClientFromGC = 5453,
    ClientLogon = 5514,
    ClientLogOnResponse = 751,
    ClientLogOff = 5515,
    ClientLoggedOff = 5516,
    ClientItemAnnouncements = 5575,
    ClientHello = 9805,
};

}  // namespace steam_cm
