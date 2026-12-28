"use strict";
// Translates the guest code that runs most to WebAssembly while the guest runs.
// The launcher starts it in the emulator's worker, and runs the slices with it:
//   const jit = require("./jit/driver.cjs").start(Module, { limit, log });
//   jit.run()      instead of Module._td_run()
//   jit.capture()  before the memory is saved: takes everything out of it
//   jit.set(), jit.report()  for tests and measurements
// It chooses code from samples of where the guest is, has a helper thread
// translate it, installs the result between slices, and frees what was not
// used for longest.
const path = require("node:path");
const { Worker } = require("node:worker_threads");
const { environment, COUNTERS } = require("./jit.cjs");
const fs = require("node:fs"), os = require("node:os");
const { Translator, setFlags } = require("./translate.cjs");
const { Store, Shared, sameCode } = require("./store.cjs");
const MB = 1 << 20, KEYS = 200000;
// A place in the code as one number: the physical address, and above it the mode
// (see TD_JIT_HIGH in tdjit.cc). Memory above 3 GB is above 4 GB for the guest.
const SPACE = 2 ** 40, addressOf = key => key % SPACE, modeOf = key => Math.floor(key / SPACE);
// limit: MB of WebAssembly to keep; the compiled code is about four times that.
// threshold: samples that make code hot. Every fade ms, half of them are forgotten
// (0: never), so that code which hardly runs does not get there in the end.
// What runs all the time gets there at threshold / fade samples a second: change
// both together. Fewer samples made first starts slower, not faster: most of what
// they translated ran too seldom to be worth it.
// flood: a large program that starts fills the memory for translated code again
// and again, mostly with code that does not stay hot. So the threshold rises to
// four times as much when that memory is 3/4 full (from 1/2 on) and this many
// regions were asked for lately; with fewer of either it rises less (0: never).
// nice: the priority of the helper thread (Linux). pending: modules that the
// helper thread may have waiting. The computer is not full when the guest gets this
// share of a core, after settle measurements of 50 ms of work each, and when no
// more CPUs are busy than there are real cores (idle: this many times that), or
// than 3/4 of the CPUs if these share no cores. See measure().
// full: samples that make code hot while the computer is full, one module at a
// time (0: nothing is translated then). after: ms of work that a guest must have done
// before that, since for one that lives only a few seconds it does not pay.
// port: to a store that VMs of this process share, see store.cjs. What another VM
// translated is used at the first sample, also when the computer is full.
// For tests: thread: false translates between slices, eager translates code
// when it is decoded (1: of programs, 2: all), delay lets results arrive this
// many ms late, and links is the number of TLB flushes after which to start over.
const DEFAULTS = { on: true, limit: 48, threshold: 6, budget: 1000000, batch: 64, maxInstructions: 400, nice: 10, share: 0.96, full: 60, after: 10000, idle: 1, settle: 4, pending: 4, gather: 1000,
  thread: true, eager: 0, delay: 0, fade: 16000, flood: 500, links: 0xc0000000, log() {} };

// CPU time of this thread in ms. Older versions of Node cannot tell: then the
// guest counts as having a core for itself.
const threadCpu = process.threadCpuUsage ? () => { const { user, system } = process.threadCpuUsage(); return (user + system) / 1000; } : () => performance.now();

// How many CPUs of the computer were busy since the last look?
class Cpus {
  constructor() {
    this.cores = this.count = os.cpus().length || 1;
    try {
      const dir = "/sys/devices/system/cpu", shared = n => fs.readFileSync(`${dir}/${n}/topology/thread_siblings_list`, "utf8");
      this.cores = new Set(fs.readdirSync(dir).filter(n => /^cpu\d+$/.test(n) && fs.existsSync(`${dir}/${n}/topology`)).map(shared)).size || this.count;
    } catch { if (process.arch === "x64") this.cores = Math.ceil(this.count / 2); } // usually two share a core
    this.full = Math.min(this.cores, 0.75 * this.count);
    this.last = this.times();
  }
  times() { // [idle, all]
    try {
      const t = /^cpu +(.*)/.exec(fs.readFileSync("/proc/stat", "utf8"))[1].split(" ").slice(0, 8).map(Number);
      return [t[3] + t[4], t.reduce((a, b) => a + b)];
    } catch {
      return os.cpus().reduce(([idle, all], { times: t }) => [idle + t.idle, all + t.user + t.nice + t.sys + t.irq + t.idle], [0, 0]);
    }
  }
  busy() {
    const [idle, all] = this.last, now = this.last = this.times();
    return now[1] > all ? this.count * (1 - (now[0] - idle) / (now[1] - all)) : 0;
  }
}

