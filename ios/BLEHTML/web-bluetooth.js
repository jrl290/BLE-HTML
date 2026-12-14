// Web Bluetooth for the loader inside the iOS app. iOS browsers have no navigator.bluetooth, so this
// script, injected into the loader's own frame only (never into a device page's sandbox), provides the
// part of it the loader uses and passes each call to CoreBluetooth (BluetoothBridge.swift).
//
// Calls go out through window.webkit.messageHandlers.blehtml, whose replies resolve or reject the
// promise; an error comes back as "NameError: text" and becomes a DOMException of that name, as in
// Chrome. Notifications and disconnections come in through window.__blehtmlNative.
(() => {
  'use strict';
  const handler = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.blehtml;
  if (!handler || navigator.bluetooth) return;

  function domError(e) {
    const text = String((e && e.message) || e);
    const m = /^([A-Za-z]+Error): ([\s\S]*)$/.exec(text);
    return m ? new DOMException(m[2], m[1]) : new DOMException(text, 'NetworkError');
  }
  const call = (op, args = {}) => handler.postMessage({ op, ...args }).catch((e) => { throw domError(e); });

  // Full lowercase UUIDs, as Web Bluetooth reports them; 16- and 32-bit ones on the Bluetooth base.
  const BASE = '-0000-1000-8000-00805f9b34fb';
  function uuid(u) {
    if (typeof u === 'number') return u.toString(16).padStart(8, '0') + BASE;
    const s = String(u).toLowerCase();
    if (/^[0-9a-f]{4}$/.test(s)) return '0000' + s + BASE;
    if (/^[0-9a-f]{8}$/.test(s)) return s + BASE;
    if (/^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/.test(s)) return s;
    throw new TypeError(`Invalid UUID: '${u}'`);
  }

  function toBase64(v) {
    let bytes;
    if (v instanceof ArrayBuffer) bytes = new Uint8Array(v);
    else if (ArrayBuffer.isView(v)) bytes = new Uint8Array(v.buffer, v.byteOffset, v.byteLength);
    else throw new TypeError('The value must be an ArrayBuffer or an ArrayBufferView.');
    let s = '';
    for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
    return btoa(s);
  }

  function fromBase64(s) {
    const bin = atob(s || '');
    const bytes = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
    return new DataView(bytes.buffer);
  }

  const devices = new Map();     // id -> BluetoothDevice, for every device the user picked

  class BluetoothRemoteGATTCharacteristic extends EventTarget {
    constructor(service, id) {
      super();
      this.service = service;
      this.uuid = id;
      this.value = null;
    }

    args(extra) {
      this.service.device.gatt.check();
      return { device: this.service.device.id, service: this.service.uuid, characteristic: this.uuid, ...extra };
    }

    async readValue() {
      const value = fromBase64(await call('read', this.args()));
      this.value = value;
      this.dispatchEvent(new Event('characteristicvaluechanged'));
      return value;
    }

    async writeValueWithResponse(v) {
      await call('write', this.args({ data: toBase64(v), response: true }));
    }

    async writeValueWithoutResponse(v) {
      await call('write', this.args({ data: toBase64(v), response: false }));
    }

    writeValue(v) {
      return this.writeValueWithResponse(v);
    }

    async startNotifications() {
      await call('notify', this.args({ on: true }));
      return this;
    }

    async stopNotifications() {
      await call('notify', this.args({ on: false }));
      return this;
    }
  }

  class BluetoothRemoteGATTService {
    constructor(device, id) {
      this.device = device;
      this.uuid = id;
      this.isPrimary = true;
      this.chars = new Map();
    }

    async getCharacteristic(u) {
      const id = uuid(u);
      const c = this.chars.get(id);
      if (!c) throw new DOMException(`No Characteristics matching UUID ${id} found in Service with UUID ${this.uuid}.`, 'NotFoundError');
      return c;
    }

    async getCharacteristics(u) {
      const all = [...this.chars.values()];
      return u === undefined ? all : all.filter((c) => c.uuid === uuid(u));
    }
  }

  class BluetoothRemoteGATTServer {
    constructor(device) {
      this.device = device;
      this.connected = false;
      this.services = new Map();
      this.epoch = 0;          // the native connection this object belongs to
    }

    check() {
      if (!this.connected) throw new DOMException('GATT Server is disconnected. Cannot perform GATT operations.', 'NetworkError');
    }

    async connect() {
      const r = await call('connect', { device: this.device.id });
      this.services = new Map();
      for (const s of r.services) {
        const svc = new BluetoothRemoteGATTService(this.device, s.uuid);
        for (const c of s.characteristics) svc.chars.set(c, new BluetoothRemoteGATTCharacteristic(svc, c));
        this.services.set(s.uuid, svc);
      }
      this.epoch = r.epoch;
      this.connected = true;
      return this;
    }

    // As in Chrome: connected turns false at once and gattserverdisconnected fires; the native
    // disconnection that follows belongs to the old epoch and is ignored.
    disconnect() {
      if (!this.connected) return;
      this.connected = false;
      call('disconnect', { device: this.device.id }).catch(() => {});
      this.device.dispatchEvent(new Event('gattserverdisconnected'));
    }

    async getPrimaryService(u) {
      this.check();
      const id = uuid(u);
      const s = this.services.get(id);
      if (!s) throw new DOMException(`No Services matching UUID ${id} found in Device.`, 'NotFoundError');
      return s;
    }

    async getPrimaryServices(u) {
      this.check();
      const all = [...this.services.values()];
      return u === undefined ? all : all.filter((s) => s.uuid === uuid(u));
    }
  }

  class BluetoothDevice extends EventTarget {
    constructor(id, name) {
      super();
      this.id = id;
      this.name = name;
      this.gatt = new BluetoothRemoteGATTServer(this);
    }
  }

  const bluetooth = {
    // Shows the app's device list for devices advertising one of the filters' services.
    async requestDevice(options = {}) {
      const services = [];
      for (const f of options.filters || []) for (const s of f.services || []) services.push(uuid(s));
      if (!services.length) throw new TypeError('requestDevice() in this app needs filters with services.');
      const r = await call('requestDevice', { services });
      let d = devices.get(r.id);
      if (!d) {
        d = new BluetoothDevice(r.id, r.name);
        devices.set(r.id, d);
      } else if (r.name) {
        d.name = r.name;
      }
      return d;
    },
    async getAvailability() {
      return true;
    },
    async getDevices() {
      return [...devices.values()];
    },
  };
  Object.defineProperty(navigator, 'bluetooth', { value: bluetooth, enumerable: true });

  window.__blehtmlNative = Object.freeze({
    value(id, service, characteristic, data) {
      const d = devices.get(id);
      const s = d && d.gatt.connected && d.gatt.services.get(service);
      const c = s && s.chars.get(characteristic);
      if (!c) return;
      c.value = fromBase64(data);
      c.dispatchEvent(new Event('characteristicvaluechanged'));
    },
    disconnected(id, epoch) {
      const d = devices.get(id);
      if (!d || !d.gatt.connected || d.gatt.epoch !== epoch) return;
      d.gatt.connected = false;
      d.dispatchEvent(new Event('gattserverdisconnected'));
    },
  });
})();
