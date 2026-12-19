(() => {
  "use strict";

  const MAX_BATCH = 2 * 1024 * 1024;
  const MAX_PAYLOAD = 1024 * 1024;
  const MAX_BUFFERED = 32 * 1024 * 1024;
  const LANES = carrierMode.endsWith("-lanes");
  const SOCKETS = carrierMode.startsWith("websocket");
  const CLOSE = 3;
  const OPEN = 1;
  const HELLO = 16;
  const lanemap = new Map();
  const closedIDs = new Set();
  const transport = new AbortController();
  const firstFrames = [];
  let port, token, opening, closed, queuedBytes = 0, queuedItems = 0;

  const nonce = /^#android=([A-Za-z0-9_-]{43})$/.exec(location.hash)?.[1];
  let diagnosticSent = false;
  function diagnostic(code) {
    if (diagnosticSent || token || closed) return;
    diagnosticSent = true;
    try {
      fetch(relayBase + "api/v1/diagnostic", options("POST", bootstrap, null,
        {"X-Bridge-Error": code}, undefined, true)).catch(() => {});
    } catch (error) {}
  }
  addEventListener("error", () => diagnostic("error"), {once: true});
  history.replaceState(null, "", location.pathname);

  function frames(buffer) {
    if (buffer.byteLength > MAX_BATCH) throw Error("Oversized frame batch");
    const view = new DataView(buffer);
    const result = [];
    let offset = 0;
    while (offset < view.byteLength) {
      if (view.byteLength - offset < 8 || result.length === 4096) throw Error("Incomplete frame");
      const length = view.getUint32(offset + 4);
      const end = offset + 8 + length;
      if (length > MAX_PAYLOAD || end > view.byteLength) throw Error("Invalid frame length");
      result.push({
        type: view.getUint8(offset),
        id: view.getUint32(offset) & 0x00ffffff,
        bytes: !offset && end === buffer.byteLength ? buffer : buffer.slice(offset, end),
      });
      offset = end;
    }
    if (!result.length) throw Error("Empty frame batch");
    return result;
  }

  function report(state) {
    if (port && !closed) port.postMessage({t: "status", state});
  }

  function traffic(up, down) {
    if (port && !closed) port.postMessage({t: "traffic", up, down});
  }

  function options(method, credential, body, headers = {}, signal, keepalive = false) {
    const opts = {
      method, mode: "same-origin", credentials: "omit", cache: "no-store",
      redirect: "error", referrerPolicy: "no-referrer", signal, keepalive,
      headers: {Authorization: "Bearer " + credential, ...headers},
    };
    if (body) {
      opts.body = body;
      opts.headers["Content-Type"] = "application/octet-stream";
    }
    return opts;
  }

  function stopLane(lane) {
    if (lane.done) return;
    lane.done = true;
    clearTimeout(lane.next);
    clearTimeout(lane.handshake);
    lane.abort?.abort();
    try {lane.socket?.close();} catch (error) {}
    queuedBytes -= lane.bytes;
    queuedItems -= lane.queue.length;
    lane.queue.length = 0;
    lane.bytes = 0;
    lanemap.delete(lane.id);
    if (lane.id) {
      closedIDs.add(lane.id);
      if (closedIDs.size > 4096) closedIDs.delete(closedIDs.values().next().value);
    }
  }

  function finish(failed) {
    if (closed) return;
    if (failed) {
      try {
        report("failed");
        port?.postMessage({t: "close"});
      } catch (error) {}
    }
    firstFrames.length = 0;
    closed = true;
    transport.abort();
    for (const lane of lanemap.values()) stopLane(lane);
    try {port?.close();} catch (error) {}
    if (token) fetch(relayBase + "api/v1/session", options("DELETE", token, null, {}, undefined, true)).catch(() => {});
  }

  async function http(endpoint, method, credential, body, headers, laneAbort) {
    const deadline = Date.now() + 90000;
    let delay = 250;
    while (!closed && !laneAbort?.aborted) {
      const current = new AbortController();
      const cancel = () => current.abort();
      transport.signal.addEventListener("abort", cancel, {once: true});
      laneAbort?.addEventListener("abort", cancel, {once: true});
      const remaining = deadline - Date.now();
      if (remaining <= 0) {
        transport.signal.removeEventListener("abort", cancel);
        laneAbort?.removeEventListener("abort", cancel);
        break;
      }
      const timer = setTimeout(cancel, Math.min(35000, remaining));
      let wait = delay;
      try {
        const response = await fetch(relayBase + "api/v1/" + endpoint,
          options(method, credential, body, headers, current.signal));
        // Retry only replayable HTTP operations, never an established WebSocket.
        if (![429, 502, 503, 504, 520, 521, 522, 523, 524].includes(response.status)) {
          const data = await response.arrayBuffer();
          if (data.byteLength > MAX_BATCH) throw Error("Oversized response");
          return {response, data};
        }
        response.body?.cancel().catch(() => {});
        const retryAfter = response.headers.get("Retry-After");
        if (retryAfter && /^\d+$/.test(retryAfter)) wait = Math.max(100, Math.min(30000, 1000 * Number(retryAfter)));
      } catch (error) {
        if (closed || laneAbort?.aborted) throw error;
      } finally {
        clearTimeout(timer);
        transport.signal.removeEventListener("abort", cancel);
        laneAbort?.removeEventListener("abort", cancel);
      }
      wait += Math.floor(Math.random() * Math.min(500, wait / 2));
      if (Date.now() + wait >= deadline) break;
      report("reconnecting");
      await new Promise(resolve => setTimeout(resolve, wait));
      delay = Math.min(delay * 2, 5000);
    }
    throw Error("Carrier request failed");
  }

  function deliver(data, lane) {
    const received = data.byteLength;
    for (const frame of frames(data)) {
      if (LANES && frame.id !== lane.id) throw Error("Cross-lane frame");
      if (LANES && frame.type === CLOSE) lane.remoteClose = true;
      if (!frame.id || !closedIDs.has(frame.id)) port.postMessage(frame.bytes, [frame.bytes]);
    }
    traffic(0, received);
  }

  function ensureLane(id) {
    if (!lanemap.has(id)) lanemap.set(id, {
      id, bytes: 0, queue: [], sequence: 1n, cursor: "0", next: null,
      sending: false, polling: false, done: false, abort: new AbortController(),
    });
    return lanemap.get(id);
  }

  function dequeue(lane) {
    let count = 0, size = 0;
    while (count < lane.queue.length && count < 4096 && size + lane.queue[count].byteLength <= MAX_BATCH) {
      size += lane.queue[count++].byteLength;
    }
    if (!count) throw Error("Frame exceeds batch size");
    if (count === 1) return {body: lane.queue[0], count, size};
    const bytes = new Uint8Array(size);
    for (let i = 0, offset = 0; i < count; ++i) {
      bytes.set(new Uint8Array(lane.queue[i]), offset);
      offset += lane.queue[i].byteLength;
    }
    return {body: bytes.buffer, count, size};
  }

  function acknowledged(lane, batch) {
    if (lane.done) return;
    lane.queue.splice(0, batch.count);
    lane.bytes -= batch.size;
    queuedBytes -= batch.size;
    queuedItems -= batch.count;
    traffic(batch.size, 0);
  }

  function laneHeader(lane) {
    return LANES ? {"X-Lane-ID": String(lane.id)} : {};
  }

  async function pollLane(lane) {
    if (lane.polling || lane.done) return;
    lane.polling = true;
    try {
      while (!closed && !lane.done) {
        const {response, data} = await http("down", "POST", token, null,
          {...laneHeader(lane), "X-Down-Cursor": lane.cursor}, lane.abort.signal);
        if (lane.done || closed) return;
        const cursor = response.headers.get("X-Down-Cursor") ?? "";
        if (response.status === 200 && /^\d{1,20}$/.test(cursor) && BigInt(cursor) === BigInt(lane.cursor) + 1n) {
          deliver(data, lane);
          lane.cursor = cursor;
        } else if (response.status !== 204 || cursor !== lane.cursor || data.byteLength) {
          throw Error("Downstream poll rejected");
        }
        if (response.headers.get("X-Lane-Closed") === "1") {
          stopLane(lane);
          return;
        }
      }
    } catch (error) {
      if (!closed && !lane.done) finish(true);
    }
  }

  async function postLane(lane) {
    if (lane.sending || lane.done) return;
    lane.sending = true;
    try {
      while (lane.queue.length && !closed && !lane.done) {
        const batch = dequeue(lane);
        const sequence = String(lane.sequence);
        const {response, data} = await http("up", "POST", token, batch.body,
          {...laneHeader(lane), "X-Up-Seq": sequence}, lane.abort.signal);
        if (lane.done || closed) return;
        if (response.status !== 204 || response.headers.get("X-Up-Ack") !== sequence || data.byteLength)
          throw Error("Uplink rejected");
        acknowledged(lane, batch);
        ++lane.sequence;
        if (!lane.polling) pollLane(lane);
      }
    } catch (error) {
      if (!closed && !lane.done) finish(true);
    } finally {
      lane.sending = false;
    }
  }

  function localClose(id) {
    const frame = new ArrayBuffer(8);
    new DataView(frame).setUint32(0, (CLOSE << 24) | id);
    port.postMessage(frame, [frame]);
  }

  function socketFailed(lane) {
    if (closed || lane.done) return;
    if (!LANES || !lane.id || !lane.connected) return finish(true);
    // A failed media lane must not disconnect unrelated API or download lanes.
    if (!lane.localClose && !lane.remoteClose) localClose(lane.id);
    stopLane(lane);
  }

  function socketLane(lane) {
    if (lane.socket) return lane.connection;
    const url = relayBase.replace(/^https:/, "wss:") + "api/v1/ws";
    const protocol = LANES ? "tproxy-lane-v1." + token + "." + lane.id : "tproxy-v1." + token;
    const socket = lane.socket = new WebSocket(url, protocol);
    socket.binaryType = "arraybuffer";
    lane.connection = new Promise((resolve, reject) => {
      const timeout = lane.handshake = setTimeout(() => {
        reject(Error("WebSocket handshake timeout"));
        socketFailed(lane);
      }, 12000);
      socket.addEventListener("open", () => {
        clearTimeout(timeout);
        if (closed || lane.done) {socket.close(); return;}
        if (socket.protocol !== protocol) {
          reject(Error("WebSocket protocol mismatch"));
          socketFailed(lane);
          return;
        }
        lane.connected = true;
        resolve();
        flushSocket(lane);
      }, {once: true});
      socket.addEventListener("message", event => {
        try {
          if (!closed && !lane.done) deliver(event.data, lane);
        } catch (error) {
          finish(true);
        }
      });
      socket.addEventListener("close", () => {
        clearTimeout(timeout);
        if (!lane.connected) reject(Error("WebSocket handshake failed"));
        socketFailed(lane);
      }, {once: true});
    });
    return lane.connection;
  }

  function flushSocket(lane) {
    if (lane.done || closed || lane.socket.readyState !== WebSocket.OPEN) return;
    try {
      while (lane.queue.length && lane.socket.bufferedAmount < MAX_BATCH) {
        const batch = dequeue(lane);
        lane.socket.send(batch.body);
        acknowledged(lane, batch);
      }
      if (lane.queue.length && !lane.next) {
        lane.next = setTimeout(() => {lane.next = null; flushSocket(lane);}, 25);
      }
    } catch (error) {
      socketFailed(lane);
    }
  }

  function queuedTotal() {
    let total = queuedBytes;
    for (const lane of lanemap.values()) total += lane.socket?.bufferedAmount || 0;
    return total;
  }

  function queueCarrier(frame) {
    const id = LANES ? frame.id : 0;
    if (id && closedIDs.has(id)) return;
    if (SOCKETS && LANES && !id) return; // No lane-zero WebSocket in v1.
    const lane = ensureLane(id);
    if (id && !lane.socket && !lane.sending && !lane.polling && !lane.queue.length && frame.type !== OPEN) {
      if (!lane.connected && lane.sequence === 1n) stopLane(lane);
      return;
    }
    if (frame.type === CLOSE && id) lane.localClose = true;
    if (frame.bytes.byteLength + queuedTotal() > MAX_BUFFERED || queuedItems >= 16384 ||
        (id && (lane.bytes + frame.bytes.byteLength + (lane.socket?.bufferedAmount || 0) > 8 * 1024 * 1024 ||
        lane.queue.length >= 1024))) {
      if (SOCKETS && id) return socketFailed(lane);
      throw Error("Carrier queue full");
    }
    lane.queue.push(frame.bytes);
    lane.bytes += frame.bytes.byteLength;
    queuedBytes += frame.bytes.byteLength;
    ++queuedItems;
    if (!SOCKETS) postLane(lane);
    else if (!lane.socket) {
      try {socketLane(lane).catch(() => socketFailed(lane));}
      catch (error) {socketFailed(lane);}
    }
    else flushSocket(lane);
  }

  async function open(first) {
    try {
      report("connecting");
      const {response, data} = await http("session", "POST", bootstrap, first, {});
      if (response.status !== 200 || response.headers.get("X-Carrier-Mode") !== carrierMode)
        throw Error("Session rejected");
      token = response.headers.get("X-Session-Token");
      if (!/^[A-Za-z0-9_-]{43}$/.test(token || "")) throw Error("Invalid session token");
      const welcome = new DataView(data);
      if (data.byteLength !== 8 || welcome.getUint32(0) !== 0x11000000 || welcome.getUint32(4) !== 0)
        throw Error("Invalid WELCOME");
      if (closed) {
        fetch(relayBase + "api/v1/session", options("DELETE", token, null, {}, undefined, true)).catch(() => {});
        return;
      }
      if (SOCKETS && !LANES) await socketLane(ensureLane(0));
      if (closed) return;
      for (const frame of frames(data)) port.postMessage(frame.bytes, [frame.bytes]);
      for (const frame of firstFrames.splice(0)) {
        queuedBytes -= frame.bytes.byteLength;
        --queuedItems;
        queueCarrier(frame);
      }
      report("connected");
      if (!SOCKETS) pollLane(ensureLane(0));
    } catch (error) {
      finish(true);
    }
  }

  function onMessage(value) {
    if (closed) return;
    if (value?.t === "close") {
      finish(false);
      return;
    }
    if (ArrayBuffer.isView(value)) {
      value = value.buffer.slice(value.byteOffset, value.byteOffset + value.byteLength);
    }
    if (!(value instanceof ArrayBuffer)) return;
    try {
      const batch = frames(value);
      if (!opening) {
        if (batch.length !== 1 || batch[0].type !== HELLO || batch[0].id) throw Error("HELLO required");
        opening = true;
        open(value);
      } else {
        for (const frame of batch) {
          if (token) queueCarrier(frame);
          else {
            if (frame.bytes.byteLength + queuedBytes > MAX_BUFFERED || queuedItems >= 16384) throw Error("Queue full");
            firstFrames.push(frame);
            queuedBytes += frame.bytes.byteLength;
            ++queuedItems;
          }
        }
      }
    } catch (error) {
      finish(true);
    }
  }

  function attach(channel) {
    port = channel;
    channel.onmessage = event => onMessage(event.data);
    channel.start();
    setTimeout(() => { if (!opening && !closed) diagnostic("timeout"); }, 4000);
  }

  addEventListener("message", event => {
    if (port || closed || event.source !== parent || event.ports.length !== 1 ||
        event.data?.t !== "tproxy-init" || event.data.v !== 1 || Object.keys(event.data).length !== 2) return;
    let source;
    try {source = new URL(event.origin);} catch (error) {return;}
    if (source.protocol === "http:" && source.hostname === "127.0.0.1" &&
        source.port && source.origin === event.origin) attach(event.ports[0]);
  });

  const native = globalThis.TelegramWebProxy;
  if (nonce && (!native || typeof native.postMessage !== "function")) diagnostic("missing");
  if (nonce && native && typeof native.postMessage === "function") {
    const channel = {
      start() {},
      close() {native.onmessage = null;},
      postMessage(value) {
        native.postMessage(value instanceof ArrayBuffer ? value : JSON.stringify(value));
      },
    };
    attach(channel);
    native.onmessage = event => {
      let value = event.data;
      if (typeof value === "string") {
        try {value = JSON.parse(value);} catch (error) {return;}
      }
      if (channel.onmessage) channel.onmessage({data: value});
    };
    native.postMessage(JSON.stringify({t: "tproxy-android-init", v: 1, nonce}));
  }

  addEventListener("pagehide", () => finish(false), {once: true});
})();
