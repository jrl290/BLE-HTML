// The loader page: pick a device, load its page over Bluetooth, run the presence check, run the page in
// its sandbox. index.html?mock uses a simulated device instead of Web Bluetooth.
//
// A device with a Wi-Fi route (SPEC.md section 9) serves this loader itself over plain http, which is not
// a secure context: then the loader talks to that device over HTTP and stores nothing. ?wifi does the same
// on localhost, for testing against tools/wifi-sim.mjs.

import { Link, HttpLink, UUID, decodeBundle } from './protocol.js';
import { Sandbox } from './sandbox.js';

const mock = new URLSearchParams(location.search).has('mock');
const wifi = new URLSearchParams(location.search).has('wifi') || !window.isSecureContext;
const $ = (id) => document.getElementById(id);

let device = null;          // BluetoothDevice (or the mock)
let link = null;            // Link for the current connection
let sandbox = null;         // the running device page
let pageSha = null;         // SHA-256 of the bundle the running page came from
let early = [];             // Channel messages that arrived before the page existed
let userDisconnect = false;
let expired = false;        // the device dropped this connection for not passing a check in time

// ---------------------------------------------------------------- storage (loader origin only)

const TOKENS = 'blehtml.tokens';

function tokens() {
  try {
    return JSON.parse(localStorage.getItem(TOKENS)) || {};
  } catch {
    return {};
  }
}

function setToken(id, token) {
  try {
    const all = tokens();
    if (token) all[id] = token;
    else delete all[id];
    localStorage.setItem(TOKENS, JSON.stringify(all));
  } catch (e) {
    console.warn('BLE-HTML: could not store the token', e);
  }
}

function openDb() {
  return new Promise((resolve, reject) => {
    const r = indexedDB.open('blehtml', 1);
    r.onupgradeneeded = () => r.result.createObjectStore('bundles');
    r.onsuccess = () => resolve(r.result);
    r.onerror = () => reject(r.error);
  });
}

async function cachedBundle(sha) {
  try {
    const db = await openDb();
    return await new Promise((resolve) => {
      const q = db.transaction('bundles').objectStore('bundles').get(sha);
      q.onsuccess = () => resolve(q.result ? new Uint8Array(q.result) : null);
      q.onerror = () => resolve(null);
    });
  } catch {
    return null;
  }
}

async function cacheBundle(sha, bytes) {
  try {
    const db = await openDb();
    db.transaction('bundles', 'readwrite').objectStore('bundles').put(bytes.slice().buffer, sha);
  } catch (e) {
    console.warn('BLE-HTML: could not cache the bundle', e);
  }
}

// ---------------------------------------------------------------- UI helpers

function el(tag, props = {}, ...kids) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(props)) {
    if (k.startsWith('aria') || k === 'role') e.setAttribute(k.replace(/^aria/, 'aria-').toLowerCase(), v);
    else e[k] = v;
  }
  e.append(...kids);
  return e;
}

function panel(...nodes) {
  $('panel').hidden = false;
  $('panel').replaceChildren(...nodes);
}

function setState(text) {
  $('state').textContent = text;
}

function deviceName() {
  return (link && link.info && link.info.name) || (device && device.name) || 'the device';
}

function errorText(m) {
  switch (m.error) {
    case 'pairing-closed':
      return `${deviceName()} only accepts new connections for a few minutes after it is plugged in. Unplug it, plug it back in, and try again.`;
    case 'locked':
      return `Too many failed attempts. ${deviceName()} accepts another try in ${m.retry_s} s.`;
    case 'busy':
      return 'Another check is already running on the device. Wait for it to finish and try again.';
    case 'unknown-method':
      return 'The device does not offer that check.';
    case 'timeout':
      return 'The device did not answer.';
    case 'expired':
      return `${deviceName()} ended the connection because no check was passed in time. Connect again to try.`;
    default:
      return `The device refused: ${m.error}.`;
  }
}

function failText(r) {
  return r.retry_s > 0
    ? `That didn't match. Too many failed attempts: try again in ${r.retry_s} s.`
    : "That didn't match. Try again.";
}

// ---------------------------------------------------------------- connecting

function startScreen(message, isNote = false) {
  const kids = [
    el('h1', { textContent: wifi ? 'Connect over Wi-Fi' : 'Connect to a device' }),
    el('p', {
      textContent: wifi
        ? "This page came from the device over the device's own Wi-Fi network, and talks to it the same way. Nothing is sent to the internet."
        : "The device's own page loads over Bluetooth. Nothing is sent to the internet.",
    }),
  ];
  if (wifi) {
    kids.push(el('div', { className: 'row' }, el('button', { className: 'primary', textContent: 'Try again', onclick: connect })));
  } else if (!mock && !navigator.bluetooth) {
    kids.push(el('p', {
      className: 'error',
      textContent: 'This browser has no Web Bluetooth. Use Chrome or Edge on a computer or on Android. On iPhone and iPad use the app.',
    }));
  } else {
    kids.push(el('div', { className: 'row' }, el('button', { className: 'primary', textContent: 'Connect', onclick: choose })));
  }
  if (message) kids.push(el('p', { className: isNote ? 'hint' : 'error', textContent: message }));
  panel(...kids);
}

