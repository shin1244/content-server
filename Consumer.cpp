#include "Consumer.h"
#include <iostream>
#include <optional>
#include <algorithm>

void Consumer::Start(MPMCQueue<ShardMsg>* queue, SessionManager* sessions,
    Database* db, Ranking* ranking)
{
    queue_ = queue;
    session_manager_ = sessions;
    db_ = db;
    ranking_ = ranking;

    thread_ = std::thread([this] { Loop(); });
}

void Consumer::Stop()
{
    if (queue_) queue_->Stop();
    if (thread_.joinable()) thread_.join();
}

void Consumer::Loop()
{
    ShardMsg msg;
    while (queue_->Pop(msg))
    {
        try {
            Handle(msg);
        }
        catch (const std::exception& e) {
            std::cerr << "[Consumer] unhandled: " << e.what() << "\n";
        }
    }
}

void Consumer::Handle(ShardMsg& msg)
{
    if (msg.type != MsgType::Client) { HandleInternal(msg); return; }
    Packet& pkt = msg.pkt;
    const uint64_t sessionId = msg.sessionId;
    const int len = pkt.header.size;
    std::string text(pkt.message, len - HEADER_SIZE);

    if (text.empty() || text[0] != '/')
    {
        // 이름 없으면 무시
        if (!session_manager_->IsNamed(sessionId)) { SendError(sessionId, "name plz."); return; }
        

        // 거래 중이면 상대에게만 보냄
        // (Requested는 상대가 아직 수락 안 한 상태라 제외. 바쁜 상대에게 채팅이 새는 걸 막음)
        TradeState* trade = FindTrade(sessionId);
        if (trade && trade->phase == TradePhase::Trading)
        {
            Packet out = MakePacket(static_cast<unsigned short>(sessionId), "[trade] " + text);
            session_manager_->SendTo(trade->partnerSid, reinterpret_cast<const char*>(&out), out.header.size);
            SendPacket(sessionId, out);
            return;
        }

        session_manager_->Broadcast(reinterpret_cast<char*>(&pkt), len);

        RewardChat(sessionId);   // 골드 지급 + 아이템 드랍
        return;
    }

    std::istringstream iss(text);
    std::string cmd;
    iss >> cmd;

    if (cmd == "/n")
    {
        HandleNick(sessionId, iss);
        return;
    }

    // 닉네임 설정 전에는 다른 명령어 실행 불가
    if (!session_manager_->IsNamed(sessionId))
    {
        SendError(sessionId, "name plz.");
        return;
    }

    if (cmd == "/w")        HandleWhisper(sessionId, iss);
    else if (cmd == "/f")   HandleFriend(sessionId, iss);
    else if (cmd == "/i")   HandleInventory(sessionId, iss);
    else if (cmd == "/r")   HandleRanking(sessionId, iss);
    else if (cmd == "/t")   HandleTrade(sessionId, iss);
    else if (cmd == "/x")   HandleTradeCancel(sessionId);
}

// -------------------------------------
//              닉네임 설정
// -------------------------------------

void Consumer::HandleNick(uint64_t sessionId, std::istringstream& iss)
{
    std::string name;
    iss >> name;

    if (name.size() < 3 || name.size() >= 10) {
        SendError(sessionId, "invalid name");
        return;
    }

    if (session_manager_->IsNamed(sessionId)) {
        SendError(sessionId, "already name");
        return;
    }

    uint64_t userId = 0;
    try {
        userId = db_->LoginOrRegister(name);
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] LoginOrRegister failed: " << e.what() << "\n";
        SendError(sessionId, "server error");
        return;
    }

    if (!session_manager_->SetName(sessionId, name)) {
        SendError(sessionId, "already online");
        return;
    }

    session_manager_->SetUserId(sessionId, userId);
    ranking_->SetName(userId, name);          // 순위표에 보일 이름 갱신
    auto friendIds = db_->GetFriendIds(userId);           
    session_manager_->LoadFriendCache(userId, friendIds);

    session_manager_->SendRosterTo(sessionId);

    std::string announce = "NICK " + std::to_string(sessionId) + " " + name;
    Packet a = MakePacket(0, announce);
    session_manager_->Broadcast(reinterpret_cast<char*>(&a), a.header.size);
}

// -------------------------------------
//             귓속말 기능
// -------------------------------------

