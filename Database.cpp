#include "Database.h"
#include <iostream>

Database::Database(const std::string& connString)
    : conn_(connString)
{
    std::cout << "[DB] connected: " << conn_.dbname() << "\n";
}

bool Database::Ping()
{
    try {
        pqxx::work tx(conn_);
        pqxx::row r = tx.exec("SELECT 1").one_row();
        tx.commit();
        return r[0].as<int>() == 1;
    }
    catch (const std::exception& e) {
        std::cerr << "[DB] ping failed: " << e.what() << "\n";
        return false;
    }
}

bool Database::AddFriend(uint64_t userId, const std::string& friendName)
{
    pqxx::work tx(conn_);

    pqxx::result found = tx.exec(
        "SELECT user_id FROM users WHERE user_name = $1",
        pqxx::params{ friendName });
    if (found.empty())
        return false;

    uint64_t friendId = found[0][0].as<uint64_t>();
    
    if (friendId == userId)
        return false;

    pqxx::result ins = tx.exec(
        "INSERT INTO friendships(user_id, friend_id) VALUES($1, $2) "
        "ON CONFLICT (user_id, friend_id) DO NOTHING "
        "RETURNING user_id",
        pqxx::params{ userId, friendId });

    tx.commit();

    return !ins.empty();
}

uint64_t Database::AcceptFriend(uint64_t userId, const std::string& friendName)
{
    pqxx::work tx(conn_);

    pqxx::result found = tx.exec(
        "SELECT user_id FROM users WHERE user_name = $1",
        pqxx::params{ friendName });
    if (found.empty())
        return 0;

    uint64_t requesterId = found[0][0].as<uint64_t>();

    pqxx::result upd = tx.exec(
        "UPDATE friendships SET status = 'ACCEPTED' "
        "WHERE user_id = $1 AND friend_id = $2 AND status = 'PENDING' "
        "RETURNING user_id",
        pqxx::params{ requesterId, userId });

    tx.commit();

    if (upd.empty())
        return 0; // 실패

    return requesterId; // 성공 → 상대 id 반환
}

bool Database::RejectFriend(uint64_t userId, const std::string& friendName)
{
    pqxx::work tx(conn_);

    pqxx::result found = tx.exec(
        "SELECT user_id FROM users WHERE user_name = $1",
        pqxx::params{ friendName });
    if (found.empty())
        return false;

    uint64_t requesterId = found[0][0].as<uint64_t>();

    pqxx::result del = tx.exec(
        "DELETE FROM friendships "
        "WHERE user_id = $1 AND friend_id = $2 AND status = 'PENDING' "
        "RETURNING user_id",
        pqxx::params{ requesterId, userId });

    tx.commit();

    return !del.empty();
}

uint64_t Database::BlockFriend(uint64_t userId, const std::string& friendName)
{
    pqxx::work tx(conn_);

    pqxx::result found = tx.exec(
        "SELECT user_id FROM users WHERE user_name = $1",
        pqxx::params{ friendName });
    if (found.empty())
        return 0;

    uint64_t targetId = found[0][0].as<uint64_t>();
    if (targetId == userId)
        return 0;

    tx.exec(
        "DELETE FROM friendships "
        "WHERE (user_id = $1 AND friend_id = $2) OR (user_id = $2 AND friend_id = $1)",
        pqxx::params{ userId, targetId });

    tx.exec(
        "INSERT INTO friendships(user_id, friend_id, status) VALUES($1, $2, 'BLOCKED')",
        pqxx::params{ userId, targetId });

    tx.commit();
    return targetId;
}

FriendList Database::GetFriendList(uint64_t userId)
{
    pqxx::work tx(conn_);
    pqxx::result r = tx.exec(
        "SELECT 'B' AS kind, u.user_name "
        "  FROM friendships f JOIN users u ON u.user_id = f.friend_id "
        " WHERE f.user_id = $1 AND f.status = 'BLOCKED' "
        "UNION ALL "
        "SELECT 'P', u.user_name "
        "  FROM friendships f JOIN users u ON u.user_id = f.user_id "
        " WHERE f.friend_id = $1 AND f.status = 'PENDING' "
        "UNION ALL "
        "SELECT 'F', u.user_name "
        "  FROM friendships f "
        "  JOIN users u ON u.user_id = CASE WHEN f.user_id = $1 "
        "                                   THEN f.friend_id ELSE f.user_id END "
        " WHERE (f.user_id = $1 OR f.friend_id = $1) AND f.status = 'ACCEPTED'",
        pqxx::params{ userId });
    tx.commit();

    FriendList out;
    for (const auto& row : r) {
        std::string kind = row[0].as<std::string>();
        std::string name = row[1].as<std::string>();
        if (kind == "B") out.blocked.push_back(name);
        else if (kind == "P") out.pending.push_back(name);
        else                  out.friends.push_back(name);
    }
    return out;
}