async function choose() {
  try {
    if (mock) {
      const { mockRequestDevice } = await import('./mock.js');
      // ?mock=display: the simulated device has a screen for the PIN instead of blinking it
      const screen = new URLSearchParams(location.search).get('mock') === 'display'
        ? (pin) => { $('mock-screen').textContent = pin || ''; } : null;
      // ?mock&page=<url>&sim=<url>: another device page and its simulator (mock.js), from this server only
      const q = new URLSearchParams(location.search), opts = {};
      const local = (u) => {
        const url = new URL(u, location.href);
        if (url.origin !== location.origin) throw new Error(`${u} is not on this server`);
        return url.href;
      };
      if (q.get('page')) opts.page = await (await fetch(local(q.get('page')), { cache: 'no-store' })).text();
      if (q.get('sim')) opts.sim = await import(local(q.get('sim')));
      if (q.get('unauth')) opts.unauthS = Number(q.get('unauth'));   // ?mock&unauth=10: drop unauthorized sooner
      device = await mockRequestDevice((on) => $('mock-led').classList.toggle('on', on), screen, opts);
      $('mock-tools').hidden = false;
    } else {
      device = await navigator.bluetooth.requestDevice({ filters: [{ services: [UUID.service] }] });
    }
  } catch (e) {
    // Brave ships with Web Bluetooth switched off, and any Chromium browser can block it in its site settings.
    if (/blocked/i.test(e.message) || e.name === 'SecurityError' || e.name === 'NotAllowedError') {
      startScreen(`${e.message} This browser is not letting web pages use Bluetooth. In Brave, open ` +
        'brave://flags, set "Web Bluetooth API" to Enabled and relaunch. Otherwise allow Bluetooth for this site ' +
        'in the browser\'s site settings.');
    } else if (e.name !== 'NotFoundError') {
      startScreen(e.message);   // NotFoundError: the chooser was closed
    }
    return;
  }
  device.addEventListener('gattserverdisconnected', onDisconnected);
  await connect();
}

async function connect() {
  userDisconnect = false;
  $('reconnect').hidden = true;
  $('dev-name').textContent = (device && device.name) || 'Device';
  setState('connecting');
  try {
    if (wifi) {
      if (link) link.close();
      const l = new HttpLink();
      l.onclose = () => link === l && onDisconnected();
      l.onstatus = (up) => link === l && wifiStatus(up);
      link = l;
    } else {
      const server = await device.gatt.connect();
      link = new Link(server);
    }
    early = [];
    expired = false;
    link.authListeners.add((m) => { if (m.op === 'error' && m.error === 'expired') expired = true; });
    link.onmessage = (m) => (sandbox ? sandbox.deliver(m) : early.push(m));
    const info = await link.open();
    $('dev-name').textContent = info.name || (device && device.name) || 'Device';
    document.title = $('dev-name').textContent;    // the title bar of a phone's sign-in window shows it

    // Over Wi-Fi nothing is cached: the origin (the device's address) is shared by every device that
    // serves this loader, so one device could plant a page in the cache under another's checksum.
    let bundle = wifi ? null : await cachedBundle(info.bundle.sha256);
    const download = bundle ? Promise.resolve(bundle) : link.downloadBundle((have, size) => {
      setState(`loading the page: ${Math.floor((100 * have) / size)} %`);
    });
    download.catch(() => {});            // awaited below, after the presence check
    await authorize(info);
    if (!bundle) panel(el('p', { textContent: 'Loading the page from the device…' }));
    bundle = await download;
    if (!wifi) cacheBundle(info.bundle.sha256, bundle);

    if (!sandbox || pageSha !== info.bundle.sha256) {
      if (sandbox) sandbox.destroy();
      const html = await decodeBundle(bundle, link.encoding);
      sandbox = new Sandbox($('frame-host'), html, info);
      sandbox.onsend = (b) => link.send(b).catch((e) => console.warn('BLE-HTML: send failed', e));
      pageSha = info.bundle.sha256;
    } else {
      sandbox.status(true);
    }
    for (const m of early.splice(0)) sandbox.deliver(m);
    $('panel').hidden = true;
    setState('connected');
    $('disconnect').hidden = false;
  } catch (e) {
    console.error(e);
    setState('not connected');
    if (wifi) link.close();
    else if (device.gatt.connected) device.gatt.disconnect();
    if (sandbox) {
      $('reconnect').hidden = false;
      panel(el('p', { className: 'error', textContent: e.message }));
    } else {
      startScreen(e.message);
    }
  }
}

