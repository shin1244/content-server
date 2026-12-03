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
    else if (cmd == "/m")   HandleMail(sessionId, iss);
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
    // 거래 중 강화 금지 (올린 아이템/골드가 바뀌는 것 방지)
    if (TradeState* t = FindTrade(senderId); t && t->phase == TradePhase::Trading) {
        SendError(senderId, "cannot enhance while trading");
        return;
    }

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
// /t <name>     : 거래 요청. 나를 초대한 상대에게 치면 수락
// /t item <id>  : (거래 중) 아이템 올리기
// /t item all   : (거래 중) 가진 아이템 전부 올리기
// /t gold <n>   : (거래 중) 골드 제시 (덮어쓰기)
// /t reset      : (거래 중) 내 제시 비우기
// /t ok         : (거래 중) 확정. 둘 다 ok면 실행
// /x            : 요청 취소 / 초대 거절 / 거래 종료
//
// 내 상태(trades_[나])만 직접 바꾸고, 상대 상태는 ShardMsg로 상대 샤드에 맡긴다.
// 거래방(양쪽 제시)은 sid가 작은 쪽(home) 샤드에만 있다.

static const char* TRADE_ROOM_USAGE = "/t item <id|all> | /t gold <n> | /t reset | /t ok | /x";

void Consumer::HandleTrade(uint64_t senderId, std::istringstream& iss)
{
    TradeState* me = FindTrade(senderId);

    // 거래 중이면 /t 뒤는 이름이 아니라 거래방 명령 ("item"도 닉네임이 될 수 있어서 먼저 분기)
    if (me && me->phase == TradePhase::Trading) {
        HandleTradeRoom(senderId, iss);
        return;
    }

    std::string targetName;
    iss >> targetName;
    if (targetName.empty()) { SendError(senderId, "usage: /t <name> | /x"); return; }

    const uint64_t targetId = session_manager_->FindByName(targetName);
    if (targetId == 0)        { SendError(senderId, "no such user"); return; }
    if (targetId == senderId) { SendError(senderId, "cannot trade with yourself"); return; }

    if (me && me->phase == TradePhase::Requested) {
        SendError(senderId, "already trading (cancel: /x)");
        return;
    }

    // 나를 초대한 상대에게 /t → 수락
    if (me && me->phase == TradePhase::Invited && me->partnerSid == targetId)
    {
        me->phase = TradePhase::Trading;
        SendError(senderId, "clear");
        SendError(senderId, "Trade Connect " + targetName + "\n" + TRADE_ROOM_USAGE);
        PostTrade(MsgType::TradeConnect, targetId, senderId);
        return;
    }

    // 다른 사람의 초대를 받은 상태에서 새로 요청하면 그 초대는 거절 처리
    if (me && me->phase == TradePhase::Invited)
        PostTrade(MsgType::TradeReject, me->partnerSid, senderId);

    trades_[senderId] = { TradePhase::Requested, targetId, targetName };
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

// -------------------------------------
//              우편
// -------------------------------------

static const char* MAIL_USAGE = "/m send <name> <gold> <itemId|-> <text> | /m list | /m get <p1|g1|all>";

void Consumer::HandleMail(uint64_t senderId, std::istringstream& iss)
{
    std::string sub;
    iss >> sub;

    if (sub == "send")      HandleMailSend(senderId, iss);
    else if (sub == "list") HandleMailList(senderId);
    else if (sub == "get")  HandleMailGet(senderId, iss);
    else SendError(senderId, MAIL_USAGE);
}

void Consumer::HandleMailSend(uint64_t senderId, std::istringstream& iss)
{
    // 거래 중 금지 (거래방에 올린 아이템/골드가 빠져나가는 것 방지)
    if (TradeState* t = FindTrade(senderId); t && t->phase == TradePhase::Trading) {
        SendError(senderId, "cannot send mail while trading");
        return;
    }

    std::string name, itemArg, body;
    uint64_t gold = 0;
    if (!(iss >> name >> gold >> itemArg)) { SendError(senderId, MAIL_USAGE); return; }
    std::getline(iss >> std::ws, body);

    uint64_t itemId = 0;    // 0 = 첨부 없음
    if (itemArg != "-" && !(std::istringstream(itemArg) >> itemId)) {
        SendError(senderId, MAIL_USAGE);
        return;
    }

    const std::string myName = session_manager_->GetName(senderId);
    if (name == myName) { SendError(senderId, "cannot mail yourself"); return; }

    const uint64_t userId = session_manager_->GetUserId(senderId);
    try {
        SendMailResult r = db_->SendMail(userId, name, body, gold, itemId);
        switch (r.status)
        {
        case SendMailResult::Status::NoReceiver: SendError(senderId, "no such user");    return;
        case SendMailResult::Status::NoGold:     SendError(senderId, "not enough gold"); return;
        case SendMailResult::Status::NotOwned:   SendError(senderId, "no such item");    return;
        case SendMailResult::Status::Success:    break;
        }

        if (itemId != 0) ranking_->Update(userId, r.totalPower);
        SendError(senderId, "mail sent to " + name);

        // 우편 상태는 DB에만 있어서 샤드 메시지 없이 알림만 보냄 (오프라인이면 /m list로 확인)
        if (const uint64_t to = session_manager_->FindByName(name); to != 0)
            SendError(to, "new mail from " + myName + " (/m list)");
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] mail send failed: " << e.what() << "\n";
        SendError(senderId, "server error");
    }
}

