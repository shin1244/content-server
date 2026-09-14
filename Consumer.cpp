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
        

        // 거래 중
        auto it = trades_.find(sessionId);
        if (it != trades_.end() && (it->second.phase == TradePhase::Trading || it->second.phase == TradePhase::Requested))
        {
            Packet out = MakePacket(static_cast<unsigned short>(sessionId), "[trade] " + text);
            session_manager_->SendTo(it->second.partnerSid, reinterpret_cast<const char*>(&out), out.header.size);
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

void Consumer::HandleTrade(uint64_t senderId, std::istringstream& iss)
{
    std::string command;
    iss >> command;

    uint64_t id = session_manager_->FindByName(command);

    ShardMsg msg;
    msg.type = MsgType::TradeRequest;
    msg.fromSid = senderId;
    session_manager_->Post(id, msg);
    trades_[senderId].partnerSid = id;
    trades_[senderId].phase = TradePhase::Requested;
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

void Consumer::HandleInternal(ShardMsg& msg)
{
    if (msg.type == MsgType::TradeDisconnect || msg.sessionId == msg.fromSid) { return; }

    if (!session_manager_->IsNamed(msg.sessionId)) {
        return;
    }

    switch (msg.type)
    {
    case MsgType::TradeRequest: 
        SendError(msg.sessionId, "Request Trade " + session_manager_->GetName(msg.fromSid));
        break;
    case MsgType::TradeAccept:  break;
    case MsgType::TradeReject:  break;
    case MsgType::TradeCancel:  break;
    default: break;
    }
}