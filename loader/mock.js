// A simulated BLE-HTML device with the shape of Web Bluetooth's BluetoothDevice, so the loader can be
// tested without hardware (index.html?mock). It behaves like the reference firmware: MTU 185, bundle in
// chunks, framed Auth and Channel messages, both presence checks with an on-screen LED, a token store,
// lock-out after failures. Its page echoes what it is sent and reports its uptime.
//
// Another page can be tested against a simulated device: index.html?mock&page=<url>&sim=<url> loads the
// page from the first URL, and the module at the second answers the page's Channel messages. The module
// exports message(text, send), which gets each message as text and calls send(text) for every reply,
// and optionally name, the device name, and tick(send), called every 5 s while the page is authorized.

import { UUID, fragment, Reassembler, sha256hex } from './protocol.js';

const MTU = 185;
const NOTIFY_MAX = MTU - 3;
const enc = new TextEncoder();
const dec = new TextDecoder();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const pick = (a) => a[Math.floor(Math.random() * a.length)];
const hex = (n) => Array.from(crypto.getRandomValues(new Uint8Array(n)), (b) => b.toString(16).padStart(2, '0')).join('');

const PAGE = `<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Mock device</title>
<style>
  :root { --bg: #fbfbfd; --fg: #1d2330; --line: #c8ccd6; --field: #ffffff; }
  @media (prefers-color-scheme: dark) { :root { --bg: #15171c; --fg: #e6e8ee; --line: #3a3f4b; --field: #23262e; } }
  body { font: 15px/1.4 system-ui, sans-serif; margin: 16px; color: var(--fg); background: var(--bg); }
  h1 { font-size: 18px; margin: 0 0 8px; }
  form { display: flex; gap: 8px; margin: 12px 0; }
  input { flex: 1; padding: 8px; border: 1px solid var(--line); border-radius: 6px; font: inherit; color: inherit; background: var(--field); }
  button { padding: 8px 14px; border: 1px solid var(--line); border-radius: 6px; font: inherit; color: inherit; background: var(--field); }
  #log { font: 13px/1.5 ui-monospace, monospace; white-space: pre-wrap; }
</style></head>
<body>
<h1 id="name">Mock device</h1>
<div id="status">connecting</div>
<form id="f"><input id="t" placeholder="Message for the device" autocomplete="off"><button>Send</button></form>
<div id="log"></div>
<script>
  const log = (s) => { document.getElementById('log').textContent = s + '\\n' + document.getElementById('log').textContent; };
  const show = () => {
    if (blehtml.info) document.getElementById('name').textContent = blehtml.info.name;
    document.getElementById('status').textContent = blehtml.connected ? 'connected' : 'disconnected';
  };
  blehtml.onstatus = show;
  blehtml.onmessage = (b) => { show(); log('device: ' + new TextDecoder().decode(b)); };
  document.getElementById('f').onsubmit = (e) => {
    e.preventDefault();
    const t = document.getElementById('t');
    if (!t.value) return;
    blehtml.send(t.value);
    log('page: ' + t.value);
    t.value = '';
  };
  setTimeout(show, 0);
</script>
</body></html>`;

class Char extends EventTarget {
  constructor(uuid, device) {
    super();
    this.uuid = uuid;
    this.device = device;
    this.value = null;
    this.notifying = false;
  }

  async readValue() {
    await sleep(5);
    const b = this.device.read(this.uuid);
    this.value = new DataView(b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength));
    return this.value;
  }

  async writeValueWithResponse(v) {
    await sleep(3);
    if (!this.device.connected) throw new DOMException('GATT Server is disconnected.', 'NetworkError');
    const b = new Uint8Array(ArrayBuffer.isView(v) ? v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength) : v.slice(0));
    if (b.length > 512) throw new DOMException('Value too long', 'InvalidModificationError');
    this.device.write(this.uuid, b);
  }

  writeValueWithoutResponse(v) {
    return this.writeValueWithResponse(v);
  }

  async startNotifications() {
    this.notifying = true;
    return this;
  }

  notify(bytes) {
    if (!this.notifying || !this.device.connected) return;
    if (bytes.length > NOTIFY_MAX) throw new Error(`mock: notification of ${bytes.length} bytes over the MTU`);
    this.value = new DataView(bytes.slice().buffer);
    this.dispatchEvent(new Event('characteristicvaluechanged'));
  }
}