void Consumer::HandleWhisper(uint64_t senderId, std::istringstream& iss)
{
    uint64_t targetId = 0;
    if (!(iss >> targetId)) return;

    std::string msg;
    iss >> std::ws; // targetId 읽은 후 남은 앞쪽 공백 제거
    std::getline(iss, msg);

    if (msg.empty()) return;

    Packet out = MakePacket(senderId, msg);
    if (session_manager_->SendTo(targetId, reinterpret_cast<const char*>(&out), out.header.size))
    {
        SendPacket(senderId, out);
    }
}

// -------------------------------------
//              친구 기능
// -------------------------------------

void Consumer::HandleFriend(uint64_t senderId, std::istringstream& iss)
{
    std::string command;
    iss >> command;

    if (command == "add")    HandleFriendAdd(senderId, iss);
    else if (command == "accept") HandleFriendAccept(senderId, iss);
    else if (command == "reject") HandleFriendReject(senderId, iss);
    else if (command == "block")  HandleFriendBlock(senderId, iss);
    else if (command == "list")   HandleFriendList(senderId, iss);
    else {
        std::string rest;
        std::getline(iss, rest);           
        HandleFriendBroadcast(senderId, command + rest); 
    }
}

void Consumer::HandleFriendAdd(uint64_t senderId, std::istringstream& iss)
{
    std::string friendName;
    iss >> friendName;
    if (friendName.empty()) { SendError(senderId, "usage: /f add <name>"); return; }

    uint64_t myUserId = session_manager_->GetUserId(senderId);

    bool ok;
    try {
        ok = db_->AddFriend(myUserId, friendName);
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] AddFriend failed: " << e.what() << "\n";
        SendError(senderId, "server error");
        return;
    }

    SendError(senderId, ok ? ("friend request sent: " + friendName) : "add failed");
}

void Consumer::HandleFriendAccept(uint64_t senderId, std::istringstream& iss)
{
    std::string friendName;
    iss >> friendName;
    if (friendName.empty()) { SendError(senderId, "usage: /f accept <name>"); return; }

    uint64_t myUserId = session_manager_->GetUserId(senderId);

    uint64_t friendId = 0;
    try {
        friendId = db_->AcceptFriend(myUserId, friendName);
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] AcceptFriend failed: " << e.what() << "\n";
        SendError(senderId, "server error");
        return;
    }

    if (friendId == 0) { SendError(senderId, "Accept failed"); return; }

    session_manager_->CacheAddFriend(myUserId, friendId);   // 내 캐시
    session_manager_->CacheAddFriend(friendId, myUserId);   // 상대 캐시

    SendError(senderId, "friend accepted: " + friendName);
}

void Consumer::HandleFriendReject(uint64_t senderId, std::istringstream& iss)
{
    std::string friendName;
    iss >> friendName;
    if (friendName.empty()) { SendError(senderId, "usage: /f reject <name>"); return; }

    uint64_t myUserId = session_manager_->GetUserId(senderId);
    bool ok;
    try {
        ok = db_->RejectFriend(myUserId, friendName);
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] AddFriend failed: " << e.what() << "\n";
        SendError(senderId, "server error");
        return;
    }

    SendError(senderId, ok ? ("friend request sent: " + friendName) : "Reject failed");
}

void Consumer::HandleFriendBlock(uint64_t senderId, std::istringstream& iss)
{
    std::string friendName;
    iss >> friendName;
    if (friendName.empty()) { SendError(senderId, "usage: /f block <name>"); return; }

    uint64_t myUserId = session_manager_->GetUserId(senderId);
    uint64_t friendId = 0;
    try {
        friendId = db_->BlockFriend(myUserId, friendName);
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] AddFriend failed: " << e.what() << "\n";
        SendError(senderId, "server error");
        return;
    }


    if (friendId == 0) { SendError(senderId, "Block failed"); return; }

    session_manager_->CacheRemoveFriend(myUserId, friendId);
    session_manager_->CacheRemoveFriend(friendId, myUserId);

    SendError(senderId, "friend blocked: " + friendName);
}