std::vector<uint64_t> Database::GetFriendIds(uint64_t userId)
{
    pqxx::work tx(conn_);
    pqxx::result r = tx.exec(
        "SELECT CASE WHEN user_id = $1 THEN friend_id ELSE user_id END "
        "FROM friendships "
        "WHERE (user_id = $1 OR friend_id = $1) AND status = 'ACCEPTED'",
        pqxx::params{ userId });
    tx.commit();

    std::vector<uint64_t> out;
    for (const auto& row : r)
        out.push_back(row[0].as<uint64_t>());
    return out;
}

uint64_t Database::LoginOrRegister(const std::string& name)
{
    pqxx::work tx(conn_);
    pqxx::row r = tx.exec(
        "INSERT INTO users(user_name) VALUES($1) "
        "ON CONFLICT(user_name) DO UPDATE SET user_name = EXCLUDED.user_name "
        "RETURNING user_id",
        pqxx::params{ name }
    ).one_row();

    tx.commit();
    return r[0].as<uint64_t>();
}

uint64_t Database::GetGold(uint64_t userId)
{
    pqxx::work tx(conn_);
    pqxx::row r = tx.exec(
        "SELECT gold FROM users WHERE user_id = $1",
        pqxx::params{ userId }).one_row();
    tx.commit();
    return r[0].as<uint64_t>();
}

uint64_t Database::AddGold(uint64_t userId, uint64_t amount)
{
    pqxx::work tx(conn_);
    pqxx::row r = tx.exec(
        "UPDATE users SET gold = gold + $2 WHERE user_id = $1 RETURNING gold",
        pqxx::params{ userId, amount }).one_row();
    tx.commit();
    return r[0].as<uint64_t>();
}

DropResult Database::DropItem(uint64_t userId)
{
    pqxx::work tx(conn_);
    pqxx::row r = tx.exec(
        "INSERT INTO items(owner_id) VALUES($1) RETURNING item_id",
        pqxx::params{ userId }).one_row();

    pqxx::row tp = tx.exec(
        "SELECT COALESCE(SUM(power), 0) FROM items WHERE owner_id = $1",
        pqxx::params{ userId }).one_row();

    tx.commit();

    return { r[0].as<uint64_t>(), tp[0].as<uint64_t>() };
}

std::vector<Item> Database::GetItems(uint64_t userId)
{
    pqxx::work tx(conn_);
    pqxx::result r = tx.exec(
        "SELECT item_id, enhance_level, power FROM items WHERE owner_id = $1 ORDER BY item_id",
        pqxx::params{ userId });
    tx.commit();

    std::vector<Item> out;
    for (const auto& row : r)
        out.push_back({ row[0].as<uint64_t>(), row[1].as<int>(), row[2].as<int>() });
    return out;
}

std::optional<Item> Database::GetItem(uint64_t userId, uint64_t itemId)
{
    pqxx::work tx(conn_);
    pqxx::result r = tx.exec(
        "SELECT enhance_level, power FROM items "
        "WHERE owner_id = $1 AND item_id = $2",
        pqxx::params{ userId, itemId });
    tx.commit();

    if (r.empty()) return std::nullopt;      // 내 아이템이 아니거나 없음

    return Item{ itemId, r[0][0].as<int>(), r[0][1].as<int>() };
}

