// content-server 거래 부하 테스트 (k6 + 공식 TCP 확장 k6/x/tcp, k6 v1.2.0+)
//
// VU 2개가 한 쌍: 홀수 VU = 요청자, 짝수 VU = 수락자.
// 쌍마다 "요청 → 수락 → 골드/아이템 제시 → 둘 다 ok → DB 트랜잭션"을 DURATION 동안 반복.
//
// 실행 순서
//   1) psql -d content_dev -v users=20 -v items=100 -f loadtest/seed.sql   (users = PAIRS * 2)
//   2) psql -d content_dev -f loadtest/verify.sql                          (부하 전 합계 기록)
//   3) 서버 실행
//   4) k6 run -e PAIRS=10 -e DURATION=30 -e OFFER=all loadtest/trade.js
//   5) psql -d content_dev -f loadtest/verify.sql                          (부하 후 합계가 2)와 같아야 함)
//
// 환경변수: HOST(127.0.0.1) PORT(5050) PAIRS(50) DURATION(초, 60)
//   OFFER=one : 아이템을 50% 확률로 하나만 올림 (기본)
//   OFFER=all : 가진 아이템 전부 올림 (/t item all) → 거래마다 양쪽 아이템 전체가 오감

import { Socket } from 'k6/x/tcp';
import { setTimeout, clearTimeout } from 'k6/timers';
import { Trend, Counter } from 'k6/metrics';
import exec from 'k6/execution';

const HOST = __ENV.HOST || '127.0.0.1';
const PORT = Number(__ENV.PORT || 5050);
const PAIRS = Number(__ENV.PAIRS || 50);        // 서버 세션 풀이 1000이라 최대 500
const DURATION = Number(__ENV.DURATION || 60);
const OFFER = __ENV.OFFER || 'one';             // 'one' | 'all'

export const options = {
  scenarios: {
    trade: {
      executor: 'per-vu-iterations',
      vus: PAIRS * 2,
      iterations: 1,                            // VU 하나 = 접속 하나를 DURATION 동안 유지
      maxDuration: `${DURATION + 60}s`,
    },
  },
  thresholds: {
    server_errors: ['count==0'],                // 서버가 "server error"를 한 번이라도 보내면 실패
    trades_ok: ['count>0'],
  },
};

const tradeDuration = new Trend('trade_duration', true); // 요청 → "trade complete!" (요청자 기준)
const tradesOk = new Counter('trades_ok');
const tradesFailed = new Counter('trades_failed');     // DB가 거절 (NoGold / NotOwned)
const tradesCanceled = new Counter('trades_canceled');
const tradeTimeouts = new Counter('trade_timeouts');
const serverErrors = new Counter('server_errors');

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const nameOf = (vu) => 'kt' + String(vu).padStart(4, '0');   // kt0001 (서버 닉네임 3~9자)

// ---------------------------------------------------------------
// 패킷: [size u16 LE (헤더 포함)][id u16 LE][message]
// 보내는 명령은 전부 ASCII라 바이트 = 문자
// ---------------------------------------------------------------
function encode(text) {
  const size = 4 + text.length;
  const buf = new ArrayBuffer(size);
  const b = new Uint8Array(buf);
  b[0] = size & 0xff;
  b[1] = size >> 8;
  for (let i = 0; i < text.length; i++) b[4 + i] = text.charCodeAt(i) & 0x7f;
  return buf;
}

class Client {
  constructor(name, role) {
    this.name = name;
    this.role = role;                   // 'req' | 'acc' (로그용)
    this.pending = new Uint8Array(0);   // 아직 패킷 하나가 안 된 바이트
    this.inbox = [];                    // 아무도 안 기다리던 메시지
    this.waiter = null;
    this.closed = false;

    this.t0 = Date.now();               // 로그 시각 기준 (VU 시작)
    this.end = Infinity;                // 테스트 종료 시각 (이후 타임아웃은 "after end"로 표시)
    this.history = [];                  // 최근 보낸(>>)/받은(<<) 메시지

    this.sock = new Socket({ tags: { test: 'trade' } });
    this.sock.on('data', (chunk) => this.onData(chunk));
    this.sock.on('close', () => { this.closed = true; this.wake(null); });
    this.sock.on('error', (e) => console.error(`[${name}] socket error: ${e}`));
  }

  connect() { return this.sock.connect(PORT, HOST); }
  send(text) { this.note('>>', text); return this.sock.write(encode(text)); }
  close() { this.sock.destroy(); }

  elapsed() { return ((Date.now() - this.t0) / 1000).toFixed(2) + 's'; }

