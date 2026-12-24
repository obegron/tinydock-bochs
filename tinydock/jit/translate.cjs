"use strict";
// From collected regions (td_jit_collect) to a compiled module. Runs in a
// helper thread (when started as one), or where it is called.
const { isMainThread, parentPort, workerData } = require("node:worker_threads");
const { Jit, buildModule } = require("./jit.cjs");

class Translator {
  constructor(env, options) { this.jit = new Jit(env, options); this.options = options; }
  // One module. requests: { key, pAddr, mode, data }. block and size: its memory in
  // the emulator, for the used mark (8 bytes) and copies of instructions.
  translate({ id, requests, block, size }) {
    const jit = this.jit, made = [], out = { id, regions: [], rejected: [], errors: [], used: 0 };
    let t = performance.now();
    jit.block = this.options.shared ? 0 : block; jit.next = 8; jit.end = size;
    for (const { key, pAddr, mode, data } of requests) {
      let r; const next = jit.next; jit.stepped = 0;
      try { jit.load(data); r = jit.generate(pAddr, mode); } catch (e) { out.errors.push(e.stack); }
      if (!r) { out.rejected.push(key); jit.next = next; continue; }
      made.push(r.code); out.regions.push(this.describe(key, pAddr, r, data));
    }
    out.used = jit.next;
    if (made.length) {
      const bytes = buildModule(made, jit.shared()); out.size = bytes.length;
      out.generateMs = performance.now() - t; t = performance.now();
      try { out.module = new WebAssembly.Module(bytes); }
      catch (e) { out.errors.push(e.message); out.rejected.push(...out.regions.map(r => r.key)); out.regions = []; }
      out.compileMs = performance.now() - t;
    }
    return out;
  }
  // With a store, the VMs share these.
  array(n) { return new Uint8Array(this.options.shared ? new SharedArrayBuffer(n) : n); }
  // What the emulator has to know: code bytes as in TdRegion, and the copies to fill.
  describe(key, pAddr, r, data) {
    const jit = this.jit, page = new Uint8Array(data, jit.page, 4096);
    const code = r.order.flatMap(b => b.code).sort((a, b) => a.offset - b.offset), ranges = [];
    for (const i of code) { const l = ranges.at(-1); if (l && i.offset <= l[1]) l[1] = Math.max(l[1], i.end); else ranges.push([i.offset, i.end]); }
    const bytes = this.array(ranges.reduce((s, [a, b]) => s + 4 + b - a, 4));
    let at = 0, mask = 0;
    for (const [a, b] of ranges) {
      bytes[at++] = a & 255; bytes[at++] = a >> 8; bytes[at++] = (b - a) & 255; bytes[at++] = (b - a) >> 8;
      bytes.set(page.subarray(a, b), at); at += b - a;
      for (let l = a >> 7; l <= (b - 1) >> 7; l++) mask |= 1 << l;
    }
    const size = jit.o.instrSize, fills = this.array(jit.fills.length * (4 + size)), v = new DataView(fills.buffer);
    jit.fills.forEach(([to, from], n) => { v.setUint32(n * (4 + size), to, true); fills.set(jit.original(from), n * (4 + size) + 4); });
    return { key, pAddr, mode: r.mode, mask, bytes, fills, copies: jit.fills.length, blocks: r.order.length, instructions: code.length, stepped: jit.stepped };
  }
}
// Process-wide, for modules made from now on: regions are hot when they are
// made, so compile them at once, away from the guest, and optimise them soon.
function setFlags({ budget }) {
  const v8 = require("node:v8");
  v8.setFlagsFromString("--no-wasm-lazy-compilation");
  v8.setFlagsFromString(`--wasm-tiering-budget=${budget}`);
}
module.exports = { Translator, setFlags };

if (!isMainThread && workerData?.tdJit) {
  // Guests go first when many VMs keep the computer busy. Only Linux has a
  // priority for one thread; elsewhere this would be for the whole process.
  if (process.platform === "linux") try { require("node:os").setPriority(0, workerData.options.nice); } catch {}
  setFlags(workerData.options);
  const translator = new Translator(workerData.env, workerData.options);
  parentPort.on("message", request => parentPort.postMessage(translator.translate(request)));
}
