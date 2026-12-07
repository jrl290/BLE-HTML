// BLE-HTML protocol, loader side (SPEC.md). Works on a Web Bluetooth BluetoothRemoteGATTServer or on
// anything with the same shape (mock.js).

export const UUID = {
  service: '7ddf0100-0caa-49d0-97c5-47b9d74b27cf',
  info: '7ddf0101-0caa-49d0-97c5-47b9d74b27cf',
  bundle: '7ddf0102-0caa-49d0-97c5-47b9d74b27cf',
  auth: '7ddf0103-0caa-49d0-97c5-47b9d74b27cf',
  channel: '7ddf0104-0caa-49d0-97c5-47b9d74b27cf',
};

export const WRITE_FRAGMENT = 180;      // loader -> device, header byte included (SPEC.md section 5)
export const AUTH_MAX = 512;
export const CHANNEL_MAX = 4096;

const enc = new TextEncoder();
const dec = new TextDecoder();

export function toBytes(data) {
  if (typeof data === 'string') return enc.encode(data);
  if (data instanceof ArrayBuffer) return new Uint8Array(data);
  if (ArrayBuffer.isView(data)) return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
  throw new TypeError('send() takes a string, an ArrayBuffer or a typed array');
}

// Split a message into fragments of at most `max` bytes (header included). `seq` is {n} and counts on.
export function fragment(bytes, max, seq) {
  const out = [];
  const room = max - 1;
  let at = 0;
  do {
    const part = bytes.subarray(at, at + room);
    at += part.length;
    const f = new Uint8Array(part.length + 1);
    f[0] = (seq.n & 0x7f) | (at >= bytes.length ? 0x80 : 0);
    seq.n = (seq.n + 1) & 0x7f;
    f.set(part, 1);
    out.push(f);
  } while (at < bytes.length);
  return out;
}

// Reassembles fragments into messages; a sequence gap drops the message being assembled.
export class Reassembler {
  constructor(max) {
    this.max = max;
    this.expect = 0;
    this.parts = [];
    this.size = 0;
  }

  push(frag) {
    const seq = frag[0] & 0x7f;
    if (seq !== this.expect) {
      this.parts = [];
      this.size = 0;
    }
    this.expect = (seq + 1) & 0x7f;
    this.parts.push(frag.slice(1));
    this.size += frag.length - 1;
    if (this.size > this.max) {
      this.parts = [];
      this.size = 0;
      return null;
    }
    if (!(frag[0] & 0x80)) return null;
    const msg = new Uint8Array(this.size);
    let at = 0;
    for (const p of this.parts) {
      msg.set(p, at);
      at += p.length;
    }
    this.parts = [];
    this.size = 0;
    return msg;
  }
}

export async function sha256hex(bytes) {
  const d = new Uint8Array(await crypto.subtle.digest('SHA-256', bytes));
  return Array.from(d, (b) => b.toString(16).padStart(2, '0')).join('');
}

export async function decodeBundle(bytes, encoding) {
  if (encoding === 'identity') return dec.decode(bytes);
  if (encoding !== 'gzip') throw new Error(`unknown bundle encoding "${encoding}"`);
  const stream = new Blob([bytes]).stream().pipeThrough(new DecompressionStream('gzip'));
  return dec.decode(await new Response(stream).arrayBuffer());
}

// What both links share: Auth messages from the device go to listeners that wait for a reply.
class LinkBase {
  constructor() {
    this.authListeners = new Set();   // (object) => void, for every auth message
  }

  emitAuth(bytes) {
    let obj;
    try {
      obj = JSON.parse(dec.decode(bytes));
    } catch (e) {
      console.warn('BLE-HTML: auth message is not JSON', e);
      return;
    }
    for (const fn of [...this.authListeners]) fn(obj);
  }

  // Send an auth message and wait for the reply that `test` accepts. The time limit starts once the message
  // is written: over Bluetooth the first write to the encrypted Auth characteristic waits while the system
  // asks the user to pair (on Android, a notification that can sit unseen for a while).
  async authRequest(obj, test, timeoutMs) {
    let fn;
    const reply = new Promise((resolve) => {
      fn = (m) => {
        if (!test(m)) return;
        this.authListeners.delete(fn);
        resolve(m);
      };
      this.authListeners.add(fn);
    });
    try {
      await this.sendAuth(obj);
    } catch (e) {
      this.authListeners.delete(fn);
      throw e;
    }
    let timer;
    const late = new Promise((_, reject) => {
      timer = setTimeout(() => {
        this.authListeners.delete(fn);
        reject(new Error('the device did not answer'));
      }, timeoutMs);
    });
    try {
      return await Promise.race([reply, late]);
    } finally {
      clearTimeout(timer);
    }
  }

  // Wait for an auth message that `test` accepts. Listen before sending what it answers.
  authReply(test, timeoutMs) {
    return new Promise((resolve, reject) => {
      const fn = (m) => {
        if (!test(m)) return;
        clearTimeout(timer);
        this.authListeners.delete(fn);
        resolve(m);
      };
      const timer = setTimeout(() => {
        this.authListeners.delete(fn);
        reject(new Error('the device did not answer'));
      }, timeoutMs);
      this.authListeners.add(fn);
    });
  }
}