  note(dir, text) {
    this.history.push(`${this.elapsed()} ${dir} ${text.replace(/\n/g, ' | ').slice(0, 100)}`);
    if (this.history.length > 12) this.history.shift();
  }

  // 무엇을 기다리다 멈췄는지 + 최근 주고받은 메시지 출력
  dump(tag, what) {
    const late = Date.now() > this.end ? ' (after end)' : '';
    console.warn(`[${tag}] ${this.name}/${this.role} @${this.elapsed()}${late} waiting for: ${what}\n    `
      + this.history.join('\n    '));
  }

  // TCP는 경계가 없어서 패킷이 붙거나 잘려서 옴 → 쌓아두고 size만큼씩 자름
  onData(chunk) {
    const buf = new Uint8Array(this.pending.length + chunk.length);
    buf.set(this.pending, 0);
    buf.set(chunk, this.pending.length);

    let off = 0;
    while (buf.length - off >= 4) {
      const size = buf[off] | (buf[off + 1] << 8);
      if (size < 4) { console.error(`[${this.name}] bad packet size ${size}`); this.close(); return; }
      if (buf.length - off < size) break;

      let text = '';
      for (let i = off + 4; i < off + size; i++) text += String.fromCharCode(buf[i]);
      off += size;
      this.deliver(text);
    }
    this.pending = buf.slice(off);
  }

  deliver(text) {
    this.note('<<', text);
    if (text === 'server error') serverErrors.add(1);

    if (this.waiter && this.waiter.match(text)) {
      const w = this.waiter;
      this.waiter = null;
      clearTimeout(w.timer);
      w.resolve(text);
      return;
    }
    this.inbox.push(text);
    if (this.inbox.length > 200) this.inbox.shift();
  }

  // match에 맞는 첫 메시지를 기다림. 맞는 것만 꺼내고 나머지는 inbox에 남김. 시간 초과면 null
  waitFor(match, ms) {
    const i = this.inbox.findIndex(match);
    if (i !== -1) return Promise.resolve(this.inbox.splice(i, 1)[0]);
    if (this.closed) return Promise.resolve(null);

    return new Promise((resolve) => {
      const timer = setTimeout(() => { this.waiter = null; resolve(null); }, ms);
      this.waiter = { match, resolve, timer };
    });
  }

  wake(v) {
    if (!this.waiter) return;
    const w = this.waiter;
    this.waiter = null;
    clearTimeout(w.timer);
    w.resolve(v);
  }

  // keep에 해당하지 않는 지난 메시지 버림 (이전 라운드 잔여물 정리)
  drain(keep = () => false) { this.inbox = this.inbox.filter(keep); }
}

// ---------------------------------------------------------------
// 거래 단계
// ---------------------------------------------------------------

// /i 결과에서 골드와 아이템 id 추출
async function inventory(c) {
  await c.send('/i');
  const t = await c.waitFor((x) => x.startsWith('gold: ') || x === 'server error', 5000);
  if (!t || !t.startsWith('gold: ')) return { gold: 0, items: [] };

  const gold = Number(/^gold: (\d+)/.exec(t)[1]);
  const items = [];
  const re = /id=(\d+)/g;
  let m;
  while ((m = re.exec(t)) !== null) items.push(m[1]);
  return { gold, items };
}

// 골드는 항상, 아이템은 OFFER에 따라 (all: 전부 / one: 50% 확률로 하나) 올리고 ok
async function makeOffer(c, inv) {
  if (inv.gold > 0) {
    const g = 1 + Math.floor(Math.random() * Math.min(inv.gold, 100));
    await c.send(`/t gold ${g}`);
  }
  if (OFFER === 'all') {
    await c.send('/t item all');                // /i 결과는 256바이트에서 잘려서 id를 다 알 수 없음
  }
  else if (inv.items.length > 0 && Math.random() < 0.5) {
    const id = inv.items[Math.floor(Math.random() * inv.items.length)];
    await c.send(`/t item ${id}`);
  }
  await c.send('/t ok');
}