void Consumer::HandleFriendList(uint64_t senderId, std::istringstream& iss)
{
    std::string text;
    iss >> text;
    if (!text.empty()) { SendError(senderId, "usage: /f list"); return; }

    uint64_t myUserId = session_manager_->GetUserId(senderId);

    FriendList list;
    try {
        list = db_->GetFriendList(myUserId);
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] friend list failed: " << e.what() << "\n";
        SendError(senderId, "server error");
        return;
    }

    std::string msg;
    msg += "Blocked\n";
    for (const auto& n : list.blocked) msg += n + "\n";
    msg += "----------------\n";
    msg += "Request\n";
    for (const auto& n : list.pending) msg += n + "\n";
    msg += "----------------\n";
    msg += "Friends\n";
    for (const auto& n : list.friends) msg += n + "\n";

    SendError(senderId, msg);
}

void Consumer::HandleFriendBroadcast(uint64_t senderId, const std::string& msg)
{
    if (msg.empty()) {
        SendError(senderId, "usage: /f <text> | add | accept | reject | block | list");
        return;
    }

    uint64_t myUserId = session_manager_->GetUserId(senderId);

    Packet out = MakePacket(senderId, msg);
    session_manager_->SendToFriends(
        myUserId, reinterpret_cast<const char*>(&out), out.header.size);

    SendPacket(senderId, out);
}

// -------------------------------------
//            인벤토리 기능
// -------------------------------------

void Consumer::HandleInventory(uint64_t senderId, std::istringstream& iss)
{
    std::string sub;
    iss >> sub;

    if (sub.empty())        ShowInventory(senderId);        // /i
    else if (sub == "enh")  HandleEnhance(senderId, iss);   // /i enh <id>
    else SendError(senderId, "usage: /i | /i enh <itemId>");
}

void Consumer::ShowInventory(uint64_t senderId)
{
    int64_t userId = session_manager_->GetUserId(senderId);
    try {
        uint64_t gold = db_->GetGold(userId);
        auto items = db_->GetItems(userId);

        int64_t totalPower = 0;
        std::string body;
        for (const auto& s : items) {
            body += "id=" + std::to_string(s.itemId)
                + "  +" + std::to_string(s.enhanceLevel)
                + "  power=" + std::to_string(s.power) + "\n";
            totalPower += s.power;
        }

        std::string msg = "gold: " + std::to_string(gold)
            + "\ntotal power: " + std::to_string(totalPower)
            + "\n-- items --\n" + body;
        SendError(senderId, msg);
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] inventory failed: " << e.what() << "\n";
        SendError(senderId, "server error");
    }
}

void Consumer::HandleEnhance(uint64_t senderId, std::istringstream& iss)
{
    uint64_t itemId = 0;
    if (!(iss >> itemId)) { SendError(senderId, "usage: /i enh <itemId>"); return; }

    uint64_t userId = session_manager_->GetUserId(senderId);

    thread_local std::mt19937 rng{ std::random_device{}() };

    try {
        auto item = db_->GetItem(userId, itemId);
        if (!item) { SendError(senderId, "no such item"); return; }

        const int cost = 100 * (item->enhanceLevel + 1);
        const int rate = std::max<int>(20, 100 - item->enhanceLevel * 5);

        const bool success = std::uniform_int_distribution<int>(1, 100)(rng) <= rate;
        const double mult = success
            ? std::uniform_real_distribution<double>(1.20, 1.25)(rng)
            : 1.0;

        EnhanceResult r = db_->EnhanceItem(userId, itemId, cost, success, mult);

        switch (r.status)
        {
        case EnhanceResult::Status::NoGold:
            SendError(senderId, "not enough gold (need " + std::to_string(cost) + ")");
            break;

        case EnhanceResult::Status::NotOwned:
            SendError(senderId, "no such item");
            break;

        case EnhanceResult::Status::Success:
            SendError(senderId, "enhance success!  +" + std::to_string(r.enhanceLevel)
                + "  power=" + std::to_string(r.power)
                + "  gold=" + std::to_string(r.gold)
                + "  total=" + std::to_string(r.totalPower));
            ranking_->Update(userId, r.totalPower);
            break;

        case EnhanceResult::Status::Failed:
            SendError(senderId, "enhance failed...  +" + std::to_string(r.enhanceLevel)
                + "  power=" + std::to_string(r.power)
                + "  gold=" + std::to_string(r.gold));
            break;
        }
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] enhance failed: " << e.what() << "\n";
        SendError(senderId, "server error");
    }
}