function onDisconnected() {
  setState(userDisconnect ? 'disconnected' : wifi ? 'session ended' : 'connection lost');
  $('disconnect').hidden = true;
  $('reconnect').hidden = false;
  if (sandbox) sandbox.status(false);
  else startScreen(userDisconnect ? '' : expired ? errorText({ error: 'expired' }) : wifi
    ? 'The device ended the session: the phone or computer left its Wi-Fi network, the page was opened again, or no check was passed in time.'
    : 'The device disconnected.');
}

// Over Wi-Fi a request that fails is retried; the page hears that the device is gone until one gets through.
function wifiStatus(up) {
  if (!sandbox || !$('reconnect').hidden) return;
  setState(up ? 'connected' : 'not answering, retrying');
  sandbox.status(up);
}

// ---------------------------------------------------------------- presence check (SPEC.md section 6)

async function authorize(info) {
  if (!info.auth || !info.auth.length) return;
  const saved = wifi ? null : tokens()[info.id];
  if (saved) {
    const reply = await link.authRequest({ op: 'token', token: saved }, (m) => m.op === 'token', 5000);
    if (reply.ok) return;
    setToken(info.id, null);
  }
  let note = '';
  for (;;) {
    const method = await chooseMethod(note);
    const r = method === 'pin' ? await pinCheck() : await ledTiming();
    if (r.ok) {
      if (!wifi) setToken(info.id, r.token);
      return;
    }
    note = r.message;
  }
}

const METHOD_LABEL = { pin: 'Enter a code', 'led-timing': 'Hold while it is lit' };

async function chooseMethod(note) {
  const info = await link.readInfo();
  const methods = info.auth.filter((m) => METHOD_LABEL[m]);
  if (!methods.length) throw new Error(`The device asks for a check this loader doesn't know: ${info.auth.join(', ')}.`);
  return new Promise((resolve) => {
    const kids = [
      el('h1', { textContent: `Confirm you're at ${info.name}` }),
      el('p', {
        textContent: wifi
          ? `${info.name} checks that you can see it each time you join its Wi-Fi.`
          : `The first time this browser connects, ${info.name} checks that you can see it.`,
      }),
    ];
    if (note) kids.push(el('p', { className: 'error', textContent: note }));
    if (!info.pairing) {
      kids.push(el('p', { className: 'error', textContent: errorText({ error: 'pairing-closed' }) }));
    } else if (info.retry_s > 0) {
      kids.push(el('p', { className: 'error', textContent: errorText({ error: 'locked', retry_s: info.retry_s }) }));
    }
    const row = el('div', { className: 'row' });
    methods.forEach((m, i) => row.append(el('button', {
      className: i === 0 ? 'primary' : '',
      textContent: methods.length === 1 ? 'Start' : METHOD_LABEL[m],
      onclick: () => resolve(m),
    })));
    kids.push(row);
    panel(...kids);
  });
}

function startCheck(method) {
  return link.authRequest({ op: 'start', method }, (m) => m.op === 'started' || m.op === 'error', 5000);
}