EnhanceResult Database::EnhanceItem(uint64_t userId, uint64_t itemId,
    uint64_t cost, bool success, double mult)
{
    pqxx::work tx(conn_);

    pqxx::result g = tx.exec(
        "UPDATE users SET gold = gold - $2 "
        "WHERE user_id = $1 AND gold >= $2 "
        "RETURNING gold",
        pqxx::params{ userId, cost });

    if (g.empty())
        return { EnhanceResult::Status::NoGold, 0, 0, 0 };

    pqxx::result it = tx.exec(
        "UPDATE items "
        "SET enhance_level = enhance_level + $3, "
        "    power         = ROUND(power * $4::float8)::int "
        "WHERE owner_id = $1 AND item_id = $2 "
        "RETURNING enhance_level, power",
        pqxx::params{ userId, itemId, success ? 1 : 0, mult });

    if (it.empty())
        return { EnhanceResult::Status::NotOwned, 0, 0, 0 };

    // 총 전투력 합계 계산
    pqxx::row t = tx.exec(
        "SELECT COALESCE(SUM(power), 0) FROM items WHERE owner_id = $1",
        pqxx::params{ userId }).one_row();

    // 트랜잭션 하나
    tx.commit();

    return {
        success ? EnhanceResult::Status::Success
                : EnhanceResult::Status::Failed,
        it[0][0].as<int>(),
        it[0][1].as<int>(),
        g[0][0].as<uint64_t>(),
        t[0].as<uint64_t>()
    };
}

std::vector<RankEntry> Database::GetAllPower()
{
    pqxx::work tx(conn_);
    pqxx::result r = tx.exec(
        "SELECT i.owner_id, SUM(i.power), u.user_name "
        "  FROM items i JOIN users u ON u.user_id = i.owner_id "
        " GROUP BY i.owner_id, u.user_name"
    );
    tx.commit();

    std::vector<RankEntry> out;
    out.reserve(r.size());
    for (const auto& row : r)
        out.push_back({ row[0].as<uint64_t>(),
                        row[1].as<uint64_t>(),
                        row[2].as<std::string>() });
    return out;
}

// Swap gold + items between A and B in one transaction.
// Any failure returns before commit -> pqxx::work destructor rolls everything back.
TradeResult Database::ExecuteTrade(uint64_t userA, const TradeOffer& a,
    uint64_t userB, const TradeOffer& b)
{
    pqxx::work tx(conn_);

    // Lock both users in a fixed order (user_id) so two trades can't deadlock each other
    tx.exec("SELECT user_id FROM users WHERE user_id IN ($1, $2) ORDER BY user_id FOR UPDATE",
        pqxx::params{ userA, userB });

    // 1) Ownership check for every offered item (and lock the rows)
    auto ownsAll = [&](uint64_t owner, const TradeOffer& o) {
        if (o.items.empty()) return true;
        pqxx::result r = tx.exec(
            "SELECT item_id FROM items WHERE item_id = ANY($1) AND owner_id = $2 FOR UPDATE",
            pqxx::params{ o.items, owner });
        return r.size() == o.items.size();
        };
    if (!ownsAll(userA, a)) return { TradeResult::Status::NotOwned, userA };
    if (!ownsAll(userB, b)) return { TradeResult::Status::NotOwned, userB };

    // 2) Take gold from both sides (conditional: fails if short)
    auto transferGold = [&](uint64_t user, uint64_t take, uint64_t give) {
        if (take == 0 && give == 0) return true;
        // gold >= take 조건으로 잔액 검증과 차감+지급을 동시에 수행
        return tx.exec(
            "UPDATE users SET gold = gold - $2 + $3 WHERE user_id = $1 AND gold >= $2",
            pqxx::params{ user, take, give }).affected_rows() == 1;
        };

    if (!transferGold(userA, a.gold, b.gold)) return { TradeResult::Status::NoGold, userA };
    if (!transferGold(userB, b.gold, a.gold)) return { TradeResult::Status::NoGold, userB };

    // 4) Move items (ownership already verified + locked above)
    auto moveItems = [&](uint64_t to, const TradeOffer& o) {
        if (o.items.empty()) return;
        tx.exec("UPDATE items SET owner_id = $2 WHERE item_id = ANY($1)",
            pqxx::params{ o.items, to });
        };
    moveItems(userB, a);
    moveItems(userA, b);

    // 5) Recompute total power for ranking
    auto totalPower = [&](uint64_t user) {
        return tx.exec("SELECT COALESCE(SUM(power), 0) FROM items WHERE owner_id = $1",
            pqxx::params{ user }).one_row()[0].as<uint64_t>();
    };
    const uint64_t pa = totalPower(userA);
    const uint64_t pb = totalPower(userB);

    tx.commit();
    return { TradeResult::Status::Success, 0, pa, pb };
}

