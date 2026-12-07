// Runs a device page in a sandboxed iframe (opaque origin: no access to the loader's storage or
// Bluetooth permission) and passes Channel messages between it and the loader (SPEC.md sections 7, 8).

const CSP = "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; " +
  "img-src data: blob:; font-src data:; media-src data: blob:";

// Runs inside the sandbox before any of the page's scripts, with the device's Info and the connection
// state already set, so a page can read blehtml.info and blehtml.connected while it loads. INFO and
// CONNECTED are replaced by JSON with "<" escaped, so nothing in Info can end the script.
const BRIDGE = `(() => {
  const queue = [];
  let handler = null;
  const api = {
    info: INFO,
    connected: CONNECTED,
    onstatus: null,
    send(data) {
      let u8;
      if (typeof data === 'string') u8 = new TextEncoder().encode(data);
      else if (data instanceof ArrayBuffer) u8 = new Uint8Array(data.slice(0));
      else if (ArrayBuffer.isView(data)) u8 = new Uint8Array(data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength));
      else throw new TypeError('blehtml.send() takes a string, an ArrayBuffer or a typed array');
      parent.postMessage({ blehtml: 'send', data: u8.buffer }, '*', [u8.buffer]);
    },
  };
  Object.defineProperty(api, 'onmessage', {
    get: () => handler,
    set: (fn) => {
      handler = fn;
      while (handler && queue.length) handler(queue.shift());
    },
  });
  addEventListener('message', (e) => {
    if (e.source !== parent || !e.data || typeof e.data.blehtml !== 'string') return;
    const m = e.data;
    if (m.blehtml === 'message') {
      const u8 = new Uint8Array(m.data);
      if (handler) handler(u8); else queue.push(u8);
    } else if (m.blehtml === 'status') {
      api.connected = m.connected;
      if (api.onstatus) api.onstatus(m.connected);
    } else if (m.blehtml === 'info') {
      api.info = m.info;
      api.connected = m.connected;
    }
  });
  Object.defineProperty(window, 'blehtml', { value: api, enumerable: true });
  parent.postMessage({ blehtml: 'ready' }, '*');
})();`;

// The page with the CSP and the bridge put right after the doctype, so nothing in the page runs first.
export function pageDocument(html, info = null, connected = false) {
  const json = (v) => JSON.stringify(v).replace(/</g, '\\u003c');
  const bridge = BRIDGE.replace('INFO', () => json(info)).replace('CONNECTED', () => json(!!connected));
  const inject = `<meta http-equiv="Content-Security-Policy" content="${CSP}"><script>${bridge}</` + 'script>';
  const d = /^\s*<!doctype[^>]*>/i.exec(html);
  if (d) return d[0] + inject + html.slice(d[0].length);
  return '<!doctype html>' + inject + html;
}

export class Sandbox {
  constructor(host, html, info) {
    this.info = info;
    this.connected = true;
    this.ready = false;
    this.pending = [];
    this.onsend = null;                       // (Uint8Array) => void: page -> device
    this.frame = document.createElement('iframe');
    this.frame.setAttribute('sandbox', 'allow-scripts allow-forms allow-modals');
    this.frame.setAttribute('title', info.name || 'device page');
    this.frame.className = 'device-page';
    this.listener = (e) => this.fromPage(e);
    addEventListener('message', this.listener);
    this.frame.srcdoc = pageDocument(html, info, this.connected);
    host.replaceChildren(this.frame);
  }

  post(msg, transfer) {
    if (!this.ready) {
      this.pending.push([msg, transfer]);
      return;
    }
    this.frame.contentWindow.postMessage(msg, '*', transfer || []);
  }

  fromPage(e) {
    if (e.source !== this.frame.contentWindow || !e.data || typeof e.data.blehtml !== 'string') return;
    const m = e.data;
    if (m.blehtml === 'ready') {
      this.ready = true;
      this.frame.contentWindow.postMessage({ blehtml: 'info', info: this.info, connected: this.connected }, '*');
      for (const [msg, transfer] of this.pending.splice(0)) this.frame.contentWindow.postMessage(msg, '*', transfer || []);
    } else if (m.blehtml === 'send' && m.data instanceof ArrayBuffer && this.onsend) {
      this.onsend(new Uint8Array(m.data));
    }
  }

  deliver(bytes) {
    const copy = bytes.slice().buffer;
    this.post({ blehtml: 'message', data: copy }, [copy]);
  }

  status(connected) {
    this.connected = connected;
    this.post({ blehtml: 'status', connected });
  }

  destroy() {
    removeEventListener('message', this.listener);
    this.frame.remove();
  }
}
