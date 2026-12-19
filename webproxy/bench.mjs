// Load driver for a disposable WEB deployment using the multiplexed WebSocket carrier.
// Read the plain or dd link secret from stdin. Requires Node.js 22+.
import {createHmac} from 'node:crypto';
import {readFileSync} from 'node:fs';
import {performance} from 'node:perf_hooks';
import {setTimeout as wait} from 'node:timers/promises';

const [origin, requested, hold = '30', concurrency = '32', echo = '0'] = process.argv.slice(2);
const base = new URL(origin);
const count = Number(requested);
const seconds = Number(hold);
const parallel = Number(concurrency);
const echoBytes = Number(echo);
if (base.protocol !== 'https:' || base.username || base.password || base.search || base.hash ||
    !Number.isSafeInteger(count) || count < 1 || count > 100000 ||
    !Number.isSafeInteger(seconds) || seconds < 1 || seconds > 3600 ||
    !Number.isSafeInteger(parallel) || parallel < 1 ||
    !Number.isSafeInteger(echoBytes) || echoBytes < 0 || echoBytes > 65536) {
  throw Error('Usage: node webproxy/bench.mjs https://TEST_HOST/ SESSIONS [HOLD_S] [CONCURRENCY] [ECHO_BYTES]');
}
const secret = readFileSync(0, 'utf8').trim();
if (!/^(?:dd)?[0-9a-f]{32}$/i.test(secret)) throw Error('Supply a plain or dd hexadecimal secret on stdin.');
const capability = createHmac('sha256', Buffer.from(secret, 'hex'))
  .update(`tdesktop-web-proxy-bridge-v1\n${base.hostname}`).digest('base64url');
const hello = Buffer.from('100000000000000101', 'hex');
const welcome = Buffer.from('1100000000000000', 'hex');
const sessions = [];
const setup = [], echoTimes = [];
const errors = {setup: 0, dropped: 0, echo: 0, cleanup: 0};
const expected = Buffer.alloc(echoBytes, 0x61);
let completed = 0;
let running = true;
let transferBytes = 0;

function headers(token) {
  return {Authorization: `Bearer ${token}`};
}

function request(url, options = {}) {
  return fetch(url, {...options, cache: 'no-store', redirect: 'error', signal: AbortSignal.timeout(15000)});
}

async function remove(api, token) {
  try {
    const response = await request(new URL('session', api), {method: 'DELETE', headers: headers(token)});
    if (response.status !== 204) errors.cleanup++;
    await response.body?.cancel();
  } catch {
    errors.cleanup++;
  }
}

function socketReady(socket) {
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(Error('WebSocket setup timeout')), 10000);
    function finish(callback) {
      clearTimeout(timer);
      callback();
    }
    socket.addEventListener('open', () => finish(resolve), {once: true});
    socket.addEventListener('error', () => finish(reject), {once: true});
    socket.addEventListener('close', () => finish(reject), {once: true});
  });
}

async function connect() {
  const start = performance.now();
  const bridge = new URL(base);
  bridge.searchParams.set('bridge', capability);
  const response = await request(bridge);
  const page = await response.text();
  const match = /const relayBase="([^"]+)",bootstrap="([\w-]{43})",carrierMode="websocket";/.exec(page);
  if (!response.ok || !match) throw Error('Bridge requires the multiplexed websocket carrier.');
  const relay = new URL(match[1]);
  if (relay.protocol !== 'https:' || relay.hostname !== base.hostname || relay.username || relay.password) {
    throw Error('Bridge changed the configured host.');
  }
  relay.port = base.port;
  const api = new URL('api/v1/', relay);
  const session = await request(new URL('session', api), {
    method: 'POST',
    headers: {...headers(match[2]), 'Content-Type': 'application/octet-stream'},
    body: hello,
  });
  const token = session.headers.get('X-Session-Token');
  const result = Buffer.from(await session.arrayBuffer());
  if (!session.ok || !token || !welcome.equals(result)) throw Error('Session was rejected.');
  const wsUrl = new URL('ws', api);
  wsUrl.protocol = 'wss:';
  const protocol = `tproxy-v1.${token}`;
  const socket = new WebSocket(wsUrl, protocol);
  socket.binaryType = 'arraybuffer';
  try {
    await socketReady(socket);
    if (socket.protocol !== protocol) throw Error('Unexpected WebSocket subprotocol.');
  } catch (error) {
    socket.close();
    await remove(api, token);
    throw error;
  }
  socket.addEventListener('close', () => {
    if (running) errors.dropped++;
  }, {once: true});
  setup.push(performance.now() - start);
  sessions.push({socket, api, token});
}