// 결과가 나올 때까지 대기. 상대가 제시를 바꿔 내 ok가 풀리면 다시 ok
// 'ok' | 'failed' | 'canceled' | null(시간 초과)
//
// okPending: 보낸 ok가 아직 반영 안 됨. 내 ok가 처리되기 전에 만들어진 거래방 갱신을 보고
// ok를 또 보내면, 그 중복 ok가 거래 종료 후에 "/t ok" = "ok라는 유저에게 거래 요청"으로
// 해석돼 다음 라운드를 꼬이게 함 → 내 [OK]를 한 번 확인하기 전엔 다시 보내지 않음
async function settle(c, me) {
  let okPending = true;                         // makeOffer가 방금 ok를 보냄
  const deadline = Date.now() + 10000;
  while (Date.now() < deadline) {
    const t = await c.waitFor((x) =>
      x.startsWith('-- trade --') || x === 'trade complete!' ||
      x.startsWith('trade failed') || x.startsWith('trade canceled'),
      deadline - Date.now());

    if (t === null) return null;
    if (t === 'trade complete!') return 'ok';
    if (t.startsWith('trade failed')) return 'failed';
    if (t.startsWith('trade canceled')) return 'canceled';
    // 거래방 갱신
    if (t.indexOf(me + ' [OK]') !== -1) okPending = false;      // 내 ok 반영 확인
    else if (!okPending) {                                       // 반영됐던 ok가 상대 변경으로 풀림
      okPending = true;
      await c.send('/t ok');
    }
  }
  return null;
}

async function recover(c, what) {
  c.dump('TIMEOUT', what);
  tradeTimeouts.add(1);
  await c.send('/x');
  await sleep(300);
  c.drain();
}

async function requesterRound(c, me, partner) {
  c.drain();
  const inv = await inventory(c);

  const start = Date.now();
  await c.send(`/t ${partner}`);
  const r = await c.waitFor((x) =>
    x.startsWith('Trade Connect') || x.startsWith('trade rejected') ||
    x.startsWith('trade canceled') || x === 'no such user' || x.startsWith('already trading'), 10000);

  if (r === null) return recover(c, `connect reply to "/t ${partner}"`);
  if (r.startsWith('already trading')) {        // 이전 요청이 남아 있음 → 정리 후 재시도
    await c.send('/x');
    await sleep(300);
    return;
  }
  if (!r.startsWith('Trade Connect')) { await sleep(200); return; }   // 상대 로그인 전 / 거절 → 재시도

  await makeOffer(c, inv);
  const res = await settle(c, me);

  if (res === 'ok') { tradesOk.add(1); tradeDuration.add(Date.now() - start); return; }
  if (res === 'canceled') { tradesCanceled.add(1); return; }
  if (res === 'failed') tradesFailed.add(1);
  else { c.dump('TIMEOUT', 'trade result (settle)'); tradeTimeouts.add(1); }

  await c.send('/x');            // 실패/시간 초과 정리는 요청자만 (양쪽이 동시에 /x 하면 다음 라운드가 꼬임)
  await sleep(300);
}

async function acceptorRound(c, me, partner) {
  c.drain((x) => x.startsWith('Request Trade '));   // 이미 와 있는 요청은 남김
  const inv = await inventory(c);

  const req = await c.waitFor((x) => x.startsWith('Request Trade ' + partner), 10000);
  if (req === null) {            // 요청자가 느리거나 멈춤 → 다시 대기 (카운트 안 함, 로그만)
    c.dump('WAIT', `"Request Trade ${partner}"`);
    return;
  }

  await c.send(`/t ${partner}`);
  const ok = await c.waitFor((x) =>
    x.startsWith('Trade Connect') || x.startsWith('trade canceled') || x === 'no such user', 5000);
  if (ok === null) return recover(c, `connect reply to accept "/t ${partner}"`);
  if (!ok.startsWith('Trade Connect')) return;

  await makeOffer(c, inv);
  const res = await settle(c, me);   // 지표는 요청자가 기록
  if (res === null) c.dump('STALL', 'trade result (settle)');
}

// ---------------------------------------------------------------

export default async function () {
  const vu = exec.vu.idInTest;            // 1부터
  const isRequester = vu % 2 === 1;
  const me = nameOf(vu);
  const partner = nameOf(isRequester ? vu + 1 : vu - 1);

  const c = new Client(me, isRequester ? 'req' : 'acc');
  await c.connect();

  await c.send('/n ' + me);
  const login = await c.waitFor((x) =>
    (x.startsWith('NICK ') && x.endsWith(' ' + me)) ||
    x === 'already online' || x === 'invalid name' || x === 'server error', 10000);
  if (!login || !login.startsWith('NICK ')) {
    console.error(`[${me}] login failed: ${login}`);
    c.close();
    return;
  }

  const end = Date.now() + DURATION * 1000;
  c.end = end;
  while (Date.now() < end && !c.closed) {
    if (isRequester) await requesterRound(c, me, partner);
    else await acceptorRound(c, me, partner);
  }

  c.close();
}