// -------------------------------------
//              우편
// -------------------------------------

static uint64_t TotalPower(pqxx::work& tx, uint64_t userId)
{
    return tx.exec("SELECT COALESCE(SUM(power), 0) FROM items WHERE owner_id = $1",
        pqxx::params{ userId }).one_row()[0].as<uint64_t>();
}

// 골드 지급 + 새 아이템 생성 (전체 우편 보상)
static void GiveReward(pqxx::work& tx, uint64_t userId, uint64_t gold, int newItems)
{
    if (gold > 0)
        tx.exec("UPDATE users SET gold = gold + $2 WHERE user_id = $1",
            pqxx::params{ userId, gold });
    if (newItems > 0)
        tx.exec("INSERT INTO items(owner_id) SELECT $1 FROM generate_series(1, $2)",
            pqxx::params{ userId, newItems });
}

SendMailResult Database::SendMail(uint64_t senderId, const std::string& receiverName,
    const std::string& body, uint64_t gold, uint64_t itemId)
{
    pqxx::work tx(conn_);

    pqxx::result recv = tx.exec("SELECT user_id FROM users WHERE user_name = $1",
        pqxx::params{ receiverName });
    if (recv.empty()) return { SendMailResult::Status::NoReceiver };
    const uint64_t receiverId = recv[0][0].as<uint64_t>();

    // 골드 0이어도 실행: 보낸 사람 행을 먼저 잠가서 거래와 잠금 순서(users -> items)를 맞춤
    if (tx.exec("UPDATE users SET gold = gold - $2 WHERE user_id = $1 AND gold >= $2",
        pqxx::params{ senderId, gold }).affected_rows() != 1)
        return { SendMailResult::Status::NoGold };

    const uint64_t mailId = tx.exec(
        "INSERT INTO mails(sender_id, receiver_id, body, gold) VALUES($1, $2, $3, $4) RETURNING mail_id",
        pqxx::params{ senderId, receiverId, body, gold }).one_row()[0].as<uint64_t>();

    uint64_t power = 0;
    if (itemId != 0) {
        // 우편에 실린 동안 주인 없음. 0행 = 내 아이템이 아님 -> 롤백
        if (tx.exec("UPDATE items SET owner_id = NULL, mail_id = $3 WHERE item_id = $1 AND owner_id = $2",
            pqxx::params{ itemId, senderId, mailId }).affected_rows() != 1)
            return { SendMailResult::Status::NotOwned };
        power = TotalPower(tx, senderId);
    }

    tx.commit();
    return { SendMailResult::Status::Success, power };
}

MailList Database::ListMails(uint64_t userId)
{
    pqxx::work tx(conn_);
    MailList out;

    pqxx::result p = tx.exec(
        "SELECT m.mail_id, u.user_name, m.body, m.gold, i.item_id, i.enhance_level, i.power "
        "FROM mails m "
        "JOIN users u ON u.user_id = m.sender_id "
        "LEFT JOIN items i ON i.mail_id = m.mail_id "
        "WHERE m.receiver_id = $1 AND m.claimed_at IS NULL "
        "ORDER BY m.mail_id",
        pqxx::params{ userId });
    for (const auto& row : p) {
        MailInfo m{ row[0].as<uint64_t>(), row[1].as<std::string>(),
                    row[2].as<std::string>(), row[3].as<uint64_t>() };
        if (!row[4].is_null())
            m.item = Item{ row[4].as<uint64_t>(), row[5].as<int>(), row[6].as<int>() };
        out.personal.push_back(std::move(m));
    }

    // 만료 전 + 내가 아직 안 받은 것
    pqxx::result g = tx.exec(
        "SELECT g.global_mail_id, g.body, g.gold, g.item_count "
        "FROM global_mails g "
        "WHERE g.expires_at > now() AND NOT EXISTS ("
        "  SELECT 1 FROM global_mail_claims c "
        "  WHERE c.user_id = $1 AND c.global_mail_id = g.global_mail_id) "
        "ORDER BY g.global_mail_id",
        pqxx::params{ userId });
    for (const auto& row : g)
        out.global.push_back({ row[0].as<uint64_t>(), row[1].as<std::string>(),
                               row[2].as<uint64_t>(), row[3].as<int>() });

    tx.commit();
    return out;
}

