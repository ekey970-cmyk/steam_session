#pragma once

#include <cstdint>
#include <string>
#include <vector>

/// CSOEconItem (type_id=1 в SO cache) — как в node-tf2 backpack.
struct Tf2EconItem {
    std::uint64_t id = 0;
    std::uint32_t account_id = 0;
    std::uint32_t inventory = 0;
    std::uint32_t def_index = 0;
    std::uint32_t quantity = 1;
    std::uint32_t level = 0;
    std::uint32_t quality = 0;
    std::uint32_t flags = 0;
    std::uint32_t origin = 0;
    std::string custom_name;
    std::uint32_t position = 0;  ///< inventory & 0xFFFF (или 0 если «новый»).
};