function sendEcho({socket}) {
  // Only enable synthetic payloads when this relay points to a TCP echo fixture.
  const payload = Buffer.alloc(16 + expected.length);
  payload.writeUInt32BE(0x01000001, 0);
  payload.writeUInt32BE(0x02000001, 8);
  payload.writeUInt32BE(expected.length, 12);
  expected.copy(payload, 16);
  return new Promise((resolve, reject) => {
    const start = performance.now();
    let received = 0;
    const timer = setTimeout(() => finish(Error('Echo timeout')), 10000);
    function finish(error) {
      clearTimeout(timer);
      socket.removeEventListener('message', receive);
      if (error) reject(error);
      else resolve(performance.now() - start);
    }
    function receive(event) {
      const batch = Buffer.from(event.data);
      for (let offset = 0; offset < batch.length;) {
        if (offset + 8 > batch.length) return finish(Error('Incomplete reply'));
        const head = batch.readUInt32BE(offset);
        const size = batch.readUInt32BE(offset + 4);
        const end = offset + 8 + size;
        if (end > batch.length) return finish(Error('Incomplete payload'));
        if (head === 0x02000001) {
          if (received + size > expected.length ||
              !batch.subarray(offset + 8, end).equals(expected.subarray(received, received + size))) {
            return finish(Error('Unexpected echo payload'));
          }
          received += size;
        }
        offset = end;
      }
      if (received === expected.length) finish();
    }
    socket.addEventListener('message', receive);
    try { socket.send(payload); } catch (error) { finish(error); }
  });
}

async function parallelFor(total, run) {
  let next = 0;
  await Promise.all(Array.from({length: Math.min(parallel, total)}, async () => {
    for (let index; (index = next++) < total;) await run(index);
  }));
}

function percentiles(values) {
  const sorted = values.toSorted((a, b) => a - b);
  return sorted.length ? [0.5, 0.95, 0.99].map(p => +sorted[Math.ceil(sorted.length * p) - 1].toFixed(2)) : [];
}

const start = performance.now();
await parallelFor(count, async () => {
  try { await connect(); } catch { errors.setup++; }
  if (++completed % 1000 === 0) console.error(`Attempted ${completed}/${count}, opened ${sessions.length}`);
});
const rampSeconds = (performance.now() - start) / 1000;
const echoStart = performance.now();
if (echoBytes) {
  await parallelFor(sessions.length, async i => {
    try {
      echoTimes.push(await sendEcho(sessions[i]));
      transferBytes += echoBytes;
    } catch {
      errors.echo++;
    }
  });
}
const echoSeconds = (performance.now() - echoStart) / 1000;
await wait(seconds * 1000);
running = false;
await parallelFor(sessions.length, async i => {
  const {socket, api, token} = sessions[i];
  socket.close();
  await remove(api, token);
});
console.log(JSON.stringify({
  requested: count, connected: sessions.length, retained: sessions.length - errors.dropped,
  rampSeconds: +rampSeconds.toFixed(3), errors, setupMsP50P95P99: percentiles(setup),
  echoMsP50P95P99: percentiles(echoTimes), echoMiBPerSecond: +(transferBytes / echoSeconds / 1048576).toFixed(2),
}, null, 2));
if (Object.values(errors).some(Boolean)) process.exitCode = 1;