// One connection to a device. Web Bluetooth rejects a GATT operation while another is running, so all
// operations go through one queue.
export class Link extends LinkBase {
  constructor(server) {
    super();
    this.server = server;
    this.queue = Promise.resolve();
    this.authSeq = { n: 0 };
    this.chanSeq = { n: 0 };
    this.authIn = new Reassembler(AUTH_MAX);
    this.chanIn = new Reassembler(CHANNEL_MAX);
    this.onmessage = null;       // (Uint8Array) => void
    this.onchunk = null;         // (offset, Uint8Array) => void
  }

  get encoding() {
    return this.info.bundle.encoding;
  }

  op(fn) {
    const p = this.queue.then(fn);
    this.queue = p.catch(() => {});
    return p;
  }

  async open() {
    const svc = await this.op(() => this.server.getPrimaryService(UUID.service));
    this.chr = {};
    for (const k of ['info', 'bundle', 'auth', 'channel']) {
      this.chr[k] = await this.op(() => svc.getCharacteristic(UUID[k]));
    }
    await this.readInfo();
    if (this.info.blehtml !== 1) throw new Error(`device speaks BLE-HTML version ${this.info.blehtml}, this loader version 1`);
    const bytesOf = (ev) => {
      const v = ev.target.value;
      return new Uint8Array(v.buffer.slice(v.byteOffset, v.byteOffset + v.byteLength));
    };
    this.chr.bundle.addEventListener('characteristicvaluechanged', (ev) => {
      const b = bytesOf(ev);
      if (b.length < 4 || !this.onchunk) return;
      const offset = b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24);
      this.onchunk(offset >>> 0, b.subarray(4));
    });
    this.chr.auth.addEventListener('characteristicvaluechanged', (ev) => {
      const m = this.authIn.push(bytesOf(ev));
      if (m) this.emitAuth(m);
    });
    this.chr.channel.addEventListener('characteristicvaluechanged', (ev) => {
      const m = this.chanIn.push(bytesOf(ev));
      if (m && this.onmessage) this.onmessage(m);
    });
    await this.op(() => this.chr.bundle.startNotifications());
    await this.op(() => this.chr.auth.startNotifications());
    await this.op(() => this.chr.channel.startNotifications());
    return this.info;
  }

  async readInfo() {
    const raw = await this.op(() => this.chr.info.readValue());
    this.info = JSON.parse(dec.decode(raw.buffer.slice(raw.byteOffset, raw.byteOffset + raw.byteLength)));
    return this.info;
  }

  async sendAuth(obj) {
    for (const f of fragment(enc.encode(JSON.stringify(obj)), WRITE_FRAGMENT, this.authSeq)) {
      await this.op(() => this.chr.auth.writeValueWithResponse(f));
    }
  }

  async send(data) {
    const bytes = toBytes(data);
    if (bytes.length > CHANNEL_MAX) throw new Error(`message of ${bytes.length} bytes; the limit is ${CHANNEL_MAX}`);
    for (const f of fragment(bytes, WRITE_FRAGMENT, this.chanSeq)) {
      await this.op(() => this.chr.channel.writeValueWithResponse(f));
    }
  }

  requestBundle(offset) {
    const req = new Uint8Array(8);
    new DataView(req.buffer).setUint32(0, offset, true);   // length 0: up to the end
    return this.op(() => this.chr.bundle.writeValueWithResponse(req));
  }

  // Download the bundle; resend the request from the first missing byte when chunks stop coming.
  async downloadBundle(onProgress) {
    const { size, sha256 } = this.info.bundle;
    const buf = new Uint8Array(size);
    let have = 0;
    let lastProgress = Date.now();
    let done;
    const finished = new Promise((r) => (done = r));
    this.onchunk = (offset, data) => {
      if (offset !== have) return;              // a gap or a leftover of a cancelled transfer
      const n = Math.min(data.length, size - have);
      buf.set(data.subarray(0, n), have);
      have += n;
      lastProgress = Date.now();
      if (onProgress) onProgress(have, size);
      if (have >= size) done();
    };
    try {
      await this.requestBundle(0);
      for (let tries = 0; have < size; ) {
        const stalled = await Promise.race([
          finished.then(() => false),
          new Promise((r) => setTimeout(() => r(Date.now() - lastProgress > 1500), 500)),
        ]);
        if (have >= size) break;
        if (stalled) {
          if (++tries > 8) throw new Error(`bundle transfer stopped at ${have} of ${size} bytes`);
          lastProgress = Date.now();
          await this.requestBundle(have);
        }
      }
    } finally {
      this.onchunk = null;
    }
    const got = await sha256hex(buf);
    if (got !== sha256) throw new Error(`bundle checksum mismatch: device says ${sha256}, received ${got}`);
    return buf;
  }
}

// ---------------------------------------------------------------- Wi-Fi (SPEC.md section 9)