class Driver {
  constructor(M, options) {
    this.M = M; this.memory = M.wasmMemory; this.table = M.wasmTable;
    const { log, port, ...rest } = this.options = { ...DEFAULTS, ...options, shared: !!options?.port };
    this.log = log; this.settings = rest; // what the helper thread gets
    this.env = environment(M, rest);
    this.imports = { e: { m: this.memory, t: this.table, link: M._td_jit_link, place: M._td_jit_place, dispatch: M._td_jit_dispatch } };
    this.on = false;
    // regions: how many there are per place; other code can come to the same place
    this.counts = new Map(); this.regions = new Map(); this.asked = new Set();
    this.samples = M._td_jit_samples() >>> 0;
    this.base = this.env.o.base = this.table.length; // the first place in the table for regions
    // with all that a translation depends on, besides the code and its mode
    if (port) this.shared = new Shared(port, JSON.stringify([this.env.o, this.env.names.length, rest.maxInstructions, rest.skip]));
    this.modules = new Set(); this.natives = new Map(); this.total = 0; this.epoch = 0; this.aged = 0;
    this.wanted = new Set(); this.since = 0; // hot code that is not asked for yet, see choose()
    this.waiting = new Map(); this.id = 0;  // requested modules and their memory
    this.busy = this.used = this.share = this.measured = this.worked = 0; this.crowded = true; // see measure()
    this.cpus = new Cpus(); this.checked = performance.now(); this.load = undefined;
    this.places = []; this.retired = [];    // free places in the table, and those that old decoded code can still name
    this.faded = this.told = performance.now(); this.recent = 0; // see threshold()
    this.stats = { regions: 0, modules: 0, bytes: 0, generateMs: 0, compileMs: 0, guestInstructions: 0, blocks: 0, stepped: 0, rejected: 0, stale: 0, freed: 0, changed: 0, shared: 0, postponed: 0, restarts: 0, errors: 0 };
    M.tdJitTranslate = (low, high) => {
      if (this.inside || !this.on) return;
      this.inside = true; this.request([low + high * 2 ** 32], true); this.inside = false;
    };
    this.set(rest);
  }
  set(options) {
    Object.assign(this.options, options);
    const { on, eager } = this.options;
    if (on !== this.on) {
      this.on = on;
      // Drops all decoded code, so not when it starts.
      if (!on || this.detached) this.M._td_jit_attach_all(on ? 1 : 0);
      this.detached = !on;
    }
    this.M._td_jit_set_running(on ? 1 : 0);
    this.M._td_jit_set_eager(eager);
  }
  // Starts with the first request: until then a VM has no need for it.
  helper() {
    if (this.worker) return this.worker;
    this.worker = new Worker(path.join(__dirname, "translate.cjs"), { workerData: { tdJit: true, env: this.env, options: this.settings }, execArgv: [], env: {} });
    this.worker.unref();
    const receive = m => this.install(m);
    this.worker.on("message", m => this.options.delay ? setTimeout(receive, this.options.delay, m) : receive(m));
    // The guest does not need it: what is translated stays, and nothing is added.
    this.worker.on("error", e => { this.error(e); this.failed = true; this.drop(); });
    return this.worker;
  }
  error(e) { if (this.stats.errors++ < 5) this.log(`jit: ${e?.stack ?? e}`); }
  run() {
    const begin = performance.now(), cpu = threadCpu();
    const result = this.M._td_run(), n = this.M._td_jit_take_samples();
    this.busy += performance.now() - begin; this.used += threadCpu() - cpu;
    if (this.busy > 50) this.measure();
    if (n && this.on && !this.failed) {
      if (!this.crowded || this.old() || this.shared?.places.size) this.choose(n);
      else this.stats.postponed += n;
    }
    if (this.wanted.size && this.on && !this.failed) this.ask();
    if (this.stamp() > this.options.links) this.restart();
    return result;
  }
  // Is there room for the helper threads? Translating as usual while the computer is
  // full slows the guests down, for instance when many VMs start at the same time.
  // Then only what is very hot pays, see threshold().
  // Two things tell: which part of a core the guest gets when it runs, and how
  // many CPUs are busy, compared with the real cores: two busy CPUs that share a
  // core slow each other down, though each guest seems to have one for itself.
  // Both have a gap between stop and go, so that it does not switch all the time.
  measure() {
    const { settle, share, idle } = this.options;
    this.share += (Math.min(1, this.used / this.busy) - this.share) / Math.min(++this.measured, 8);
    this.worked += this.used; this.busy = this.used = 0;
    const now = performance.now(), before = this.crowded;
    if (now - this.checked > 200) { this.load = this.cpus.busy(); this.checked = now; }
    if (!share) this.crowded = false; // for tests
    else if (this.measured < settle || this.load === undefined) return;
    else if (this.crowded) this.crowded = this.share < share || this.load > Math.max(1.5, idle * this.cpus.full);
    else this.crowded = this.share < share - 0.04 || this.load > Math.max(2, 1.25 * idle * this.cpus.full);
    if (this.crowded && !before) this.wanted.clear(); // not hot enough now: they come again with more samples
  }
  // Has the guest worked long enough to translate on a full computer?
  old() { return this.options.full && this.worked >= this.options.after; }
  choose(n) {
    const s = new Uint32Array(this.memory.buffer, this.samples, n * 2), hot = [];
    if (this.counts.size > KEYS) this.counts.clear();
    if (this.options.fade && performance.now() - this.faded > this.options.fade) this.fade();
    const threshold = this.threshold();
    for (let i = 0; i < n; i++) {
      const key = s[2 * i] + s[2 * i + 1] * 2 ** 32, c = (this.counts.get(key) ?? 0) + 1;
      this.counts.set(key, c);
      // at samples 1, 2, 4 and so on: another VM can have other code there
      if (this.shared?.has(key) && !(c & (c - 1)) && !this.regions.has(key) && this.adopt(key)) continue;
      if (c < threshold || this.asked.has(key) || this.wanted.has(key)) continue;
      if (!this.regions.has(key)) hot.push(key);
      else { this.counts.delete(key); if (this.changed(key)) { hot.push(key); this.stats.changed++; } }
    }
    if (hot.length && !this.wanted.size) this.since = performance.now();
    for (const key of hot) this.wanted.add(key);
    this.ask();
  }
  // Ask for modules: full ones at once, others when their first region has waited.
  // V8 puts the code of each module in a place of its own, and going from one to
  // another is slow: the fewer modules, the better. The first ones are needed soon,
  // but what gets hot when there is much already can wait longer, up to gather ms.
  ask() {
    const { batch, gather, thread } = this.options, pending = this.crowded ? 1 : this.options.pending;
    if (!this.wanted.size || this.wanted.size < batch && performance.now() - this.since < Math.min(gather, 20 + this.regions.size / 2)) return;
    const hot = [...this.wanted]; this.wanted.clear();
    for (let i = 0; i < hot.length; i += batch) {
      // The rest comes again with later samples.
      if (this.waiting.size >= pending) { this.stats.postponed += hot.length - i; break; }
      this.request(hot.slice(i, i + batch), !thread);
    }
  }
  // Samples that make code hot now: more of them when a lot is translated and little
  // room is left, and when the computer is full.
  threshold() {
    const { flood, fade } = this.options, now = performance.now();
    const threshold = !this.crowded ? this.options.threshold : this.old() ? Math.max(this.options.full, this.options.threshold) : Infinity;
    if (!flood || this.crowded) return threshold;
    this.recent *= Math.exp((this.told - now) / (fade || 16000)); this.told = now;
    const full = Math.min(1, Math.max(0, 4 * this.total / (this.options.limit * MB) - 2));
    return threshold * (1 + 3 * full * Math.min(1, this.recent / flood));
  }
  // Half of the samples are forgotten from time to time. Otherwise a guest that
  // is almost idle collects enough of them for all it ever does, and translates
  // forever what hardly runs.
  fade() {
    this.faded = performance.now();
    for (const [key, c] of this.counts) if (c > 1) this.counts.set(key, c >> 1); else this.counts.delete(key);
  }
  // Is code decoded at this place that no region is for?
  changed(key) {
    const v = new DataView(this.memory.buffer), o = this.env.o, pAddr = addressOf(key), mode = modeOf(key);
    const at = (pAddr % o.entryCount) ^ mode; // or at the second place, see icache.h
    const e = [at, at ^ 65].map(i => o.entries + i * o.entrySize).find(e => Number(v.getBigUint64(e, true)) === pAddr);
    return e !== undefined && v.getUint32(v.getUint32(e + 16, true), true) < this.base; // its handler
  }
  // Use what another VM translated, if the code is the same: this region, and
  // the others of its module that fit. The rest would only be in the way.
  adopt(key) {
    const { M } = this, page = this.page(key), e = page && this.shared.find(key, page);
    const block = e && M._malloc(e.used) >>> 0;
    if (!block) return false;
    new DataView(this.memory.buffer).setBigUint64(block, 1n, true);
    this.enter(e, block, r => {
      if (this.regions.has(r.key)) return false;
      const page = this.page(r.key);
      return page && sameCode(r.bytes, page);
    });
    this.shared.used(e);
    return true;
  }
  // The guest's page with this place, if the code there is decoded. Until the next collect.
  page(key) {
    const p = this.M._td_jit_collect(addressOf(key), modeOf(key), 1) >>> 0;
    return p ? new Uint8Array(this.memory.buffer, p + new Uint32Array(this.memory.buffer, p, 1)[0] - 4096, 4096) : undefined;
  }
  request(keys, here) {
    const { M } = this, requests = [];
    let instructions = 0;
    for (const key of keys) {
      if (this.asked.has(key) || here && this.shared?.has(key) && this.adopt(key)) continue;
      const pAddr = addressOf(key), mode = modeOf(key), p = M._td_jit_collect(pAddr, mode, this.options.maxInstructions) >>> 0;
      if (!p) { this.reject(key); continue; }
      const head = new Uint32Array(this.memory.buffer, p, 3);
      instructions += head[2];
      requests.push({ key, pAddr, mode, data: this.memory.buffer.slice(p, p + head[0]) }); this.asked.add(key);
    }
    if (!requests.length) return;
    this.recent += requests.length;
    const size = 8 + 64 * instructions, block = M._malloc(size) >>> 0;
    if (!block) { for (const r of requests) this.reject(r.key); return; }
    new DataView(this.memory.buffer).setBigUint64(block, 1n, true);
    const request = { id: ++this.id, requests, block, size };
    this.waiting.set(request.id, block);
    if (here) {
      if (!this.translator) { setFlags(this.options); this.translator = new Translator(this.env, this.options); }
      this.install(this.translator.translate(request));
    } else this.helper().postMessage(request, requests.map(r => r.data));
  }
  reject(key) { this.stats.rejected++; this.counts.delete(key); this.asked.delete(key); }
  // A free place in the table. Decoded code can name a freed one until the next flush.
  place() {
    const flushes = this.M._td_jit_flush_count() >>> 0;
    if (!this.places.length && this.retired.length && flushes !== this.looked) {
      this.looked = flushes;
      this.retired = this.retired.filter(([place, at]) => at === flushes || !this.places.push(place));
    }
    return this.places.pop() ?? this.table.grow(1);
  }
  install(m) {
    const block = this.waiting.get(m.id);
    if (!this.waiting.delete(m.id)) return; // dropped since
    m.errors.forEach(e => this.error(e));
    for (const key of m.rejected) this.reject(key);
    this.stats.generateMs += m.generateMs ?? 0; this.stats.compileMs += m.compileMs ?? 0;
    this.enter(m, block);
    if (this.shared && m.regions.length) this.shared.add({ module: m.module, regions: m.regions, size: m.size, used: m.used });
  }
  // Put a module to work. block: its memory in the emulator. fits: which regions
  // to take, for a module of another VM.
  enter(m, block, fits) {
    const { M, stats } = this;
    let instance;
    if (m.regions.length) try { instance = new WebAssembly.Instance(m.module, { e: { ...this.imports.e, b: block } }); }
    catch (e) { this.error(e); for (const r of m.regions) this.reject(r.key); }
    if (!instance) { M._free(block); return; }
    if (!fits) M._td_jit_shrink(block, m.used); // to a smaller size: it stays in its place
    // A module can come more than once, for other regions of it. V8 has it once, and
    // all of it as long as one of them is in use.
    const native = this.natives.get(m.module) ?? { size: m.size, uses: 0 }, module = { native, module: m.module, block, epoch: this.epoch, regions: [] };
    m.regions.forEach((r, n) => {
      if (fits && !fits(r)) return;
      const p = M._malloc(r.bytes.length) >>> 0, f = p && M._malloc(r.fills.length || 1) >>> 0;
      if (!f) { M._free(p); this.reject(r.key); return; }
      const place = this.place(), heap = new Uint8Array(this.memory.buffer);
      this.asked.delete(r.key); this.regions.set(r.key, (this.regions.get(r.key) ?? 0) + 1);
      this.table.set(place, instance.exports["f" + n]);
      heap.set(r.bytes, p); heap.set(r.fills, f);
      const v = new DataView(this.memory.buffer), each = 4 + this.env.o.instrSize;
      for (let at = f; at < f + r.fills.length; at += each) v.setUint32(at, block + v.getUint32(at, true), true);
      M._td_jit_fill(f, r.copies); M._free(f);
      if (!M._td_jit_add(r.pAddr, r.mode, r.mask, place, p)) stats.stale++;
      module.regions.push([r.key, place]);
      stats.regions++; if (fits) stats.shared++; stats.blocks += r.blocks; stats.guestInstructions += r.instructions; stats.stepped += r.stepped;
    });
    this.modules.add(module); stats.modules++;
    if (!native.uses++) { this.natives.set(m.module, native); this.total += m.size; stats.bytes += m.size; }
    this.limit();
  }
  // Which modules ran since the last look?
  age() {
    const v = new DataView(this.memory.buffer);
    this.epoch++;
    for (const m of this.modules) if (v.getUint32(m.block, true)) { m.epoch = this.epoch; v.setUint32(m.block, 0, true); }
    this.aged = this.stats.bytes;
  }
  // Look after every eighth of the limit. Above it, free what ran longest ago.
  limit() {
    const limit = this.options.limit * MB;
    if (this.stats.bytes - this.aged > limit / 8) this.age();
    if (this.total <= limit) return;
    this.age();
    for (const m of [...this.modules].sort((a, b) => a.epoch - b.epoch)) {
      if (this.total <= limit * 3 / 4) break;
      this.free(m);
    }
  }
  free(m) {
    const { M } = this, flushes = M._td_jit_flush_count() >>> 0;
    for (const [key, place] of m.regions) {
      this.table.set(place, M._td_jit_pending); // decoded code and links can still go there
      M._td_jit_remove(addressOf(key), place);
      this.retired.push([place, flushes]); this.counts.delete(key);
      const left = this.regions.get(key) - 1; if (left) this.regions.set(key, left); else this.regions.delete(key);
    }
    M._free(m.block);
    this.modules.delete(m); if (!--m.native.uses) { this.natives.delete(m.module); this.total -= m.native.size; } this.stats.freed += m.regions.length;
  }
  // Forget what the helper thread still works on.
  drop() {
    for (const block of this.waiting.values()) this.M._free(block);
    this.waiting.clear(); this.asked.clear(); this.wanted.clear();
  }
  stamp() { return new DataView(this.memory.buffer).getUint32(this.env.o.linkStamp, true); }
  // The stamps that say if a link is still valid are nearly used up. Regions
  // keep links, so all of them go before the stamps start at 0 again.
  restart() {
    this.drop();
    for (const m of [...this.modules]) this.free(m);
    this.M._td_jit_restart(); this.stats.restarts++;
  }
  // Translated code is not saved: a restored VM is faster without (it would
  // have to compile all of it first), and does not need this driver at all.
  capture() {
    if (this.detached) this.M._td_jit_attach_all(1);
    this.on = false; this.drop();
    for (const m of [...this.modules]) this.free(m);
    this.M._td_jit_set_eager(0); this.M._td_jit_set_running(0); this.M._td_jit_clear();
  }
  report() {
    const v = new DataView(this.memory.buffer), counts = {}, { counters, icount } = this.env.o;
    if (counters) COUNTERS.forEach((n, i) => { counts[n] = Number(v.getBigUint64(counters + i * 8, true)); });
    if (counters) counts.stepsOf = Object.fromEntries(this.env.names.map((n, op) => [n, Number(v.getBigUint64(this.env.o.stepsOf + op * 8, true))]).filter(x => x[1]).sort((a, b) => b[1] - a[1]).slice(0, 60));
    return { ...this.stats, kept: this.total, table: this.table.length - this.base, icount: Number(v.getBigUint64(icount, true)), waiting: this.waiting.size, ...counts };
  }
}
// For the main thread of a process with several VMs, see store.cjs.
exports.store = options => new Store(options);
exports.start = (M, options) => {
  if (!M._td_jit_restart) throw new Error("This emulator was built without the JIT");
  return new Driver(M, options);
};
