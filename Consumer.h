#pragma once
#include <thread>
#include "SessionManager.h"
#include "MPMCQueue.h"
#include "Protocol.h" 
#include "Database.h"
#include "Ranking.h"
#include <random>

// Each shard only keeps the trade state of its own sessions.
// The partner's state lives in the partner's shard and changes only via ShardMsg.
//   Requested : I sent a request, waiting for the partner
//   Invited   : the partner sent me a request
//   Trading   : both sides connected
enum class TradePhase : uint8_t { None, Requested, Invited, Trading };

// The trade room (both offers) lives only in the lower sid's shard (= home).
//   home = std::min(me, partnerSid)  -> both sides can compute it, no flag needed
// The guest forwards its /t item|gold|ok to home via MsgType::TradeOp.
struct TradeState {
    TradePhase  phase = TradePhase::None;
    uint64_t    partnerSid = 0;
    std::string partnerName;            // kept so messages still work after partner disconnects

    // home (lower sid) only
    TradeOffer  mine;
    TradeOffer  partner;
};

class Consumer
{
public:
    void Start(MPMCQueue<ShardMsg>* queue, SessionManager* sessions,
        Database* db, Ranking* ranking);
    void Stop();

private:
    void Loop();
    void Handle(ShardMsg& pkt);

    void HandleNick(uint64_t sessionId, std::istringstream& iss);
    void HandleWhisper(uint64_t senderId, std::istringstream& iss);

    void HandleFriend(uint64_t senderId, std::istringstream& iss);
    void HandleFriendAdd(uint64_t senderId, std::istringstream& iss);
    void HandleFriendAccept(uint64_t senderId, std::istringstream& iss);
    void HandleFriendReject(uint64_t senderId, std::istringstream& iss);
    void HandleFriendBlock(uint64_t senderId, std::istringstream& iss);
    void HandleFriendList(uint64_t senderId, std::istringstream& iss);
    void HandleFriendBroadcast(uint64_t senderId, const std::string& msg);

    void HandleInventory(uint64_t senderId, std::istringstream& iss);
    void ShowInventory(uint64_t senderId);
    void HandleEnhance(uint64_t senderId, std::istringstream& iss);

    void HandleTrade(uint64_t senderId, std::istringstream& iss);
    void HandleTradeCancel(uint64_t senderId);

    void HandleMail(uint64_t senderId, std::istringstream& iss);

    void HandleMailSend(uint64_t senderId, std::istringstream& iss);
    void HandleMailList(uint64_t senderId);
    void HandleMailGet(uint64_t senderId, std::istringstream& iss);

    void HandleRanking(uint64_t senderId, std::istringstream& iss);
    void ShowRanker(uint64_t senderId);
    void ShowMyRank(uint64_t senderId);

    void SendPacket(uint64_t sessionId, const Packet& pkt);
    void SendError(uint64_t sessionId, const std::string& msg);

    void RewardChat(uint64_t sessionId);

    void HandleInternal(ShardMsg& msg);

    TradeState* FindTrade(uint64_t sid);
    void PostTrade(MsgType type, uint64_t toSid, uint64_t fromSid);
    void EndTrade(uint64_t sid, const std::string& reason);

    // ---- trade room (phase == Trading) ----
    // /t item <id> | /t gold <n> | /t reset | /t ok  while Trading.
    // home  -> ApplyTradeOp directly
    // guest -> PostTradeText(TradeOp, partnerSid, senderId, text)
    void HandleTradeRoom(uint64_t senderId, std::istringstream& iss);

    // Runs on the home shard only. actorSid == homeSid -> room.mine, else -> room.partner.
    // Any item/gold change resets both ok flags. Both ok -> ExecuteTrade.
    void ApplyTradeOp(uint64_t homeSid, uint64_t actorSid, std::istringstream& iss);

    // Send the current offers of both sides to both users.
    void ShowTradeRoom(uint64_t homeSid, const TradeState& room);

    // DB transaction + ranking update + result to both.
    // Success: erase home state, PostTrade(TradeDone) so the guest shard clears its state.
    // Failure: keep the room, reset both ok flags.
    void ExecuteTrade(uint64_t homeSid, TradeState& room);

    // PostTrade + text payload in msg.pkt (TradeOp).
    void PostTradeText(MsgType type, uint64_t toSid, uint64_t fromSid, const std::string& text);

    Ranking* ranking_ = nullptr;
    Database* db_ = nullptr;
    MPMCQueue<ShardMsg>* queue_ = nullptr;
    SessionManager* session_manager_ = nullptr;
    std::thread thread_;
    std::unordered_map<uint64_t, TradeState> trades_;
};