export const POLL_S = 20;      // the device holds an events request this long when it has nothing to send

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// One session with a device over the device's own Wi-Fi network. The device served this loader, so
// everything is on one origin and goes over plain HTTP: requests for Info, the bundle, Auth and Channel
// messages, and a long poll that brings the device's messages. Nothing is stored in the browser, so every
// session starts with a presence check. crypto.subtle is missing outside a secure context; the bundle has
// no checksum to check here anyway, since it comes from the same server as the loader.
export class HttpLink extends LinkBase {
  constructor(base = '') {
    super();
    this.base = base;
    // Names this session to the device. A loader opened later takes the device over, and this one's
    // requests are answered 410 from then on.
    this.client = Array.from(crypto.getRandomValues(new Uint8Array(8)), (b) => b.toString(16).padStart(2, '0')).join('');
    this.ack = 0;              // sequence number of the last device message received
    this.running = false;
    this.up = true;
    this.onmessage = null;     // (Uint8Array) => void
    this.onstatus = null;      // (up) => void: the device stopped answering, or answers again
    this.onclose = null;       // () => void: the device ended the session (410)
  }

  // The device sends the gzipped bundle with Content-Encoding: gzip, and fetch() unpacks it.
  get encoding() {
    return 'identity';
  }

  async call(path, opts = {}, timeoutMs = 10000, what = 'the request') {
    const ac = new AbortController();
    const timer = setTimeout(() => ac.abort(), timeoutMs);
    let r, body;
    try {
      r = await fetch(this.base + path, { cache: 'no-store', ...opts, signal: ac.signal });
      body = new Uint8Array(await r.arrayBuffer());
    } catch (e) {
      throw new Error(e.name === 'AbortError' ? 'the device did not answer' : 'the device could not be reached over Wi-Fi');
    } finally {
      clearTimeout(timer);
    }
    if (r.status === 410) {
      this.close(true);
      throw new Error('the device ended this session');
    }
    if (!r.ok) throw new Error(`the device refused ${what} (HTTP ${r.status}${body.length ? `: ${dec.decode(body)}` : ''})`);
    return body;
  }

  async open() {
    await this.readInfo();
    if (this.info.blehtml !== 1) throw new Error(`device speaks BLE-HTML version ${this.info.blehtml}, this loader version 1`);
    this.running = true;
    this.poll();
    return this.info;
  }

  async readInfo() {
    this.info = JSON.parse(dec.decode(await this.call('/blehtml/info', {}, 10000, 'Info')));
    return this.info;
  }

  async sendAuth(obj) {
    await this.call(`/blehtml/auth?c=${this.client}`, { method: 'POST', body: JSON.stringify(obj) }, 10000, 'the check');
  }

  async send(data) {
    const bytes = toBytes(data);
    if (bytes.length > CHANNEL_MAX) throw new Error(`message of ${bytes.length} bytes; the limit is ${CHANNEL_MAX}`);
    await this.call(`/blehtml/channel?c=${this.client}`, { method: 'POST', body: bytes }, 10000, 'the message');
  }

  async downloadBundle(onProgress) {
    const body = await this.call('/blehtml/bundle', {}, 30000, 'the page');
    if (onProgress) onProgress(body.length, body.length);
    return body;
  }

  // The device answers an events request as soon as it has messages after `ack`, or after POLL_S seconds
  // with none. It keeps each message until a later request acknowledges it, so an answer lost on the way
  // is sent again.
  async poll() {
    let fails = 0;
    while (this.running) {
      try {
        const body = await this.call(`/blehtml/events?c=${this.client}&ack=${this.ack}`, {}, (POLL_S + 10) * 1000, 'the events request');
        if (!this.running) return;
        fails = 0;
        this.setUp(true);
        this.unpack(body);
      } catch (e) {
        if (!this.running) return;
        this.setUp(false);
        await sleep(Math.min(500 * ++fails, 5000));
      }
    }
  }

  setUp(up) {
    if (up === this.up) return;
    this.up = up;
    if (this.onstatus) this.onstatus(up);
  }

  // Each message: kind (1 byte, "A" for Auth, "C" for Channel), sequence number (uint32, little-endian),
  // length (uint16, little-endian), data.
  unpack(buf) {
    const v = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
    for (let at = 0; at + 7 <= buf.length; ) {
      const kind = buf[at];
      const seq = v.getUint32(at + 1, true);
      const len = v.getUint16(at + 5, true);
      const data = buf.slice(at + 7, at + 7 + len);
      at += 7 + len;
      if (data.length < len || seq <= this.ack) continue;   // cut short, or already delivered
      this.ack = seq;
      try {
        if (kind === 0x41) this.emitAuth(data);
        else if (kind === 0x43 && this.onmessage) this.onmessage(data);
      } catch (e) {
        console.error(e);
      }
    }
  }

  // Stops polling. `ended`: the device ended the session, so onclose is called.
  close(ended = false) {
    const was = this.running;
    this.running = false;
    if (ended && was && this.onclose) this.onclose();
  }
}
