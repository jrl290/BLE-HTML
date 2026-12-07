#!/usr/bin/env node
// A simulated device on the Wi-Fi route (SPEC.md section 9), for testing the loader without hardware. It
// answers the same requests as the firmware: it serves the loader and a device page, runs the PIN check
// (the PIN is printed here and served at /dev/pin), and passes Channel messages to a simulator module of
// the kind mock.js takes (`message(text, send)`, optional `name`).
//
//   node tools/wifi-sim.mjs [--port 8473] [--page path/to/index.html] [--sim path/to/sim.js?query]
//                           [--display] [--name "Device name"] [--unauth-s 120]
//
// Open http://localhost:8473/?wifi (?wifi because localhost is a secure context, unlike the device's
// address). /dev/leave ends the session as if the phone had left the network.

import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import zlib from 'node:zlib';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const arg = (name, dflt) => {
  const i = process.argv.indexOf(`--${name}`);
  return i < 0 ? dflt : process.argv[i + 1];
};
const port = Number(arg('port', 8473));
const pagePath = arg('page', path.join(root, 'examples/esp32s3-hello/page/index.html'));
const simArg = arg('sim', null);
const display = process.argv.includes('--display');
const POLL_S = 20;
const UNAUTH_S = Number(arg('unauth-s', 120));   // a session not authorized after this long ends (SPEC.md 6.5)

let sim = null;
if (simArg) {
  const [file, query] = simArg.split('?');
  sim = await import(pathToFileURL(path.resolve(file)).href + (query ? `?${query}` : ''));
}
const name = arg('name', (sim && sim.name) || 'Wi-Fi sim');
const bundle = zlib.gzipSync(fs.readFileSync(pagePath), { level: 9 });
const sha = crypto.createHash('sha256').update(bundle).digest('hex');

// ------------------------------------------------------------------ session (one client at a time)

const s = {
  current: null,      // client id of the loader that has the device
  ended: [],          // client ids whose session ended: answered 410
  authorized: false,
  outbox: [],         // {kind, seq, data}
  seq: 0,
  waiting: null,      // {res, timer}: a held events request
  check: null,        // {pin: [digits], round, wrong, timer}
  expiry: null,       // timer: ends the session if it is not authorized in time
  failures: 0,
  lockedUntil: 0,
};

const retryS = () => Math.max(0, Math.ceil((s.lockedUntil - Date.now()) / 1000));

function endSession() {
  if (!s.current) return;
  s.ended.push(s.current);
  if (s.ended.length > 8) s.ended.shift();
  console.log(`session ${s.current} ended`);
  s.current = null;
  s.authorized = false;
  s.outbox = [];
  clearTimeout(s.expiry);
  abandonCheck();
  if (s.waiting) answer410(takeWaiting());
}

// false (and a 410 sent) when the client's session has ended; a new client takes the device over.
function claim(c, res) {
  if (!c || s.ended.includes(c)) {
    answer410(res);
    return false;
  }
  if (c !== s.current) {
    endSession();
    s.current = c;
    s.seq = 0;
    console.log(`session ${c} started`);
    // On the device the station is also removed from the network, which the sim cannot do.
    s.expiry = setTimeout(() => {
      if (s.current !== c || s.authorized) return;
      console.log(`session ${c} not authorized after ${UNAUTH_S} s`);
      endSession();
    }, UNAUTH_S * 1000);
  }
  return true;
}

function answer410(res) {
  res.writeHead(410, { 'Content-Type': 'text/plain' }).end('session ended');
}

function takeWaiting() {
  const w = s.waiting;
  s.waiting = null;
  clearTimeout(w.timer);
  return w.res;
}

function frames() {
  const parts = s.outbox.map((m) => {
    const h = Buffer.alloc(7);
    h[0] = m.kind.charCodeAt(0);
    h.writeUInt32LE(m.seq, 1);
    h.writeUInt16LE(m.data.length, 5);
    return Buffer.concat([h, m.data]);
  });
  return Buffer.concat(parts);
}

function sendEvents(res) {
  res.writeHead(200, { 'Content-Type': 'application/octet-stream', 'Cache-Control': 'no-store' }).end(frames());
}

function queue(kind, data) {
  s.outbox.push({ kind, seq: ++s.seq, data: Buffer.from(data) });
  if (s.waiting) sendEvents(takeWaiting());
}

const authReply = (obj) => queue('A', JSON.stringify(obj));

// ------------------------------------------------------------------ presence check (SPEC.md 6.2)

function abandonCheck() {
  if (s.check) clearTimeout(s.check.timer);
  s.check = null;
}

function blink() {
  const c = s.check;
  const n = c.pin[c.round];
  console.log(`LED blinks ${n} (digit ${c.round + 1} of ${c.pin.length})`);
  c.timer = setTimeout(() => s.check === c && authReply({ op: 'shown', round: c.round + 1 }), 1000 + 600 * n);
}

