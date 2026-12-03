-- 로컬 개발용 스키마 (Database.cpp의 쿼리 기준). 여러 번 실행해도 안전
-- power 기본값 100은 추정값: 서버 PC DB와 다르면 맞춰서 수정

CREATE TABLE IF NOT EXISTS users (
    user_id    BIGSERIAL PRIMARY KEY,
    user_name  TEXT   NOT NULL UNIQUE,
    gold       BIGINT NOT NULL DEFAULT 0 CHECK (gold >= 0)
);

CREATE TABLE IF NOT EXISTS items (
    item_id        BIGSERIAL PRIMARY KEY,
    owner_id       BIGINT REFERENCES users(user_id),
    enhance_level  INT NOT NULL DEFAULT 0,
    power          INT NOT NULL DEFAULT 100
);
CREATE INDEX IF NOT EXISTS items_owner_idx ON items(owner_id);

CREATE TABLE IF NOT EXISTS friendships (
    user_id    BIGINT NOT NULL REFERENCES users(user_id),
    friend_id  BIGINT NOT NULL REFERENCES users(user_id),
    status     TEXT   NOT NULL DEFAULT 'PENDING'
               CHECK (status IN ('PENDING', 'ACCEPTED', 'BLOCKED')),
    PRIMARY KEY (user_id, friend_id)
);
CREATE INDEX IF NOT EXISTS friendships_friend_idx ON friendships(friend_id);