ClaimResult Database::ClaimMail(uint64_t userId, uint64_t mailId)
{
    pqxx::work tx(conn_);

    // claimed_at IS NULL 조건: 같은 우편을 동시에 받아도 한쪽만 1행
    pqxx::result r = tx.exec(
        "UPDATE mails SET claimed_at = now() "
        "WHERE mail_id = $1 AND receiver_id = $2 AND claimed_at IS NULL RETURNING gold",
        pqxx::params{ mailId, userId });
    if (r.empty()) return { ClaimResult::Status::NotFound };

    const uint64_t gold = r[0][0].as<uint64_t>();
    GiveReward(tx, userId, gold, 0);

    const int items = static_cast<int>(tx.exec(
        "UPDATE items SET owner_id = $2, mail_id = NULL WHERE mail_id = $1",
        pqxx::params{ mailId, userId }).affected_rows());

    ClaimResult out{ ClaimResult::Status::Success, 1, gold, items, TotalPower(tx, userId) };
    tx.commit();
    return out;
}

ClaimResult Database::ClaimGlobalMail(uint64_t userId, uint64_t globalMailId)
{
    pqxx::work tx(conn_);

    pqxx::result g = tx.exec(
        "SELECT gold, item_count FROM global_mails WHERE global_mail_id = $1 AND expires_at > now()",
        pqxx::params{ globalMailId });
    if (g.empty()) return { ClaimResult::Status::NotFound };

    // PK(user_id, global_mail_id) 충돌 = 이미 받음
    if (tx.exec("INSERT INTO global_mail_claims(user_id, global_mail_id) VALUES($1, $2) ON CONFLICT DO NOTHING",
        pqxx::params{ userId, globalMailId }).affected_rows() == 0)
        return { ClaimResult::Status::AlreadyClaimed };

    const uint64_t gold = g[0][0].as<uint64_t>();
    const int items = g[0][1].as<int>();
    GiveReward(tx, userId, gold, items);

    ClaimResult out{ ClaimResult::Status::Success, 1, gold, items, TotalPower(tx, userId) };
    tx.commit();
    return out;
}

ClaimResult Database::ClaimAllMails(uint64_t userId)
{
    pqxx::work tx(conn_);
    ClaimResult out{ ClaimResult::Status::Success };

    // 개인 우편: 안 받은 것 전부 수령 처리 -> 아이템은 ANY로 한 번에 이동
    std::vector<uint64_t> mailIds;
    for (const auto& row : tx.exec(
        "UPDATE mails SET claimed_at = now() WHERE receiver_id = $1 AND claimed_at IS NULL "
        "RETURNING mail_id, gold",
        pqxx::params{ userId })) {
        mailIds.push_back(row[0].as<uint64_t>());
        out.gold += row[1].as<uint64_t>();
    }
    if (!mailIds.empty())
        out.itemCount = static_cast<int>(tx.exec(
            "UPDATE items SET owner_id = $2, mail_id = NULL WHERE mail_id = ANY($1)",
            pqxx::params{ mailIds, userId }).affected_rows());

    // 전체 우편: 이미 받은 건 ON CONFLICT로 빠지고, 새로 들어간 것만 보상 합산
    pqxx::row g = tx.exec(
        "WITH claimed AS ("
        "  INSERT INTO global_mail_claims(user_id, global_mail_id) "
        "  SELECT $1, global_mail_id FROM global_mails WHERE expires_at > now() "
        "  ON CONFLICT DO NOTHING RETURNING global_mail_id) "
        "SELECT count(*)::int, COALESCE(SUM(g.gold), 0)::bigint, COALESCE(SUM(g.item_count), 0)::int "
        "FROM claimed c JOIN global_mails g USING (global_mail_id)",
        pqxx::params{ userId }).one_row();

    out.mailCount = static_cast<int>(mailIds.size()) + g[0].as<int>();
    if (out.mailCount == 0) return { ClaimResult::Status::NotFound };

    const int newItems = g[2].as<int>();
    out.gold += g[1].as<uint64_t>();
    out.itemCount += newItems;
    GiveReward(tx, userId, out.gold, newItems);

    out.totalPower = TotalPower(tx, userId);
    tx.commit();
    return out;
}
