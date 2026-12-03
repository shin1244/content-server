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

-- ---- 우편 ----
-- 우편 상태는 DB에만 있음 (샤드 메모리에 없음). 수령/중복 방지는 조건부 UPDATE와 PK가 맡음

-- 개인 우편. claimed_at IS NULL = 아직 안 받음
CREATE TABLE IF NOT EXISTS mails (
    mail_id      BIGSERIAL PRIMARY KEY,
    sender_id    BIGINT NOT NULL REFERENCES users(user_id),
    receiver_id  BIGINT NOT NULL REFERENCES users(user_id),
    body         TEXT   NOT NULL,
    gold         BIGINT NOT NULL DEFAULT 0 CHECK (gold >= 0),
    sent_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    claimed_at   TIMESTAMPTZ
);
CREATE INDEX IF NOT EXISTS mails_unclaimed_idx ON mails(receiver_id) WHERE claimed_at IS NULL;

-- 첨부 아이템: 우편에 실려 있는 동안 owner_id = NULL, mail_id = 우편
-- → 거래/강화/인벤토리의 owner_id 검사에 자동으로 걸려서 쓸 수 없음
ALTER TABLE items ADD COLUMN IF NOT EXISTS mail_id BIGINT REFERENCES mails(mail_id);

-- 아이템은 항상 유저 또는 우편 중 정확히 한 곳에 있음
-- (기존 DB에 owner_id IS NULL 아이템이 있으면 추가 실패: 먼저 확인)
DO $$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM pg_constraint WHERE conname = 'items_one_place') THEN
        ALTER TABLE items ADD CONSTRAINT items_one_place
            CHECK ((owner_id IS NULL) <> (mail_id IS NULL));
    END IF;
END $$;

-- 우편 하나에 아이템 최대 1개 + 수령 시 WHERE mail_id = $1 조회용
CREATE UNIQUE INDEX IF NOT EXISTS items_mail_uniq ON items(mail_id) WHERE mail_id IS NOT NULL;

-- 전체 우편. 아이템은 미리 만들지 않고 받을 때 item_count개 생성
-- 발송은 SQL로 INSERT (게임 내 관리자 명령 없음)
CREATE TABLE IF NOT EXISTS global_mails (
    global_mail_id  BIGSERIAL PRIMARY KEY,
    body            TEXT   NOT NULL,
    gold            BIGINT NOT NULL DEFAULT 0 CHECK (gold >= 0),
    item_count      INT    NOT NULL DEFAULT 0 CHECK (item_count >= 0),
    sent_at         TIMESTAMPTZ NOT NULL DEFAULT now(),
    expires_at      TIMESTAMPTZ NOT NULL
);

-- 받은 사람만 기록. PK 충돌(ON CONFLICT DO NOTHING → 0행) = 이미 받음
CREATE TABLE IF NOT EXISTS global_mail_claims (
    user_id         BIGINT NOT NULL REFERENCES users(user_id),
    global_mail_id  BIGINT NOT NULL REFERENCES global_mails(global_mail_id),
    claimed_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (user_id, global_mail_id)
);