void Consumer::HandleMailList(uint64_t senderId)
{
    const uint64_t userId = session_manager_->GetUserId(senderId);
    try {
        MailList list = db_->ListMails(userId);
        if (list.personal.empty() && list.global.empty()) { SendError(senderId, "no mail"); return; }

        // 패킷 하나가 256바이트라 우편마다 따로 보냄
        for (const auto& m : list.personal) {
            std::string line = "[p" + std::to_string(m.mailId) + "] from " + m.senderName
                + "  gold " + std::to_string(m.gold);
            if (m.item)
                line += "  item id=" + std::to_string(m.item->itemId)
                    + " +" + std::to_string(m.item->enhanceLevel)
                    + " power=" + std::to_string(m.item->power);
            SendError(senderId, line + "\n  " + m.body);
        }
        for (const auto& g : list.global) {
            SendError(senderId, "[g" + std::to_string(g.globalMailId) + "] (all users)  gold "
                + std::to_string(g.gold) + "  items " + std::to_string(g.itemCount)
                + "\n  " + g.body);
        }
        SendError(senderId, "/m get <p1|g1|all>");
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] mail list failed: " << e.what() << "\n";
        SendError(senderId, "server error");
    }
}

void Consumer::HandleMailGet(uint64_t senderId, std::istringstream& iss)
{
    std::string arg;
    iss >> arg;

    uint64_t id = 0;
    const bool one = arg.size() > 1 && (arg[0] == 'p' || arg[0] == 'g')
        && (std::istringstream(arg.substr(1)) >> id);
    if (arg != "all" && !one) { SendError(senderId, "usage: /m get <p1|g1|all>"); return; }

    const uint64_t userId = session_manager_->GetUserId(senderId);
    try {
        ClaimResult r = (arg == "all") ? db_->ClaimAllMails(userId)
                      : (arg[0] == 'p') ? db_->ClaimMail(userId, id)
                      :                   db_->ClaimGlobalMail(userId, id);

        if (r.status == ClaimResult::Status::NotFound)       { SendError(senderId, "no such mail");    return; }
        if (r.status == ClaimResult::Status::AlreadyClaimed) { SendError(senderId, "already claimed"); return; }

        if (r.itemCount > 0) ranking_->Update(userId, r.totalPower);
        SendError(senderId, "claimed " + std::to_string(r.mailCount) + " mail(s): gold +"
            + std::to_string(r.gold) + ", items +" + std::to_string(r.itemCount));
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] mail get failed: " << e.what() << "\n";
        SendError(senderId, "server error");
    }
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
        trades_[me] = { TradePhase::Invited, from, fromName };
        SendError(me, "Request Trade " + fromName + "  (accept: /t " + fromName + ", reject: /x)");
        break;

    case MsgType::TradeConnect:
        if (fromPartner && st->phase == TradePhase::Requested) {
            st->phase = TradePhase::Trading;
            SendError(me, "Trade Connect " + st->partnerName + "\n" + TRADE_ROOM_USAGE);
        }
        else {
            // 그새 취소했거나 다른 상대로 바꿈 → 수락한 쪽이 Trading에 갇히지 않게 취소 통보
            PostTrade(MsgType::TradeCancel, from, me);
        }
        break;

    // partnerName 사용: 상대가 접속을 끊어 GetName이 빈 문자열이어도 이름이 나옴
    case MsgType::TradeReject:
        if (fromPartner && st->phase == TradePhase::Requested)
            EndTrade(me, "trade rejected by " + st->partnerName);
        break;

    case MsgType::TradeCancel:
        if (fromPartner)
            EndTrade(me, "trade canceled by " + st->partnerName);
        break;

    // guest → home : guest가 친 /t item|gold|reset|ok
    case MsgType::TradeOp:
        if (fromPartner && st->phase == TradePhase::Trading) {
            std::istringstream op(std::string(msg.pkt.message, msg.pkt.header.size - HEADER_SIZE));
            ApplyTradeOp(me, from, op);
        }
        break;

    // home → guest : 거래 성사. 결과 메시지는 home이 이미 직접 보냈고 여기선 상태만 정리
    case MsgType::TradeDone:
        if (fromPartner) trades_.erase(me);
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