function handleAuth(m) {
  if (m.op === 'token') {
    authReply({ op: 'token', ok: false });          // no tokens over Wi-Fi
  } else if (m.op === 'start') {
    abandonCheck();   // one session at a time, so a check still running is this loader's own: it starts again
    if (retryS() > 0) return authReply({ op: 'error', error: 'locked', retry_s: retryS() });
    if (m.method !== 'pin') return authReply({ op: 'error', error: 'unknown-method', retry_s: 0 });
    const n = display ? 6 : 3;
    const pin = Array.from({ length: n }, () => (display ? 1 + crypto.randomInt(9) : 2 + crypto.randomInt(8)));
    s.check = { pin, round: 0, wrong: false, timer: null };
    console.log(`PIN ${pin.join('')}`);
    authReply({ op: 'started', method: 'pin', digits: n, shows: display ? 'display' : 'blinks' });
    if (display) authReply({ op: 'shown', round: 1 });
    else blink();
  } else if (m.op === 'answer' && s.check) {
    const c = s.check;
    clearTimeout(c.timer);
    if (m.digit !== c.pin[c.round]) c.wrong = true;
    if (++c.round < c.pin.length) {
      if (display) authReply({ op: 'shown', round: c.round + 1 });
      else blink();
      return;
    }
    s.check = null;
    if (!c.wrong) {
      s.failures = 0;
      s.authorized = true;
      authReply({ op: 'result', ok: true });
    } else {
      s.failures++;
      if (s.failures >= 3) s.lockedUntil = Date.now() + Math.min(3600, 60 << Math.min(s.failures - 3, 6)) * 1000;
      authReply({ op: 'result', ok: false, retry_s: retryS() });
    }
  }
}

// ------------------------------------------------------------------ HTTP

const LOADER = { '/': 'index.html', '/index.html': 'index.html', '/loader.js': 'loader.js', '/protocol.js': 'protocol.js', '/sandbox.js': 'sandbox.js' };
const TYPES = { html: 'text/html; charset=utf-8', js: 'text/javascript; charset=utf-8' };

function body(req) {
  return new Promise((resolve) => {
    const parts = [];
    req.on('data', (d) => parts.push(d));
    req.on('end', () => resolve(Buffer.concat(parts)));
  });
}

http.createServer(async (req, res) => {
  const url = new URL(req.url, 'http://device');
  const c = url.searchParams.get('c');
  const p = url.pathname;
  if (LOADER[p] && req.method === 'GET') {
    const file = LOADER[p];
    res.writeHead(200, { 'Content-Type': TYPES[file.split('.').pop()], 'Cache-Control': 'no-store' });
    return res.end(fs.readFileSync(path.join(root, 'loader', file)));
  }
  if (p === '/blehtml/info') {
    const info = { blehtml: 1, id: 'wifisim000001', name, bundle: { size: bundle.length, sha256: sha, encoding: 'gzip' }, auth: ['pin'], pairing: true, retry_s: retryS() };
    res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
    return res.end(JSON.stringify(info));
  }
  if (p === '/blehtml/bundle') {
    res.writeHead(200, { 'Content-Type': 'application/octet-stream', 'Content-Encoding': 'gzip', 'Cache-Control': 'no-store' });
    return res.end(bundle);
  }
  if (p === '/blehtml/events') {
    if (!claim(c, res)) return;
    const ack = Number(url.searchParams.get('ack')) || 0;
    s.outbox = s.outbox.filter((m) => m.seq > ack);
    if (s.waiting) sendEvents(takeWaiting());       // an older request from this client: answer it, keep this one
    if (s.outbox.length) return sendEvents(res);
    s.waiting = { res, timer: setTimeout(() => s.waiting && s.waiting.res === res && sendEvents(takeWaiting()), POLL_S * 1000) };
    return;
  }
  if (p === '/blehtml/auth' && req.method === 'POST') {
    const data = await body(req);
    if (!claim(c, res)) return;
    try {
      handleAuth(JSON.parse(data.toString('utf8')));
    } catch {
      // not JSON: ignored, as on the device
    }
    return res.writeHead(204).end();
  }
  if (p === '/blehtml/channel' && req.method === 'POST') {
    const data = await body(req);
    if (!claim(c, res)) return;
    if (!s.authorized) {
      authReply({ op: 'error', error: 'not-authorized', retry_s: retryS() });
      return res.writeHead(403, { 'Content-Type': 'text/plain' }).end('not authorized');
    }
    const session = s.current;
    const text = data.toString('utf8');
    if (sim) sim.message(text, (reply) => s.current === session && s.authorized && queue('C', reply));
    else queue('C', `echo ${text}`);
    return res.writeHead(204).end();
  }
  if (p === '/dev/pin') {
    res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
    return res.end(JSON.stringify(s.check ? { pin: s.check.pin.join(''), round: s.check.round + 1 } : {}));
  }
  if (p === '/dev/leave') {
    endSession();
    return res.writeHead(204).end();
  }
  // Anything else, such as a phone's captive-portal check: send it to the loader.
  res.writeHead(302, { Location: '/', 'Content-Type': 'text/plain' }).end('Redirect to the device page');
}).listen(port, () => console.log(`${name}: http://localhost:${port}/?wifi (page ${path.relative(root, pagePath)}, ${bundle.length} bytes gzipped)`));
