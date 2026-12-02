#pragma once
#include <string>
#include <cstdint>
#include <vector>
#include <optional>
#include <pqxx/pqxx>
#include "Types.h"

struct Item {
    uint64_t itemId;
    int enhanceLevel;
    int power;
};

struct EnhanceResult
{
    enum class Status { Success, Failed, NotOwned, NoGold };

    Status   status;
    int      enhanceLevel;
    int      power;
    uint64_t gold;
    uint64_t  totalPower;
};

struct TradeResult
{
    enum class Status { Success, NoGold, NotOwned };

    Status   status;
    uint64_t failUserId = 0;    // who caused NoGold/NotOwned (0 on Success)
    uint64_t totalPowerA = 0;   // for ranking update
    uint64_t totalPowerB = 0;
};

struct FriendList {
    std::vector<std::string> blocked;
    std::vector<std::string> pending;
    std::vector<std::string> friends;
};

class Database
{
public:

    explicit Database(const std::string& connString);
    bool Ping();               
    bool AddFriend(uint64_t userId, const std::string& friendName);
    uint64_t AcceptFriend(uint64_t userId, const std::string& friendName);
    bool RejectFriend(uint64_t userId, const std::string& friendName);
    uint64_t BlockFriend(uint64_t userId, const std::string& friendName);
    FriendList GetFriendList(uint64_t userId);
    std::vector<uint64_t> GetFriendIds(uint64_t userId);
    uint64_t LoginOrRegister(const std::string& name);

    uint64_t GetGold(uint64_t userId);
    uint64_t AddGold(uint64_t userId, uint64_t amount);
    DropResult DropItem(uint64_t userId);
    std::vector<Item> GetItems(uint64_t userId);
    std::optional<Item> GetItem(uint64_t userId, uint64_t itemId);
    EnhanceResult EnhanceItem(uint64_t userId, uint64_t itemId,
        uint64_t cost, bool success, double mult);

    // One transaction: swap gold + item ownership between A and B, recompute power.
    // Fails as a whole (rollback) if either side lacks gold or no longer owns an item.
    TradeResult ExecuteTrade(uint64_t userA, const TradeOffer& a,
        uint64_t userB, const TradeOffer& b);

    std::vector<RankEntry> GetAllPower();

private:
    pqxx::connection conn_;
};