class MockDevice extends EventTarget {
  constructor(led, showPin, bundle, sha, sim, unauthS) {
    super();
    this.unauthS = unauthS;   // a connection not authorized after this long is dropped (SPEC.md 6.5)
    this.showPin = showPin;
    this.sim = sim;
    this.name = (sim && sim.name) || 'Mock device';
    this.id = 'mock-device';
    this.led = led;
    this.bundle = bundle;
    this.sha = sha;
    this.connected = false;
    this.bootTime = Date.now();
    this.tokens = [];
    this.failures = 0;
    this.lockedUntil = 0;
    const dev = this;
    this.gatt = {
      get connected() { return dev.connected; },
      device: dev,
      async connect() {
        await sleep(150);
        dev.connected = true;
        dev.reset();
        dev.expiry = setTimeout(() => {
          if (!dev.connected || dev.authorized) return;
          dev.endCheck();
          dev.sendAuth({ op: 'error', error: 'expired', retry_s: 0 });
          setTimeout(() => dev.drop(), 200);
        }, dev.unauthS * 1000);
        return this;
      },
      disconnect() { dev.drop(); },
      async getPrimaryService(uuid) {
        if (uuid !== UUID.service) throw new DOMException('No Services matching UUID found in Device.', 'NotFoundError');
        return {
          uuid,
          async getCharacteristic(u) {
            const c = dev.chars[u];
            if (!c) throw new DOMException('No Characteristics matching UUID found in Service.', 'NotFoundError');
            return c;
          },
        };
      },
    };
    this.chars = {};
    for (const k of ['info', 'bundle', 'auth', 'channel']) this.chars[UUID[k]] = new Char(UUID[k], this);
  }

  reset() {
    this.endCheck();
    this.authorized = false;
    this.authIn = new Reassembler(512);
    this.chanIn = new Reassembler(4096);
    this.authSeq = { n: 0 };
    this.chanSeq = { n: 0 };
    this.transfer = 0;
    for (const c of Object.values(this.chars)) c.notifying = false;
    clearInterval(this.ticker);
    this.ticker = setInterval(() => {
      if (!this.authorized) return;
      if (!this.sim) this.sendChannel(`uptime ${Math.round((Date.now() - this.bootTime) / 1000)} s`);
      else if (this.sim.tick) this.sim.tick((text) => this.sendChannel(text));
    }, 5000);
  }

  // Simulates the link dropping (index.html?mock has a button for it).
  drop() {
    if (!this.connected) return;
    this.connected = false;
    this.endCheck();
    clearInterval(this.ticker);
    clearTimeout(this.expiry);
    this.dispatchEvent(new Event('gattserverdisconnected'));
  }

  info() {
    const retry = Math.max(0, Math.ceil((this.lockedUntil - Date.now()) / 1000));
    return {
      blehtml: 1, id: this.id, name: this.name,
      bundle: { size: this.bundle.length, sha256: this.sha, encoding: 'gzip' },
      auth: ['pin', 'led-timing'],
      pairing: Date.now() - this.bootTime < 120000,
      retry_s: retry,
    };
  }

  read(uuid) {
    if (uuid === UUID.info) return enc.encode(JSON.stringify(this.info()));
    throw new DOMException('Read not permitted.', 'NotSupportedError');
  }

  write(uuid, b) {
    if (uuid === UUID.bundle) {
      const dv = new DataView(b.buffer);
      this.sendBundle(dv.getUint32(0, true), b.length >= 8 ? dv.getUint32(4, true) : 0);
    } else if (uuid === UUID.auth) {
      const m = this.authIn.push(b);
      if (m) this.onAuth(JSON.parse(dec.decode(m)));
    } else if (uuid === UUID.channel) {
      const m = this.chanIn.push(b);
      if (!m) return;
      if (!this.authorized) return this.sendAuth({ op: 'error', error: 'not-authorized', retry_s: 0 });
      const text = dec.decode(m);
      if (this.sim) this.sim.message(text, (reply) => { if (this.connected && this.authorized) this.sendChannel(reply); });
      else this.sendChannel(`got ${m.length} bytes: ${text.toUpperCase()}`);
    }
  }

  async sendBundle(offset, length) {
    const id = ++this.transfer;
    const end = length ? Math.min(this.bundle.length, offset + length) : this.bundle.length;
    const room = NOTIFY_MAX - 4;
    for (let at = offset; at < end; at += room) {
      await sleep(4);
      if (id !== this.transfer || !this.connected) return;
      const data = this.bundle.subarray(at, Math.min(end, at + room));
      const n = new Uint8Array(4 + data.length);
      new DataView(n.buffer).setUint32(0, at, true);
      n.set(data, 4);
      this.chars[UUID.bundle].notify(n);
    }
  }

  sendAuth(obj) {
    for (const f of fragment(enc.encode(JSON.stringify(obj)), NOTIFY_MAX, this.authSeq)) this.chars[UUID.auth].notify(f);
  }

  sendChannel(text) {
    for (const f of fragment(enc.encode(text), NOTIFY_MAX, this.chanSeq)) this.chars[UUID.channel].notify(f);
  }

  retryS() {
    return Math.max(0, Math.ceil((this.lockedUntil - Date.now()) / 1000));
  }