void Consumer::PostTradeText(MsgType type, uint64_t toSid, uint64_t fromSid, const std::string& text)
{
    ShardMsg msg;
    msg.type = type;
    msg.fromSid = fromSid;
    msg.pkt = MakePacket(0, text);
    session_manager_->Post(toSid, msg);
}

// Trading 중 /t item|gold|ok : 방은 sid가 작은 쪽(home) 샤드에만 있음
//   내가 home  → 여기서 바로 적용
//   내가 guest → 명령 텍스트를 그대로 home으로 넘김
void Consumer::HandleTradeRoom(uint64_t senderId, std::istringstream& iss)
{
    TradeState* ts = FindTrade(senderId);
    if (!ts || ts->phase != TradePhase::Trading) return;

    const uint64_t home = std::min<uint64_t>(senderId, ts->partnerSid);
    if (home == senderId) {
        ApplyTradeOp(home, senderId, iss);
        return;
    }

    std::string rest;
    iss >> std::ws;
    std::getline(iss, rest);
    if (rest.empty()) { SendError(senderId, std::string("usage: ") + TRADE_ROOM_USAGE); return; }

    PostTradeText(MsgType::TradeOp, home, senderId, rest);
}

// home 샤드에서만 실행. 거래방을 바꾸는 유일한 함수
//   homeSid  : 방 주인 (trades_[homeSid]에 mine/partner)
//   actorSid : 명령을 친 사람 (home 본인 또는 guest)
void Consumer::ApplyTradeOp(uint64_t homeSid, uint64_t actorSid, std::istringstream& iss)
{
    // 그사이 취소됐거나, 옛 상대의 메시지가 늦게 왔을 수 있음
    TradeState* room = FindTrade(homeSid);
    if (!room || room->phase != TradePhase::Trading) return;
    if (actorSid != homeSid && actorSid != room->partnerSid) return;

    TradeOffer& offer = (actorSid == homeSid) ? room->mine : room->partner;
    const uint64_t userId = session_manager_->GetUserId(actorSid);

    std::string sub;
    iss >> sub;

    // 여기 검사는 빠른 피드백용. 최종 보장은 Database::ExecuteTrade 트랜잭션
    try {
        if (sub == "item") {
            std::string arg;
            iss >> arg;

            if (arg == "all") {
                // 가진 아이템 전부: 기존 목록을 통째로 교체 (중복 걱정 없음)
                std::vector<uint64_t> ids;
                for (const auto& it : db_->GetItems(userId)) ids.push_back(it.itemId);
                if (ids.empty()) { SendError(actorSid, "no items"); return; }
                offer.items = std::move(ids);
            }
            else {
                uint64_t itemId = 0;
                std::istringstream num(arg);
                if (!(num >> itemId)) { SendError(actorSid, "usage: /t item <id|all>"); return; }
                if (!db_->GetItem(userId, itemId)) { SendError(actorSid, "no such item"); return; }
                if (std::find(offer.items.begin(), offer.items.end(), itemId) != offer.items.end()) {
                    SendError(actorSid, "already added");
                    return;
                }
                offer.items.push_back(itemId);
            }
        }
        else if (sub == "gold") {
            uint64_t gold = 0;
            if (!(iss >> gold)) { SendError(actorSid, "usage: /t gold <n>"); return; }
            if (db_->GetGold(userId) < gold) { SendError(actorSid, "not enough gold"); return; }
            offer.gold = gold;                          // 누적이 아니라 덮어쓰기
        }
        else if (sub == "reset") {
            offer.items.clear();
            offer.gold = 0;
        }
        else if (sub == "ok") {
            offer.ok = true;
            if (room->mine.ok && room->partner.ok) {
                ExecuteTrade(homeSid, *room);           // 성공 시 trades_.erase → room 무효
                return;                                 // 이후 room 사용 금지
            }
            ShowTradeRoom(homeSid, *room);
            return;
        }
        else {
            SendError(actorSid, std::string("usage: ") + TRADE_ROOM_USAGE);
            return;
        }
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] trade op failed: " << e.what() << "\n";
        SendError(actorSid, "server error");
        return;
    }

    // 제시가 바뀌면 양쪽 확정 해제 (상대가 ok한 뒤 몰래 바꾸는 것 방지)
    room->mine.ok = room->partner.ok = false;
    ShowTradeRoom(homeSid, *room);
}

