-- 거래 부하 테스트용 유저/아이템 준비
-- 사용: psql -d content_dev -v users=20 -v items=100 -f loadtest/seed.sql
--   users = PAIRS * 2, items = 1인당 아이템 개수
--
-- 이름 kt0001 ~ kt{users}. 다시 실행하면 골드/아이템을 초기 상태로 되돌림

INSERT INTO users (user_name, gold)
SELECT 'kt' || lpad(i::text, 4, '0'), 100000
FROM generate_series(1, :users) AS i
ON CONFLICT (user_name) DO UPDATE SET gold = 100000;

DELETE FROM items
WHERE owner_id IN (SELECT user_id FROM users WHERE user_name ~ '^kt[0-9]{4}$');

-- 1인당 아이템 :items개
INSERT INTO items (owner_id)
SELECT u.user_id
FROM users u, generate_series(1, :items)
WHERE u.user_name ~ '^kt[0-9]{4}$';
