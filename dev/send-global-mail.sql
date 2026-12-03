-- 전체 우편 발송 (게임 내 관리자 명령 대신 운영자가 직접 실행)
-- 사용: psql -d content_dev -v "body=maintenance reward" -v gold=1000 -v items=1 -v days=7 -f dev/send-global-mail.sql
--   items = 받을 때 새로 만들어 줄 아이템 개수, days = 만료까지 일수

INSERT INTO global_mails (body, gold, item_count, expires_at)
VALUES (:'body', :gold, :items, now() + make_interval(days => :days))
RETURNING global_mail_id, expires_at;