// 현재 거래방을 양쪽에 보여줌
// 패킷 하나(256바이트)에 들어가도록 아이템은 개수 + 앞 MAX_SHOW개만 표시
void Consumer::ShowTradeRoom(uint64_t homeSid, const TradeState& room)
{
    constexpr size_t MAX_SHOW = 5;

    auto line = [](const std::string& name, const TradeOffer& o) {
        std::string s = name + (o.ok ? " [OK]" : "") + "\n  gold: " + std::to_string(o.gold)
            + "\n  items(" + std::to_string(o.items.size()) + "):";
        if (o.items.empty()) s += " -";
        for (size_t i = 0; i < o.items.size() && i < MAX_SHOW; ++i)
            s += " " + std::to_string(o.items[i]);
        if (o.items.size() > MAX_SHOW) s += " ...";
        return s + "\n";
    };

    const std::string text = "-- trade --\n"
        + line(session_manager_->GetName(homeSid), room.mine)
        + line(room.partnerName, room.partner);

    SendError(homeSid, text);
    SendError(room.partnerSid, text);
}

// 둘 다 ok → DB 트랜잭션. 실패하면 방은 유지하고 확정만 해제
void Consumer::ExecuteTrade(uint64_t homeSid, TradeState& room)
{
    const uint64_t guestSid  = room.partnerSid;
    const uint64_t homeUser  = session_manager_->GetUserId(homeSid);
    const uint64_t guestUser = session_manager_->GetUserId(guestSid);

    auto fail = [&](const std::string& why) {
        room.mine.ok = room.partner.ok = false;
        SendError(homeSid, "trade failed: " + why);
        SendError(guestSid, "trade failed: " + why);
    };

    // guest가 막 나감 (TradeCancel이 아직 큐에서 오는 중)
    if (homeUser == 0 || guestUser == 0) { fail("partner left"); return; }

    TradeResult r;
    try {
        r = db_->ExecuteTrade(homeUser, room.mine, guestUser, room.partner);
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] trade failed: " << e.what() << "\n";
        fail("server error");
        return;
    }

    if (r.status != TradeResult::Status::Success) {
        const std::string who = (r.failUserId == homeUser)
            ? session_manager_->GetName(homeSid) : room.partnerName;
        fail(who + (r.status == TradeResult::Status::NoGold
            ? " has not enough gold" : " no longer owns an item") + "  (/t reset)");
        return;
    }

    ranking_->Update(homeUser, r.totalPowerA);
    ranking_->Update(guestUser, r.totalPowerB);

    // room은 trades_[homeSid]의 참조라 erase 후엔 못 씀. 필요한 값은 위에서 꺼내둠
    const std::string done = "trade complete!";
    EndTrade(homeSid, done);
    // 순서 중요: TradeDone을 guest 샤드 큐에 먼저 넣고 나서 guest에게 알림.
    // 반대로 하면 알림을 받은 guest의 다음 명령이 TradeDone보다 먼저 처리돼
    // 아직 Trading 상태로 해석됨 (부하 테스트에서 발견)
    PostTrade(MsgType::TradeDone, guestSid, homeSid);   // guest 샤드의 상태 정리
    SendError(guestSid, done);                          // guest가 그새 /x 했어도 결과는 알 수 있게 직접 전송
}
