#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

/// Предмет инвентаря, достаточный для трейда / выставления на маркет (без цены).
struct InventoryItem {
    std::string asset_id;
    std::string class_id;
    std::string instance_id = "0";
    std::uint32_t app_id = 0;
    std::string context_id;  ///< Обычно "2"; у CS2 trade-protected — "16".
    std::uint64_t amount = 1;
    std::string name;
    std::string market_hash_name;
    std::string type;
    std::string icon_url;
    bool tradable = false;
    bool marketable = false;
    bool commodity = false;
    bool trade_protected = false;
    std::int64_t trade_lock_until = 0;  ///< Unix-секунды конца холда; 0 — нет.
    std::unordered_map<std::string, std::string> tags;  ///< category → имя тега.
};

struct InventorySnapshot {
    std::uint32_t app_id = 730;
    std::string context_id = "2";
    std::string region;           ///< ISO страны кошелька/store (UA, US, …). Пусто, если неизвестен.
    std::int64_t fetched_at = 0;  ///< Unix-секунды съёмки.
    std::vector<InventoryItem> items;
};

struct InventoryQuery {
    std::uint32_t app_id = 730;
    std::string context_id = "2";
    std::string language = "english";
    int count = 2000;
    bool include_trade_protected = true;  ///< Для CS2 730/2 также тянет context 16.
};