// -------------------------------------
//              거래 기능
// -------------------------------------
//
// /t <name> : 거래 요청. 나를 초대한 상대에게 치면 수락
// /x        : 요청 취소 / 초대 거절 / 거래 종료
//
// 내 상태(trades_[나])만 직접 바꾸고, 상대 상태는 ShardMsg로 상대 샤드에 맡긴다.

void Consumer::HandleTrade(uint64_t senderId, std::istringstream& iss)
{
    std::string targetName;
    iss >> targetName;
    if (targetName.empty()) { SendError(senderId, "usage: /t <name> | /x"); return; }

    const uint64_t targetId = session_manager_->FindByName(targetName);
    if (targetId == 0)        { SendError(senderId, "no such user"); return; }
    if (targetId == senderId) { SendError(senderId, "cannot trade with yourself"); return; }

    TradeState* me = FindTrade(senderId);

    if (me && (me->phase == TradePhase::Requested || me->phase == TradePhase::Trading)) {
        SendError(senderId, "already trading (cancel: /x)");
        return;
    }

    // 나를 초대한 상대에게 /t → 수락
    if (me && me->phase == TradePhase::Invited && me->partnerSid == targetId)
    {
        me->phase = TradePhase::Trading;
        SendError(senderId, "clear");
        SendError(senderId, "Trade Connect " + targetName);
        PostTrade(MsgType::TradeConnect, targetId, senderId);
        return;
    }

    // 다른 사람의 초대를 받은 상태에서 새로 요청하면 그 초대는 거절 처리
    if (me && me->phase == TradePhase::Invited)
        PostTrade(MsgType::TradeReject, me->partnerSid, senderId);

    trades_[senderId] = { TradePhase::Requested, targetId };
    SendError(senderId, "clear");
    SendError(senderId, "Trade Request sent to " + targetName + "  (cancel: /x)");
    PostTrade(MsgType::TradeRequest, targetId, senderId);
}

void Consumer::HandleTradeCancel(uint64_t senderId)
{
    TradeState* me = FindTrade(senderId);
    if (!me) { SendError(senderId, "not trading"); return; }

    const uint64_t partner = me->partnerSid;    // EndTrade가 지우기 전에 저장
    EndTrade(senderId, "trade canceled");
    PostTrade(MsgType::TradeCancel, partner, senderId);
}

void Consumer::HandleRanking(uint64_t senderId, std::istringstream& iss)
{
    std::string sub;
    iss >> sub;

    if (sub.empty())       ShowRanker(senderId);        // /r
    else if (sub == "me")  ShowMyRank(senderId);        // /r me
    else SendError(senderId, "usage: /r | /r me");
}

void Consumer::ShowRanker(uint64_t senderId)
{
    std::vector<RankEntry> topRank = ranking_->Top(0, 19);

    if (topRank.empty()) {
        SendError(senderId, "rank is empty");
        return;
    }

    constexpr size_t MAX_BODY = sizeof(Packet::message);

    std::string body = "-- top 20 --\n";
    for (size_t i = 0; i < topRank.size(); ++i) {
        const auto& r = topRank[i];
        std::string line = std::to_string(i + 1) + ". "
            + (r.name.empty() ? "unknown" : r.name)
            + "  power=" + std::to_string(r.totalPower) + "\n";

        if (body.size() + line.size() > MAX_BODY) {
            SendError(senderId, body);
            body.clear();
        }
        body += line;
    }

    if (!body.empty()) SendError(senderId, body);
}

void Consumer::ShowMyRank(uint64_t senderId)
{
    // RankOf는 userId를 받는다. senderId는 세션 id라 변환이 필요
    uint64_t userId = session_manager_->GetUserId(senderId);

    std::optional<int64_t> myRank = ranking_->RankOf(userId);
    if (!myRank) {
        SendError(senderId, "not ranked yet");
        return;
    }

    constexpr int64_t SPAN = 5;
    int64_t start = std::max<int64_t>(0, *myRank - SPAN);
    std::vector<RankEntry> around = ranking_->Top(start, *myRank + SPAN);

    constexpr size_t MAX_BODY = sizeof(Packet::message);

    std::string body = "-- my rank: " + std::to_string(*myRank + 1) + " --\n";
    for (size_t i = 0; i < around.size(); ++i) {
        int64_t rank = start + static_cast<int64_t>(i);
        const auto& e = around[i];

        std::string line = (rank == *myRank ? "> " : "  ")
            + std::to_string(rank + 1) + ". "  
            + (e.name.empty() ? "unknown" : e.name)
            + "  power=" + std::to_string(e.totalPower) + "\n";

        if (body.size() + line.size() > MAX_BODY) {
            SendError(senderId, body);
            body.clear();
        }
        body += line;
    }

    if (!body.empty()) SendError(senderId, body);
}



