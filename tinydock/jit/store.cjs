"use strict";
// Lets the VMs of one process share translated code. On the main thread:
//   const store = require("./jit/driver.cjs").store({ limit });  // MB of WebAssembly
//   const port = store.port();   // for one VM: options.port of start() in its worker
// A VM sends what it translated, and gets what others did. The compiled code
// itself is shared, V8 has it once. A piece is for one address, mode and code:
// the emulator compares the code each time that it decodes the page, so a VM
// never runs a piece for other code than its own. env is all else that a
// piece depends on: only VMs where it is the same share.
const { MessageChannel } = require("node:worker_threads");
const MB = 1 << 20;
const sameBytes = (a, b) => a.length === b.length && Buffer.compare(a, b) === 0;

class Store {
  constructor({ limit = 64 } = {}) {
    this.limit = limit * MB; this.total = 0; this.id = 0;
    this.entries = new Map(); // by id, what was used last at the end
    this.places = new Map();  // env and key to the entries with a region there
    this.vms = new Map();     // port to env
  }
  port() {
    const { port1, port2 } = new MessageChannel();
    port1.on("message", m => this.receive(port1, m));
    port1.on("close", () => this.vms.delete(port1));
    port1.unref();
    return port2;
  }
  receive(port, { hello, add, used }) {
    if (hello !== undefined) {
      this.vms.set(port, hello);
      const entries = [...this.entries.values()].filter(e => e.env === hello);
      if (entries.length) port.postMessage({ entries });
    }
    if (used !== undefined) { const e = this.entries.get(used); if (e) { this.entries.delete(used); this.entries.set(used, e); } }
    if (add) this.add(port, add);
  }
  place(env, key) { return key + " " + env; }
  known(env, { key, bytes }) { return !!this.places.get(this.place(env, key))?.some(e => e.regions.some(r => r.key === key && sameBytes(r.bytes, bytes))); }
  add(port, entry) {
    const env = this.vms.get(port);
    if (env === undefined || entry.size > this.limit / 4 || entry.regions.every(r => this.known(env, r))) return;
    entry.id = ++this.id; entry.env = env;
    this.entries.set(entry.id, entry); this.total += entry.size;
    for (const { key } of entry.regions) { const at = this.place(env, key), list = this.places.get(at); if (list) list.push(entry); else this.places.set(at, [entry]); }
    const drop = [];
    for (const e of this.entries.values()) { if (this.total <= this.limit) break; drop.push(e.id); this.remove(e); }
    for (const [to, its] of this.vms) if (drop.length || to !== port && its === env) to.postMessage({ entries: to !== port && its === env ? [entry] : [], drop });
  }
  remove(e) {
    this.entries.delete(e.id); this.total -= e.size;
    for (const { key } of e.regions) { const at = this.place(e.env, key), left = this.places.get(at)?.filter(x => x !== e); if (left?.length) this.places.set(at, left); else this.places.delete(at); }
  }
  report() { return { entries: this.entries.size, bytes: this.total, vms: this.vms.size }; }
}

// The side of a VM.
class Shared {
  constructor(port, env) {
    this.port = port; this.places = new Map(); this.entries = new Map(); this.told = new Set();
    port.on("message", ({ entries = [], drop = [] }) => {
      for (const e of entries) { this.entries.set(e.id, e); for (const r of e.regions) { const l = this.places.get(r.key); if (l) l.push(e); else this.places.set(r.key, [e]); } }
      for (const id of drop) this.forget(id);
    });
    port.unref();
    port.postMessage({ hello: env });
  }
  has(key) { return this.places.has(key); }
  // An entry with a region for this place and this code. page: the guest's.
  find(key, page) {
    return this.places.get(key)?.find(e => e.regions.some(r => r.key === key && sameCode(r.bytes, page)));
  }
  used(e) { if (!this.told.has(e.id)) { this.told.add(e.id); this.port.postMessage({ used: e.id }); } }
  add(entry) { this.port.postMessage({ add: entry }); }
  forget(id) {
    const e = this.entries.get(id); if (!e) return;
    this.entries.delete(id); this.told.delete(id);
    for (const { key } of e.regions) { const left = this.places.get(key)?.filter(x => x !== e); if (left?.length) this.places.set(key, left); else this.places.delete(key); }
  }
}
// bytes as in TdRegion: offset, length and code of each part, then zeros.
function sameCode(bytes, page) {
  for (let at = 0; ;) {
    const offset = bytes[at] | bytes[at + 1] << 8, length = bytes[at + 2] | bytes[at + 3] << 8; at += 4;
    if (!length) return true;
    for (let n = 0; n < length; n++) if (bytes[at + n] !== page[offset + n]) return false;
    at += length;
  }
}
module.exports = { Store, Shared, sameCode };
