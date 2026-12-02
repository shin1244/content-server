#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct RankEntry
{
    uint64_t userId;
    uint64_t totalPower;
    std::string name;
};

struct DropResult { uint64_t itemId; uint64_t totalPower; };

// One side of a trade: what this user puts on the table.
// Shared by Consumer (trade room) and Database (ExecuteTrade).
struct TradeOffer
{
    std::vector<uint64_t> items;    // item_id list
    uint64_t gold = 0;
    bool     ok = false;            // /t ok pressed. Reset on any offer change
};