void Consumer::SendPacket(uint64_t sessionId, const Packet& pkt)
{
    session_manager_->SendTo(sessionId, reinterpret_cast<const char*>(&pkt), pkt.header.size);
}

void Consumer::SendError(uint64_t sessionId, const std::string& msg)
{
    Packet err = MakePacket(0, msg);
    SendPacket(sessionId, err);
}

void Consumer::RewardChat(uint64_t sessionId)
{
    uint64_t userId = session_manager_->GetUserId(sessionId);

    // 동일 유저는 단일 스레드라 락 불필요
    thread_local std::mt19937 rng{ std::random_device{}() };

    uint64_t gold = std::uniform_int_distribution<int>(1, 10)(rng);

    try {
        db_->AddGold(userId, gold);

        // 1/50 아이템 드랍
        if (std::uniform_int_distribution<int>(1, 50)(rng) == 1) {
            DropResult item = db_->DropItem(userId);
            ranking_->Update(userId, item.totalPower);
            SendError(sessionId, "item dropped! id=" + std::to_string(item.itemId)
            + " total power=" + std::to_string(item.totalPower));
        }
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] chat reward failed: " << e.what() << "\n";
    }
}

// 다른 샤드(또는 같은 샤드)에서 온 거래 메시지
// msg.sessionId = 이 샤드의 유저(나), msg.fromSid = 보낸 유저
void Consumer::HandleInternal(ShardMsg& msg)
{
    if (msg.type == MsgType::TradeDisconnect) {
        if (FindTrade(msg.sessionId)) HandleTradeCancel(msg.sessionId);
        return;
    }

    const uint64_t me = msg.sessionId;
    const uint64_t from = msg.fromSid;

    if (!session_manager_->IsNamed(me)) return;

    TradeState* st = FindTrade(me);
    const bool fromPartner = st && st->partnerSid == from;
    const std::string fromName = session_manager_->GetName(from);

    switch (msg.type)
    {
    case MsgType::TradeRequest:
        // 이미 다른 거래가 있으면 덮어쓰지 않고 요청자에게 거절을 돌려보냄
        if (st) {
            PostTrade(MsgType::TradeReject, from, me);
            break;
        }
        trades_[me] = { TradePhase::Invited, from };
        SendError(me, "Request Trade " + fromName + "  (accept: /t " + fromName + ", reject: /x)");
        break;

    case MsgType::TradeConnect:
        if (fromPartner && st->phase == TradePhase::Requested) {
            st->phase = TradePhase::Trading;
            SendError(me, "Trade Connect " + fromName);
        }
        else {
            // 그새 취소했거나 다른 상대로 바꿈 → 수락한 쪽이 Trading에 갇히지 않게 취소 통보
            PostTrade(MsgType::TradeCancel, from, me);
        }
        break;

    case MsgType::TradeReject:
        if (fromPartner && st->phase == TradePhase::Requested)
            EndTrade(me, "trade rejected by " + fromName);
        break;

    case MsgType::TradeCancel:
        if (fromPartner)
            EndTrade(me, "trade canceled by " + fromName);
        break;

    default: break;
    }
}

TradeState* Consumer::FindTrade(uint64_t sid)
{
    auto it = trades_.find(sid);
    return it == trades_.end() ? nullptr : &it->second;
}

void Consumer::PostTrade(MsgType type, uint64_t toSid, uint64_t fromSid)
{
    ShardMsg msg;
    msg.type = type;
    msg.fromSid = fromSid;
    session_manager_->Post(toSid, msg);
}

// 공통: 내 상태 정리 + 나에게 알림. 상대에게 알리는 건 호출하는 쪽 책임
void Consumer::EndTrade(uint64_t sid, const std::string& reason)
{
    trades_.erase(sid);
    SendError(sid, reason);
}