  fail() {
    this.failures++;
    if (this.failures >= 3) this.lockedUntil = Date.now() + Math.min(3600, 60 * 2 ** (this.failures - 3)) * 1000;
    return { op: 'result', ok: false, retry_s: this.retryS() };
  }

  pass() {
    this.failures = 0;
    this.authorized = true;
    const token = hex(16);
    this.tokens = [token, ...this.tokens].slice(0, 8);
    return { op: 'result', ok: true, token };
  }

  onAuth(m) {
    if (m.op === 'token') {
      const ok = this.tokens.includes(m.token);
      if (ok) this.authorized = true;
      return this.sendAuth({ op: 'token', ok });
    }
    if (m.op === 'start') {
      this.endCheck();   // one client here, so a check still running is this loader's own: it starts again
      if (this.retryS() > 0) return this.sendAuth({ op: 'error', error: 'locked', retry_s: this.retryS() });
      if (!this.info().pairing) return this.sendAuth({ op: 'error', error: 'pairing-closed', retry_s: 0 });
      if (m.method === 'pin') return this.pinCheck();
      if (m.method === 'led-timing') return this.ledTiming();
      return this.sendAuth({ op: 'error', error: 'unknown-method', retry_s: 0 });
    }
    if (m.op === 'answer' && this.check && this.check.method === 'pin') {
      const c = this.check;
      if (m.digit !== c.pin[c.round]) c.wrong = true;
      c.round++;
      c.gen++;                                   // stops this digit if it is still blinking
      if (c.round < c.pin.length) {
        if (this.showPin) return this.sendAuth({ op: 'shown', round: c.round + 1 });
        return this.showDigit(c);
      }
      this.endCheck();
      return this.sendAuth(c.wrong ? this.fail() : this.pass());
    }
    if ((m.op === 'press' || m.op === 'release') && this.check && this.check.method === 'led-timing') {
      this.check.events.push([m.op, performance.now()]);
    }
  }

  // Blinked digits are 2-9 (3 of them); on the screen (?mock=display) they are 1-9 (6 of them).
  pinCheck() {
    const n = this.showPin ? 6 : 3;
    const pin = Array.from({ length: n }, () => (this.showPin ? 1 + Math.floor(Math.random() * 9) : 2 + Math.floor(Math.random() * 8)));
    const c = { method: 'pin', pin, round: 0, wrong: false, gen: 0 };
    this.check = c;
    this.sendAuth({ op: 'started', method: 'pin', digits: n, shows: this.showPin ? 'display' : 'blinks' });
    if (this.showPin) {
      this.showPin(pin.join(''));
      this.sendAuth({ op: 'shown', round: 1 });
    } else {
      this.showDigit(c);
    }
  }

  endCheck() {
    if (this.check && this.check.method === 'pin' && this.showPin) this.showPin(null);
    this.check = null;
  }

  // Blinks the current digit, then waits for its answer (onAuth starts the next digit).
  async showDigit(c) {
    const { gen, round } = c;
    const live = () => this.check === c && c.gen === gen && this.connected;
    await sleep(1000);
    for (let i = 0; i < c.pin[round] && live(); i++) {
      this.led(true);
      await sleep(300);
      this.led(false);
      await sleep(300);
    }
    if (live()) this.sendAuth({ op: 'shown', round: round + 1 });
  }

  async ledTiming() {
    const check = { method: 'led-timing', events: [], edges: [] };
    this.check = check;
    this.sendAuth({ op: 'started', method: 'led-timing', cycles: 4 });
    await sleep(1500);
    for (let i = 0; i < 4; i++) {
      this.led(true);
      check.edges.push(['press', performance.now()]);
      await sleep(pick([1000, 2000, 3000]));
      this.led(false);
      check.edges.push(['release', performance.now()]);
      await sleep(pick([1000, 2000, 3000]));
    }
    await sleep(400);
    this.check = null;
    const ok = check.events.length === check.edges.length && check.edges.every(([kind, t], i) => {
      const [got, at] = check.events[i];
      return got === kind && at - t >= 100 && at - t <= 900;
    });
    this.sendAuth(ok ? this.pass() : this.fail());
  }
}

// Stands in for navigator.bluetooth.requestDevice(). `led` is called with true / false; `showPin`, if given,
// with the PIN as a string or null, and the device then shows its PIN on that screen instead of blinking it.
// `page` replaces the built-in page (HTML text); `sim` is the module that answers its Channel messages;
// `unauthS` is how long a connection may stay unauthorized.
export async function mockRequestDevice(led, showPin = null, { page = PAGE, sim = null, unauthS = 120 } = {}) {
  const raw = enc.encode(page);
  const gz = new Uint8Array(await new Response(new Blob([raw]).stream().pipeThrough(new CompressionStream('gzip'))).arrayBuffer());
  return new MockDevice(led, showPin, gz, await sha256hex(gz), sim, unauthS);
}
