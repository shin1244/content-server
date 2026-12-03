-- 부하 전/후에 한 번씩 실행해서 비교
-- 거래는 골드와 아이템을 "옮기기만" 하므로 테스트 유저 전체 합계는 변하면 안 됨
-- (테스트 중 일반 채팅을 안 해서 보상 골드/드랍도 없음)

-- 1) 골드 총합 그대로? 음수 없음?
SELECT count(*)  AS users,
       sum(gold) AS total_gold,
       min(gold) AS min_gold
FROM users
WHERE user_name ~ '^kt[0-9]{4}$';

-- 2) 아이템 개수/전투력 총합 그대로? (복사되거나 사라지면 달라짐)
SELECT count(*)   AS items,
       sum(power) AS total_power
FROM items i
JOIN users u ON u.user_id = i.owner_id
WHERE u.user_name ~ '^kt[0-9]{4}$';

-- 3) 주인도 우편도 없는 아이템 (0이어야 함. 우편에 실린 아이템은 owner_id가 NULL)
SELECT count(*) AS orphan_items
FROM items
WHERE owner_id IS NULL AND mail_id IS NULL;