// The device shows a PIN and the user taps it on a 1-9 keypad. A blinked PIN goes one digit at a time: the
// keypad opens after each digit's blinks, and a tap starts the next digit. A PIN on the device's screen is
// typed in full (Delete works until the last digit) and then sent. Either way the device gives one result
// after the last digit.
async function pinCheck() {
  let s;
  try {
    s = await startCheck('pin');
  } catch (e) {
    return { ok: false, message: e.message };
  }
  if (s.op === 'error') return { ok: false, message: errorText(s) };
  const digits = s.digits;
  const blinks = s.shows !== 'display';
  return new Promise((resolve) => {
    const typed = [];
    let open = false;                     // the keypad takes a digit now
    const step = el('p', { className: 'step' });
    const hint = el('p', { className: 'hint' });
    const keys = [];
    const setOpen = (v) => {
      open = v;
      for (const k of keys) k.disabled = !v;
    };
    const finish = (r) => {
      document.removeEventListener('keydown', onKey);
      resolve(r);
    };
    const showTyped = () => {
      const dots = Array.from({ length: digits }, (_, i) => (i < typed.length ? '●' : '○')).join(' ');
      step.textContent = blinks ? `Digit ${Math.min(typed.length + 1, digits)} of ${digits}   ${dots}` : dots;
    };
    const waitShown = (round) => {
      hint.textContent = 'The LED is blinking. Count the blinks.';
      setOpen(false);
      link.authReply((m) => (m.op === 'shown' && m.round === round) || m.op === 'error', 60000)
        .then((m) => {
          if (m.op === 'error') return finish({ ok: false, message: errorText(m) });
          hint.textContent = 'How many blinks was that?';
          setOpen(true);
        })
        .catch(() => finish({ ok: false, message: `${deviceName()} stopped answering.` }));
    };
    const send = (d) => link.sendAuth({ op: 'answer', digit: d });
    const tap = async (d) => {
      if (!open || typed.length >= digits) return;
      typed.push(d);
      showTyped();
      try {
        if (typed.length < digits) {
          if (blinks) {
            waitShown(typed.length + 1);   // listens for the next digit before the answer goes out
            await send(d);
          }
          return;
        }
        setOpen(false);
        hint.textContent = 'Checking.';
        const res = link.authReply((m) => m.op === 'result' || m.op === 'error', 10000);
        for (const x of blinks ? [d] : typed) await send(x);
        const r = await res;
        if (r.op === 'result' && r.ok) finish(r);
        else finish({ ok: false, message: r.op === 'result' ? failText(r) : errorText(r) });
      } catch (err) {
        finish({ ok: false, message: err.message });
      }
    };
    const back = () => {
      if (blinks || !open || !typed.length) return;
      typed.pop();
      showTyped();
    };
    const onKey = (e) => {
      const n = parseInt(e.key, 10);
      if (n >= 1 && n <= 9) tap(n);
      else if (e.key === 'Backspace') back();
    };
    for (let n = 1; n <= 9; n++) {
      keys.push(el('button', { type: 'button', textContent: String(n), onclick: () => tap(n) }));
    }
    document.addEventListener('keydown', onKey);
    const pad = el('div', { className: 'pad' }, ...keys);
    if (!blinks) pad.append(el('button', { type: 'button', className: 'del', textContent: 'Delete', onclick: back }));
    panel(
      el('h1', { textContent: blinks ? 'Count the blinks' : 'Enter the code' }),
      el('p', {
        textContent: blinks
          ? `The LED on ${deviceName()} blinks a ${digits}-digit code, one digit at a time. Count the blinks and tap the number; the next digit starts after you tap.`
          : `Type the ${digits}-digit code shown on ${deviceName()}.`,
      }),
      step, hint, pad,
    );
    showTyped();
    if (blinks) waitShown(1);
    else {
      hint.textContent = '';
      setOpen(true);
    }
  });
}

async function ledTiming() {
  let s;
  try {
    s = await startCheck('led-timing');
  } catch (e) {
    return { ok: false, message: e.message };
  }
  if (s.op === 'error') return { ok: false, message: errorText(s) };
  const result = link.authReply((m) => m.op === 'result', 60000);
  const button = el('button', { className: 'hold', textContent: 'Hold' });
  let down = false;
  const press = () => {
    if (down) return;
    down = true;
    button.classList.add('down');
    link.sendAuth({ op: 'press' }).catch(() => {});
  };
  const release = () => {
    if (!down) return;
    down = false;
    button.classList.remove('down');
    link.sendAuth({ op: 'release' }).catch(() => {});
  };
  button.addEventListener('pointerdown', (e) => {
    press();
    try {
      button.setPointerCapture(e.pointerId);     // keeps the release coming if the finger slides off
    } catch {
      // no capture for this pointer; pointerup on the button still releases
    }
  });
  button.addEventListener('pointerup', release);
  button.addEventListener('pointercancel', release);
  button.addEventListener('contextmenu', (e) => e.preventDefault());
  button.addEventListener('keydown', (e) => {
    if (e.key === ' ' || e.key === 'Enter') {
      e.preventDefault();
      if (!e.repeat) press();
    }
  });
  button.addEventListener('keyup', (e) => {
    if (e.key === ' ' || e.key === 'Enter') release();
  });
  panel(
    el('h1', { textContent: 'Hold while it is lit' }),
    el('p', { textContent: `Hold the button down while the LED on ${deviceName()} is on, and let go when it goes off. It goes on and off ${s.cycles ? `${s.cycles} times` : 'several times'}, slowly.` }),
    button,
  );
  button.focus();
  try {
    const r = await result;
    return r.ok ? r : { ok: false, message: failText(r) };
  } catch (e) {
    return { ok: false, message: e.message };
  }
}

// ---------------------------------------------------------------- start

$('reconnect').onclick = () => (wifi || device) && connect();
$('disconnect').onclick = () => {
  userDisconnect = true;
  if (wifi) {
    if (link) link.close();
    onDisconnected();
  } else if (device && device.gatt.connected) {
    device.gatt.disconnect();
  }
};
$('mock-drop').onclick = () => device && device.gatt.disconnect();

if ('serviceWorker' in navigator && location.protocol === 'https:') {
  navigator.serviceWorker.register('sw.js').catch((e) => console.warn('BLE-HTML: no offline cache', e));
}
if (wifi) connect();
else startScreen(mock ? 'Mock mode: a simulated device stands in for Bluetooth.' : '', true);
