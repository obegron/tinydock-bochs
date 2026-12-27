"use strict";
// Translates regions of decoded guest code to WebAssembly (see JIT-NOTES.md and
// bochs/cpu/tdjit.h). A region is a set of basic blocks in one code page,
// entered at one place. Guest registers are in locals, flags are computed when
// something needs them, and everything unusual (TLB miss, MMIO, a store to a
// page with code, instructions not known here) runs the interpreter's own
// handler for that one instruction, with the state written back.

const { describe, V } = require("./vector.cjs");
const LAYOUT = ["regs", "rip", "prevRip", "icount", "lastSync", "asyncEvent", "flagResult", "flagAux", "tlb",
  "alignMask", "userPl", "entries", "pool", "mode", "fsBase", "gsBase", "countdown", "stamps",
  "tlbSize", "tlbCount", "tlbPpf", "tlbHost", "tlbAccess", "instrSize", "entrySize", "entryCount",
  "inserted", "countdownSize", "poolCount", "pageBias", "pageAddr", "xmm", "linkStamp", "jumps", "jumpCount", "crc", "features",
  "depth", "waiting", "waitingSize"];

// ---- WebAssembly encoding
const I32 = 0x7f, I64 = 0x7e, V128 = 0x7b, VOID = 0x40;
function uleb(out, n) { do { let b = n % 128; n = Math.floor(n / 128); out.push(n ? b | 128 : b); } while (n); }
function sleb(out, n) { // BigInt or number
  n = BigInt(n);
  for (;;) { const b = Number(n & 127n); n >>= 7n; if ((n === 0n && !(b & 64)) || (n === -1n && b & 64)) { out.push(b); return; } out.push(b | 128); }
}
const O = { // opcodes without immediates
  unreachable: 0x00, return: 0x0f, drop: 0x1a, select: 0x1b,
  i32eqz: 0x45, i32eq: 0x46, i32ne: 0x47, i32lt_s: 0x48, i32lt_u: 0x49, i32ge_s: 0x4e, i32ge_u: 0x4f,
  i64eqz: 0x50, i64eq: 0x51, i64ne: 0x52, i64lt_s: 0x53, i64lt_u: 0x54, i64gt_s: 0x55, i64gt_u: 0x56, i64le_s: 0x57, i64le_u: 0x58, i64ge_s: 0x59, i64ge_u: 0x5a,
  i32add: 0x6a, i32sub: 0x6b, i32and: 0x71, i32or: 0x72, i32xor: 0x73, i32shl: 0x74, i32shr_s: 0x75, i32shr_u: 0x76, i32rotl: 0x77,
  i64clz: 0x79, i64ctz: 0x7a, i64popcnt: 0x7b, i64add: 0x7c, i64sub: 0x7d, i64mul: 0x7e, i64and: 0x83, i64or: 0x84, i64xor: 0x85, i64shl: 0x86, i64shr_s: 0x87, i64shr_u: 0x88, i64rotl: 0x89, i64rotr: 0x8a,
  wrap: 0xa7, extend_s: 0xac, extend_u: 0xad, i32ext8: 0xc0, i32ext16: 0xc1, i64ext8: 0xc2, i64ext16: 0xc3, i64ext32: 0xc4,
};
const LOAD = { 1: 0x31, 2: 0x33, 4: 0x35, 8: 0x29 }, STORE = { 1: 0x3c, 2: 0x3d, 4: 0x3e, 8: 0x37 }; // i64
const ALIGN = { 1: 0, 2: 1, 4: 2, 8: 3 };

class Code {
  constructor(params) { this.b = []; this.locals = []; this.params = params; this.depth = 0; this.hints = []; this.gaps = []; this.uses = []; this.temps = new Set(); this.loops = []; this.open = []; }
  local(type) { this.locals.push(type); return this.params + this.locals.length - 1; }
  // A local that is written before each use of it, and not kept from one turn of a
  // loop to the next: others can have its place before and after, see assign().
  temp(type) { const l = this.local(type); this.temps.add(l); return l; }
  use(op, l) { this.b.push(op); this.uses.push(this.b.length, l); return this; } // the number comes in bytes()
  op(name) { const o = O[name]; if (o === undefined) throw new Error("op " + name); this.b.push(o); return this; }
  get(l) { return this.use(0x20, l); }
  set(l) { return this.use(0x21, l); }
  tee(l) { return this.use(0x22, l); }
  i32(n) { this.b.push(0x41); sleb(this.b, n | 0); return this; }
  i64(n) { this.b.push(0x42); sleb(this.b, BigInt.asIntN(64, BigInt(n))); return this; }
  // A place in the memory of the module: a constant, or for a module that VMs
  // share the import "b" and an addition. That makes everything 2 to 4% slower.
  own(at) { if (this.memory) return this.i32(this.memory + at); this.b.push(0x23, 0); return this.i32(at).op("i32add"); }
  load(size, offset = 0) { this.b.push(LOAD[size], ALIGN[size]); uleb(this.b, offset); return this; }
  store(size, offset = 0) { this.b.push(STORE[size], ALIGN[size]); uleb(this.b, offset); return this; }
  load32(offset = 0) { this.b.push(0x28, 2); uleb(this.b, offset); return this; }
  load8(offset = 0) { this.b.push(0x2d, 0); uleb(this.b, offset); return this; }
  store32(offset = 0) { this.b.push(0x36, 2); uleb(this.b, offset); return this; }
  // vectors: op from V, and what follows it
  v(op) { this.b.push(0xfd); uleb(this.b, op); return this; }
  vload(offset = 0) { return this.vmemory(V.load, offset); }
  vstore(offset = 0) { return this.vmemory(V.store, offset); }
  vmemory(op, offset = 0) { this.v(op); this.b.push(0); uleb(this.b, offset); return this; }
  vbytes(list) { this.v(V.const); this.b.push(...list); return this; }
  vconst(byte) { return this.vbytes(Array(16).fill(byte)); }
  shuffle(list) { if (list.length !== 16 || list.some(l => !(l >= 0 && l < 32))) throw new Error("shuffle " + list); this.v(V.shuffle); this.b.push(...list); return this; }
  lane(op, n) { this.v(op); this.b.push(n); return this; }
  // likely: a hint. What is not likely goes out of the way of the hot code.
  // A constant that is known later: -8192 to 8191, always in two bytes.
  later(type, value) { this.b.push(type === I32 ? 0x41 : 0x42, 0, 0); this.gaps.push(this.b.length - 2, value); return this; }
  fill() {
    for (let n = 0; n < this.gaps.length; n += 2) { const v = this.gaps[n + 1](); this.b[this.gaps[n]] = v & 127 | 128; this.b[this.gaps[n] + 1] = v >> 7 & 127; }
  }
  if(likely, type = VOID) { if (likely !== undefined) this.hints.push(this.b.length, likely ? 1 : 0); this.b.push(0x04, type); this.depth++; this.open.push(null); return this; }
  else() { this.b.push(0x05); return this; }
  block() { this.b.push(0x02, VOID); this.depth++; this.open.push(null); return this; }
  loop() { this.b.push(0x03, VOID); this.depth++; const l = { from: this.uses.length, to: 0 }; this.loops.push(l); this.open.push(l); return this; }
  end() { this.b.push(0x0b); this.depth--; const l = this.open.pop(); if (l) l.to = this.uses.length; return this; }
  br(label) { this.b.push(0x0c); uleb(this.b, this.depth - label); return this; } // label: depth inside it
  call(f) { this.b.push(0x10); uleb(this.b, f); return this; }
  returnCall(f) { this.b.push(0x12); uleb(this.b, f); return this; }
  returnCallIndirect(type) { this.b.push(0x13); uleb(this.b, type); this.b.push(0); return this; }
  callIndirect(type) { this.b.push(0x11); uleb(this.b, type); this.b.push(0); return this; }
  // Gives locals their numbers. V8's first compiler keeps a place on the stack for
  // each and clears it at each entry, so temporary ones share places. Code only
  // goes forward, except at the end of a loop: a temporary local is needed from its
  // first to its last use in the order of the code. If it comes from before a loop,
  // the next turn needs it too, so it keeps its place to the end of the loop.
  assign() {
    const { uses, loops, params } = this, all = params + this.locals.length, first = new Int32Array(all).fill(-1), last = new Int32Array(all), order = [];
    for (let n = 0; n < uses.length; n += 2) { const l = uses[n + 1]; if (first[l] < 0) { first[l] = n; if (l >= params) order.push(l); } last[l] = n; }
    const kinds = [I32, I64, V128].map(type => ({ type, count: 0, free: [], used: [] })), of = {}, place = new Int32Array(all);
    for (const k of kinds) of[k.type] = k;
    for (const l of order) if (!this.temps.has(l)) place[l] = of[this.locals[l - params]].count++;
    for (const l of order) if (this.temps.has(l)) { // in the order of the first use
      const k = of[this.locals[l - params]], from = first[l], end = last[l]; let to = end;
      for (let n = k.used.length; n--;) if (k.used[n][1] < from) { k.free.push(k.used[n][0]); k.used[n] = k.used.at(-1); k.used.pop(); }
      for (const p of loops) if (p.from > from && p.from <= end && p.to > to) to = p.to;
      place[l] = k.free.pop() ?? k.count++; k.used.push([place[l], to]);
    }
    let base = params; for (const k of kinds) { k.base = base; base += k.count; }
    this.groups = kinds.filter(k => k.count).map(k => [k.count, k.type]); this.count = base - params;
    return l => l < params ? l : of[this.locals[l - params]].base + place[l];
  }
  bytes() {
    const number = this.assign(), { b, uses, hints } = this, out = []; let from = 0, h = 0;
    uleb(out, this.groups.length); for (const [n, t] of this.groups) { uleb(out, n); out.push(t); }
    this.placed = []; // hints, from the start of the locals
    const copy = to => {
      for (; h < hints.length && hints[h] < to; h += 2) this.placed.push(out.length + hints[h] - from, hints[h + 1]);
      for (; from < to; from++) out.push(b[from]);
    };
    for (let n = 0; n < uses.length; n += 2) { copy(uses[n]); uleb(out, number(uses[n + 1])); }
    copy(b.length); out.push(0x0b);
    return out;
  }
  hintBytes(index) { // after bytes()
    const out = [], { placed } = this; uleb(out, index); uleb(out, placed.length / 2);
    for (let n = 0; n < placed.length; n += 2) { uleb(out, placed[n]); out.push(1, placed[n + 1]); }
    return out;
  }
}
const section = (id, body) => { const n = []; uleb(n, body.length); return [id, ...n, ...body]; };
const text = s => [s.length, ...Buffer.from(s)];
const vector = items => { const n = []; uleb(n, items.length); return n.concat(...items); };

// Function indices: imports, then what all regions of a module share, then the regions.
const SLOW_LINK = 0, PLACE = 1, SLOW_JUMP = 2, STEP = 3, LINK = 4, JUMP = 5, CALL = 6, REGIONS = 7, T_HANDLER = 0, T_STEP = 1, T_PLACE = 2, T_CALL = 3;
const FAULT = 1024; // for PLACE, see td_jit_place()
function buildModule(functions, shared) {
  const all = [...shared, ...functions], bodies = all.map(f => { const b = f.bytes(), n = []; uleb(n, b.length); return n.concat(b); });
  return Uint8Array.from([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, vector([[0x60, 1, I32, 0], [0x60, 5, I64, I64, I32, I32, I32, 1, I32], [0x60, 2, I64, I32, 1, I32], [0x60, 3, I32, I64, I32, 1, I32]])),
    ...section(2, vector([
      [...text("e"), ...text("m"), 2, 1, 0, ...[0x80, 0x80, 4]].flat(),
      [...text("e"), ...text("t"), 1, 0x70, 0, 0],
      [...text("e"), ...text("b"), 3, I32, 0],
      [...text("e"), ...text("link"), 0, T_HANDLER],
      [...text("e"), ...text("place"), 0, T_PLACE],
      [...text("e"), ...text("dispatch"), 0, T_HANDLER]])),
    ...section(3, vector([[T_STEP], [T_HANDLER], [T_HANDLER], [T_CALL], ...functions.map(() => [T_HANDLER])])),
    ...section(7, vector(functions.map((_, n) => { const i = []; uleb(i, n + REGIONS); return [...text("f" + n), 0, ...i]; }))),
    ...section(0, [...text("metadata.code.branch_hint"), ...vector(all.flatMap((f, n) => f.hints.length ? [f.hintBytes(n + STEP)] : []))]),
    ...section(10, vector(bodies))]);
}

// ---- reading the decoded code
// Places in a bxInstruction_c: its handler, the trace it is linked to, its
// opcode, its length (of its group), the distance of a jump, and the stamp of the link.
const HANDLER = 0, NEXT = 4, OPCODE = 8, LENGTH = 10, ID = 24, LINK_STAMP = 28;
const SIZES = { b: 1, w: 2, d: 4, q: 8 };
const CC = { O: 1, NO: 1, B: 1, NB: 1, Z: 1, NZ: 1, BE: 1, NBE: 1, S: 1, NS: 1, P: 1, NP: 1, L: 1, NL: 1, LE: 1, NLE: 1 };

// What an opcode is, from its name. null: not known here.
function classify(name) {
  let m;
  if (/^(NOP|ENDBRANCH64|PAUSE)$/.test(name) || /^(NOP|PREFETCH)/.test(name)) return { k: "nop" };
  if ((m = /^J(\w+?)_J(b?)q$/.exec(name))) return m[1] === "MP" ? { k: "jmp" } : CC[m[1]] ? { k: "jcc", cc: m[1], reads: 1 } : null;
  if (name === "CALL_Jq") return { k: "call" };
  if (name === "CALL_Eq") return { k: "calli" };
  if (name === "JMP_Eq") return { k: "jmpi" };
  if (/^RET_Op64/.test(name)) return { k: "ret" };
  if (/^PUSH_Op64_(Id|sIb)$/.test(name)) return { k: "push", form: "I" };
  if (name === "LEAVE_Op64") return { k: "leave" };
  if (name === "CDQE") return { k: "cdqe" };
  if (name === "CDQ" || name === "CQO") return { k: "cdq", size: name === "CDQ" ? 4 : 8 };
  if (name === "XCHG_ERXEAX" || name === "XCHG_RRXRAX") return { k: "xchg", size: name[5] === "E" ? 4 : 8 };
  // With 16 bits, the rest of the register stays.
  if ((m = /^(?:XOR|SUB)_(?:E([wdq])G\1|G([wdq])E\2)_ZERO_IDIOM$/.exec(name))) return { k: "zero", size: SIZES[m[1] ?? m[2]], writes: 1 };
  if ((m = /^TEST_E([wdq])G\1_IDIOM$/.exec(name))) return { k: "alu", op: "TEST", size: SIZES[m[1]], form: "same", writes: 1 };
  if ((m = /^(ADD|SUB|AND|OR|XOR|CMP|TEST)_(\w+)$/.exec(name))) {
    const f = /^(?:E([bwdq])G\1|G([bwdq])E\2|E([bwdq])(?:Id|Iw|Ib|sIb)|(AL)Ib|(EAX)Id|(RAX)Id|(AX)Iw)$/.exec(m[2]);
    if (!f) return null;
    const size = SIZES[f[1] ?? f[2] ?? f[3] ?? (f[4] ? "b" : f[5] ? "d" : f[6] ? "q" : "w")];
    return { k: "alu", op: m[1], size, form: f[1] ? "EG" : f[2] ? "GE" : "I", writes: 1 };
  }
  if ((m = /^(INC|DEC|NEG|NOT)_E([dq])$/.exec(name))) return { k: "unary", op: m[1], size: SIZES[m[2]], writes: m[1] === "NOT" ? 0 : m[1] === "NEG" ? 1 : 2 };
  if ((m = /^MOV_(?:Op64_)?(?:G([bwdq])E\1|E([bwdq])G\2)$/.exec(name))) return { k: "mov", size: SIZES[m[1] ?? m[2]], form: m[1] ? "GE" : "EG" };
  if ((m = /^MOV_E([bwdq])I[bwd]$/.exec(name))) return { k: "mov", size: SIZES[m[1]], form: "I" };
  if (name === "MOV_RRXIq") return { k: "mov", size: 8, form: "Iq" };
  if ((m = /^MOV(ZX|SX|SXD)_G([dq])E([bwd])$/.exec(name))) return { k: "movx", signed: m[1] !== "ZX", to: SIZES[m[2]], size: SIZES[m[3]] };
  if ((m = /^LEA_G([dq])M$/.exec(name))) return { k: "lea", size: SIZES[m[1]] };
  if ((m = /^(SHL|SHR|SAR)_E([bwdq])(Ib|I1|)$/.exec(name))) return !m[3] && "bw".includes(m[2]) ? null : { k: "shift", op: m[1], size: SIZES[m[2]], cl: !m[3], writes: 3 };
  if ((m = /^(ROL|ROR)_E([dq])(Ib|I1)$/.exec(name))) return { k: "rotate", left: m[1] === "ROL", size: SIZES[m[2]], reads: 1, writes: 2 };
  if ((m = /^RORX_G([dq])E\1Ib$/.exec(name))) return { k: "rorx", size: SIZES[m[1]] };
  if ((m = /^(SHL|SHR|SAR)X_G([dq])E\2B\2$/.exec(name))) return { k: "shiftx", op: m[1], size: SIZES[m[2]] };
  if ((m = /^ANDN_G([dq])B\1E\1$/.exec(name))) return { k: "andn", size: SIZES[m[1]], writes: 1 };
  if ((m = /^BSWAP_(ERX|RRX)$/.exec(name))) return { k: "bswap", size: m[1] === "ERX" ? 4 : 8 };
  if ((m = /^MOVBE_(?:G([dq])M\1|M([dq])G\2)$/.exec(name))) return { k: "movbe", size: SIZES[m[1] ?? m[2]], form: m[1] ? "GE" : "EG" };
  if ((m = /^BT([SRC]?)_E([dq])(Ib|G\2)$/.exec(name))) return { k: "bit", op: m[1], size: SIZES[m[2]], by: m[3] === "Ib" ? "I" : "G", reads: 1, writes: 2 };
  if ((m = /^(BSF|BSR|TZCNT|LZCNT|POPCNT)_G([dq])E\2$/.exec(name))) return { k: "count", op: m[1], size: SIZES[m[2]], writes: 1 };
  if ((m = /^CMOV(\w+)_G([dq])E\2$/.exec(name)) && CC[m[1]]) return { k: "cmov", cc: m[1], size: SIZES[m[2]], reads: 1 };
  if ((m = /^SET(\w+)_Eb$/.exec(name)) && CC[m[1]]) return { k: "set", cc: m[1], size: 1, reads: 1 };
  if ((m = /^(CMPXCHG|XADD|XCHG)_E([bdq])G\2$/.exec(name)) && (m[1] === "XCHG" || m[2] !== "b")) // only with memory
    return { k: m[1] === "XCHG" ? "swap" : m[1].toLowerCase(), size: SIZES[m[2]], writes: m[1] === "XCHG" ? 0 : 1 };
  if ((m = /^CRC32_GdE([bwdq])$/.exec(name))) return { k: "crc", size: SIZES[m[1]] };
  if (name === "PUSH_Eq") return { k: "push" };
  if (name === "POP_Eq") return { k: "pop" };
  if ((m = /^(ADC|SBB)_(?:E([wdq])G\2|G([wdq])E\3|E([wdq])(?:Id|Iw|sIb))$/.exec(name))) // bytes are rare
    return { k: "alu", op: m[1], size: SIZES[m[2] ?? m[3] ?? m[4]], form: m[2] ? "EG" : m[3] ? "GE" : "I", reads: 1, writes: 1 };
  if ((m = /^AD([CO])X_G([dq])E\2$/.exec(name))) return { k: "adx", of: m[1] === "O", size: SIZES[m[2]], reads: 1, writes: 2 };
  const v = describe(name);
  if (v) return { k: "vector", v };
  if ((m = /^IMUL_G([dq])E\1(Id|sIb|)$/.exec(name))) return { k: "imul", size: SIZES[m[1]], three: !!m[2], writes: 1 };
  if ((m = /^MUL_(RAXEq|EAXEd)$/.exec(name))) return { k: "mul", size: m[1] === "RAXEq" ? 8 : 4, writes: 1 };
  if ((m = /^MULX_G([dq])B\1E\1$/.exec(name))) return { k: "mulx", size: SIZES[m[1]] };
  return null;
}
// Handlers that touch neither registers nor flags of ours: nothing to reload.
const LEAVES_STATE = /^(?:V(?:128|256)_)?V?(MOV(APS|UPS|DQA|DQU|APD|UPD|SS|SD|HPS|HPD|LPS|LPD)|ZEROUPPER|PREFETCH|PXOR|XORPS|XORPD|POR|PAND|PADD|PSUB|PCMP(EQ|GT)|PUNPCK|PSHUF|PSRL|PSLL|PSRA|PMAX|PMIN|SHUFP|UNPCK|PALIGN|ADDS|SUBS|MULS|DIVS|SQRT|ANDP|ORP|AESENC|AESDEC|CVTDQ|CVTTPS|INSERTPS|PCLMUL|PBLEND)/;

const MEMORY_KINDS = new Set(["alu", "mov", "movx", "unary", "shift", "cmov", "set", "calli", "jmpi", "adx", "imul", "mul", "mulx", "rotate", "rorx", "shiftx", "andn", "movbe", "bit", "count", "vector", "pushm", "cmpxchg", "xadd", "swap", "crc"]);

// Addresses in the emulator, the names of opcodes, and what they do to the flow.
function environment(M, { count = false } = {}) {
  const at = M._td_jit_layout() >>> 0, u = new Uint32Array(M.wasmMemory.buffer, at, LAYOUT.length);
  const o = Object.fromEntries(LAYOUT.map((n, i) => [n, u[i]])), names = [];
  o.counters = 0;
  if (count) { o.counters = M._malloc(COUNTERS.length * 8) >>> 0; new Uint8Array(M.wasmMemory.buffer, o.counters, COUNTERS.length * 8).fill(0); }
  const heap = new Uint8Array(M.wasmMemory.buffer), flow = M._td_jit_flow() >>> 0;
  const kinds = { jcc: 1, jmp: 2, call: 3, ret: 4, calli: 5, jmpi: 4 };
  for (let op = 0; ; op++) {
    let p = M._td_jit_opcode(op) >>> 0, s = ""; if (!p) break;
    while (heap[p]) s += String.fromCharCode(heap[p++]);
    names.push(s); heap[flow + op] = /^(J|CALL|RET)/.test(s) ? kinds[classify(s)?.k] ?? 0 : 0;
  }
  if (count) { o.stepsOf = M._malloc(names.length * 8) >>> 0; new Uint8Array(M.wasmMemory.buffer, o.stepsOf, names.length * 8).fill(0); }
  return { o, names };
}
// Bytes that one check can cover: at most 255. For writes td_jit_place looks for
// code only at both ends, in parts of 128 bytes: no part may lie between them.
const SPAN = 240, WRITE_SPAN = 129;
const COUNTERS = ["entries", "instructions", "steps", "fills", "leaves", "grouped", "alone", "exitLink", "exitPlain", "exitHandler", "exitTurn", "callOut", "callBack", "retBack"];

class Jit {
  // env: o (addresses in the emulator, see environment()) and names of opcodes.
  // Each module has memory of its own: a mark that it was used, then copies. block: its
  // address, or 0 if other VMs can get the module: then it is an import. next:
  // the first free place in it.
  constructor(env, { maxInstructions = 400, skip = [], calls = 60 } = {}) {
    this.skip = new Set(skip);
    this.o = env.o; this.names = env.names; this.counters = env.o.counters;
    this.max = maxInstructions; this.kinds = [];
    this.block = 0; this.next = 0; this.end = 0;
    this.stepped = 0; this.calls = calls;
  }
  // The region that td_jit_collect() copied.
  load(data) {
    this.dv = new DataView(data);
    const v = this.dv, count = v.getUint32(4, true), size = this.o.instrSize;
    this.instructions = 16 + 8 * count;
    this.handlers = this.instructions + v.getUint32(8, true) * size;
    this.page = this.handlers + v.getUint32(8, true) * 4;
    this.traces = new Map(); this.fills = [];
    for (let n = 0, at = 16; n < count; n++, at += 8)
      this.traces.set(v.getUint16(at, true), { length: v.getUint16(at + 2, true), i: this.instructions + v.getUint32(at + 4, true) * size });
  }
  view() { return this.dv; }
  kind(op) {
    if (this.kinds[op] === undefined) this.kinds[op] = classify(this.names[op]);
    return this.kinds[op];
  }
  // The place of a copy of the instruction, for its usual handler.
  copy(i) {
    if (this.next + 64 > this.end) throw new Error("no memory for copies");
    const at = this.next; this.next += 64;
    this.fills.push([at, i]);
    return at;
  }
  // What a copy is made from. Nothing of this VM may stay in it: not the number of
  // a region that starts here, and no link to decoded code. Links go in the place
  // of second(i) and of the second immediate (see setNextTrace() in instr.h);
  // jumps to an address in a register or in memory have none, but a second(i).
  original(i) {
    const size = this.o.instrSize, bytes = new Uint8Array(size), v = new DataView(bytes.buffer);
    bytes.set(new Uint8Array(this.dv.buffer, i.at, size)); v.setUint32(HANDLER, this.handler(i), true);
    if (/^(J|CALL|LOOP)(?!.*_E)/.test(i.name) || i.linked) { v.setUint32(NEXT, 0, true); v.setUint32(LINK_STAMP, 0, true); }
    return bytes;
  }
  second(i) { return this.dv.getUint32(i.at + 4, true); } // what a handler that loads the operand goes on with
  handler(i) { return this.dv.getUint32(this.handlers + (i.at - this.instructions) / this.o.instrSize * 4, true); }
  instruction(at, offset) {
    const v = this.view(), op = v.getUint16(at + 8, true);
    if (op === this.o.inserted) return null;
    const info = v.getUint8(at + 11), group = v.getUint8(at + 10), own = v.getUint8(at + 21);
    const len = own || group, kind = this.kind(op);
    const i = {
      at, offset, op, len, end: offset + len, groupEnd: offset + group, name: this.names[op], ...(kind ?? { k: "other" }),
      reg: !!(info & 16), as64: !!(info & 2), ext: !!(info & 32), lock: info >> 6 === 1, rep: info >> 6 >= 2,
      dst: v.getUint8(at + 12), src: v.getUint8(at + 13), src2: v.getUint8(at + 14), src3: v.getUint8(at + 15), length: v.getUint8(at + 25), seg: v.getUint8(at + 16), base: v.getUint8(at + 17), index: v.getUint8(at + 18), scale: v.getUint8(at + 19),
      id: v.getInt32(at + 24, true), ib: v.getUint8(at + 24), disp: v.getInt32(at + 28, true), iq: v.getBigUint64(at + 24, true),
    };
    if (!this.canDo(i)) { i.k = "other"; i.reads = i.writes = 0; }
    return i;
  }

  // Is this form of the instruction translated here?
  canDo(i) {
    if (i.k === "other" || this.skip.has(i.k) || this.skip.has(i.k + (i.reg ? "R" : "M"))) return false;
    if (i.k === "push" && i.form !== "I" && !i.reg) i.k = "pushm";
    if (["cmpxchg", "xadd", "swap"].includes(i.k)) { if (i.reg) return false; }
    else if (i.lock && i.k !== "nop" && !(i.k === "alu" || i.k === "unary")) return false;
    if (i.rep && !(i.k === "nop" || ["adx", "vector", "count", "crc"].includes(i.k) || ["jmp", "jcc", "call", "calli", "jmpi", "ret"].includes(i.k))) return false;
    if (MEMORY_KINDS.has(i.k) && !i.reg && i.form !== "Iq" || i.k === "lea") {
      if (!i.as64 || i.base > 16 && i.base !== 19) return false;
      if (i.k !== "lea" && i.seg > 5 && i.seg !== 7) return false;
    }
    if (i.k === "bit" && !i.reg) return false;
    if (i.k === "vector") {
      const { v } = i;
      if (!(this.mode & 4) || v.vex && !(this.mode & 8)) return false; // SSE or AVX is off: it faults
      if (v.only && v.only !== (i.reg ? "r" : "m")) return false;
      if (v.upper) { i.reg = true; return true; }
      i.wide = v.wide ?? i.length === 2;
      if (v.wide === undefined && i.length !== 1 && i.length !== 2) return false;
      i.bytes = v.bytes ?? (i.wide ? 32 : 16);
      return true;
    }
    if (i.k === "rotate" || i.k === "rorx") { i.count = (i.name.endsWith("I1") ? 1 : i.ib) & (i.size * 8 - 1); return i.count !== 0; }
    if (i.k === "shift" && !i.cl) { i.count = (i.name.endsWith("I1") ? 1 : i.ib) & (i.size === 8 ? 63 : 31); if (!i.count || i.count >= i.size * 8) return false; }
    if ((i.k === "pop" || i.k === "xchg") && !i.reg) return false;
    return true;
  }

  // Basic blocks reachable from pAddr within its page, from cached traces.
  discover(pAddr, mode) {
    const page = pAddr - pAddr % 4096, start = pAddr % 4096;
    const instrs = new Map(), queue = [start], leaders = new Set([start]);
    const has = off => instrs.has(off);
    while (queue.length) {
      const from = queue.shift();
      if (has(from) || instrs.size >= this.max) continue;
      const t = this.traces.get(from);
      if (!t) continue;
      let off = from;
      for (let n = 0; n < t.length; n++) {
        if (has(off)) { leaders.add(off); break; }
        const i = this.instruction(t.i + n * this.o.instrSize, off);
        if (!i || off + i.len > 4096) break;
        i.last = false;
        instrs.set(off, i);
        if (/^(J|LOOP|CALL|RET)/.test(i.name) && i.k === "other") i.ends = true;
        // A call to elsewhere is a call of WebAssembly, and goes on behind it. Not
        // in a large region: what follows is often cold, and has to be compiled.
        i.out = instrs.size <= this.calls && (i.k === "calli" || i.k === "call" && (i.groupEnd + i.id < 0 || i.groupEnd + i.id >= 4096));
        if (i.out) { leaders.add(i.end); queue.push(i.end); if (i.k === "call") i.target = i.groupEnd + i.id; break; }
        if (i.k === "ret" || i.k === "calli" || i.k === "jmpi") { i.ends = true; break; }
        if (i.k === "jcc" || i.k === "jmp" || i.k === "call") {
          i.target = i.groupEnd + i.id;
          if (i.target >= 0 && i.target < 4096) { leaders.add(i.target); queue.push(i.target); }
          if (i.k !== "jcc") break;
          leaders.add(i.end);
        }
        off = i.end;
        // the end of the trace. If the instruction can go on, so do we.
        if (n + 1 === t.length || this.view().getUint16(t.i + (n + 1) * this.o.instrSize + 8, true) === this.o.inserted) {
          i.last = true; leaders.add(off); queue.push(off);
        }
      }
    }
    if (!has(start)) return null;
    const blocks = new Map();
    for (const l of leaders) {
      if (!has(l)) continue;
      const b = { start: l, code: [], succ: [], pred: [] };
      for (let off = l; ;) {
        const i = instrs.get(off);
        b.code.push(i); off = i.end;
        if (i.out) { b.succ = [i.end]; break; }
        if (i.k === "jcc") { b.succ = [i.target, i.end]; break; }
        if (i.k === "jmp" || i.k === "call") { b.succ = [i.target]; break; }
        if (i.ends || (i.last && this.endsTrace(i))) break;
        if (leaders.has(off) || !has(off)) { b.succ = [off]; break; }
      }
      blocks.set(l, b);
    }
    return { page, start, mode, blocks };
  }
  // The last instruction of a trace that is not simply followed by the next.
  endsTrace(i) { return i.k === "other"; }

  // Reverse postorder, dominators; edges that make it irreducible leave.
  analyse(r) {
    for (;;) {
      const order = [], seen = new Set();
      const visit = s => { seen.add(s); const b = r.blocks.get(s); for (const t of [...b.succ].reverse()) if (r.blocks.has(t) && !b.cut?.has(t) && !seen.has(t)) visit(t); order.push(b); };
      visit(r.start);
      order.reverse().forEach((b, n) => { b.n = n; b.pred = []; });
      const edge = (b, t) => r.blocks.has(t) && !b.cut?.has(t);
      for (const b of order) for (const t of new Set(b.succ)) if (edge(b, t)) r.blocks.get(t).pred.push(b);
      for (const b of order) b.idom = null;
      order[0].idom = order[0];
      for (let changed = true; changed;) {
        changed = false;
        for (const b of order.slice(1)) {
          let d = null;
          for (const p of b.pred) if (p.idom) { if (!d) d = p; else { let x = p; while (x !== d) { while (x.n > d.n) x = x.idom; while (d.n > x.n) d = d.idom; } } }
          if (d !== b.idom) { b.idom = d; changed = true; }
        }
      }
      let cut = false;
      for (const b of order) {
        b.children = []; b.header = false; b.merge = false;
      }
      for (const b of order) for (const t of new Set(b.succ)) if (edge(b, t)) {
        const to = r.blocks.get(t);
        if (to.n > b.n) continue;
        let x = b; while (x !== to && x.n > to.n) x = x.idom;
        if (x === to) to.header = true; else { (b.cut ??= new Set()).add(t); cut = true; }
      }
      if (cut) continue;
      for (const b of order) {
        if (b !== order[0]) b.idom.children.push(b);
        b.merge = b.pred.filter(p => p.n < b.n).length + (b.pred.some(p => p.n < b.n && p.succ.length === 2 && p.succ[0] === p.succ[1]) ? 1 : 0) > 1;
      }
      r.order = order;
      return r;
    }
  }

  // Are the flags dead at the start of a block: set before anything can see them?
  flagsDead(r) {
    const scan = b => {
      for (const i of b.code) {
        if (i.reads || ["other", "call", "calli", "jmpi", "ret", "leave"].includes(i.k) || i.k === "jmp" && !r.blocks.has(i.target)) return false;
        if (!i.reg && MEMORY_KINDS.has(i.k) && !["Iq"].includes(i.form)) return false;
        if (i.k === "push" || i.k === "pop") return false;
        if (i.writes === 1) return true;
        if (i.writes) return false;
      }
      return null;
    };
    for (const b of r.order) b.dead = scan(b) ?? "next";
    for (let changed = true; changed;) {
      changed = false;
      for (const b of r.order) if (b.dead === "next") {
        const s = b.succ.map(t => r.blocks.has(t) && !b.cut?.has(t) ? r.blocks.get(t) : null);
        if (!s.length || s.some(x => !x || x.dead === false || x.header)) { b.dead = false; changed = true; }
      }
    }
    for (const b of r.order) b.dead = b.dead !== false;
  }

  generate(pAddr, mode) {
    this.mode = mode; // BX_FETCH_MODE_*
    const r = this.discover(pAddr, mode);
    if (!r) return null;
    this.analyse(r); this.flagsDead(r); this.placeRegisters(r);
    const c = new Code(1), o = this.o; c.memory = this.block;
    const L = { base: c.local(I64), n: c.local(I32), limit: c.local(I32), access: c.local(I32), fr: c.local(I64), fa: c.local(I64), left: c.local(I64) }; // and ea, e, page, host: new ones at each place()
    const reg = Array(16).fill(-1);
    const R = n => { if (!(n >= 0 && n < 16)) throw new Error("register " + n); if (reg[n] < 0) reg[n] = c.local(I64); return reg[n]; };
    let writesFlags = false, loops = false, memoryUsed = false;
    for (const b of r.order) { if (b.header) loops = true; for (const i of b.code) { if (i.writes || i.k === "other") writesFlags = true; if (i.k === "calli" || !["nop", "jcc", "jmp", "other", "lea", "zero"].includes(i.k) && (!i.reg || !MEMORY_KINDS.has(i.k))) memoryUsed = true; } }
    const temp = type => c.temp(type);
    // Halves of vector registers: number 2 * register + 1 for the upper one.
    // Only within straight code: at the other joints all of them are in memory.
    const vreg = [];
    const H = h => vreg[h] ??= c.local(V128);
    let vhave = new Set(), vdirty = new Set();
    const vplace = h => o.xmm + h * 16;
    const vneed = h => { if (!vhave.has(h)) { c.i32(vplace(h)).vload().set(H(h)); vhave.add(h); } };
    const vget = h => { vneed(h); return c.get(H(h)); };
    const vset = h => { c.set(H(h)); vhave.add(h); vdirty.add(h); };
    const vspill = () => { for (const h of vdirty) c.i32(vplace(h)).get(H(h)).vstore(); };
    const vflush = () => { vspill(); vhave = new Set(); vdirty = new Set(); };
    // Registers in locals and newer than memory, as bit masks. since: guest
    // instructions executed and not in icount are the local n (if live) + since.
    let have = 0, dirty = 0, since = 0, live = false;
    const need = mask => { for (let n = 0; n < 16; n++) if (mask & ~have & 1 << n) c.i32(o.regs + n * 8).load(8).set(R(n)); have |= mask; };
    const pending = () => { if (live) { c.get(L.n); if (since) c.i32(since).op("i32add"); } else c.i32(since); return c; };

    // flags: "mem", "local" in fr and fa, or lazy with locals a, b, r.
    // "split" has CF and OF in locals of their own, for ADCX and ADOX: r and
    // rest are as fr and fa, but rest is without CF and OF.
    let flags = { k: "mem" };
    const getFlags = () => { if (flags.k === "mem") { c.i32(o.flagResult).load(8).set(L.fr); c.i32(o.flagAux).load(8).set(L.fa); flags = { k: "local", clean: true }; } };
    const aux = f => { // leaves i64
      const s64 = f.size === 8;
      if (f.k === "logic") return c.i64(0);
      if (f.k === "local") return c.get(L.fa);
      if (f.k === "shift") return c.get(f.aux);
      if (f.k === "split") return c.get(f.rest).get(f.cf).i32(31).op("i32shl").get(f.cf).get(f.of).op("i32xor").i32(30).op("i32shl").op("i32or").op("extend_u").op("i64or");
      if (f.k === "inc") { // AF, and OF with the old CF
        c.get(f.r).i64(15).op("i64and").i64(f.dec ? 15 : 0).op("i64eq").op("extend_u").i64(3).op("i64shl");
        c.get(f.r).i64(f.size === 8 ? (f.dec ? 2n ** 63n - 1n : -(2n ** 63n)) : f.size === 4 ? (f.dec ? 0x7fffffff : -0x80000000) : 0).op("i64eq").get(f.cf).op("i32xor").op("extend_u").i64(30).op("i64shl").op("i64or");
        return c.get(f.cf).op("extend_u").i64(31).op("i64shl").op("i64or");
      }
      // carries
      if (f.k === "add" || f.k === "adc") c.get(f.a).get(f.b).op("i64and").get(f.a).get(f.b).op("i64or").get(f.r).i64(-1).op("i64xor").op("i64and").op("i64or");
      else c.get(f.a).i64(-1).op("i64xor").get(f.b).op("i64and").get(f.a).i64(-1).op("i64xor").get(f.b).op("i64xor").get(f.r).op("i64and").op("i64or");
      const t = temp(I64); c.tee(t).i64(8).op("i64and").get(t);
      // the top two bits go to 31 and 30
      if (f.size === 2) return c.i64(16).op("i64shl").i64(0xc0000000).op("i64and").op("i64or");
      if (s64) c.i64(62).op("i64shr_u").i64(30).op("i64shl");
      else if (f.size === 4) c.i64(0xc0000000).op("i64and");
      else c.i64(24).op("i64shl").i64(0xc0000000).op("i64and");
      return c.op("i64or");
    };
    const result = f => c.get(f.k === "local" ? L.fr : f.r);
    const deltas = f => f.k === "local" ? L.fa : f.k === "split" ? f.rest : undefined; // where the bits are that correct SF and PF
    const materialise = () => { getFlags(); if (flags.k === "local") return; aux(flags).set(L.fa); result(flags).set(L.fr); flags = { k: "local" }; };
    // leaves i32 0/1 (or non-zero)
    const condition = cc => {
      getFlags();
      const neg = cc[0] === "N", base = neg ? cc.slice(1) : cc, f = flags, sub = f.k === "sub";
      const not = () => { if (neg) c.op("i32eqz"); };
      const cf = () => {
        if (sub) return f.size === 8 ? c.get(f.a).get(f.b).op("i64lt_u") : c.get(f.a).get(f.b).op("i64lt_u"); // zero-extended operands
        if (f.k === "logic") return c.i32(0);
        if (f.k === "inc" || f.k === "split") return c.get(f.cf);
        if ((f.k === "adc" || f.k === "sbb") && f.size === 8) { // the other carry counts when the operands are such that it can
          const [x, y] = f.k === "adc" ? [f.r, f.a] : [f.a, f.b];
          return c.get(x).get(y).op("i64lt_u").get(x).get(y).op("i64eq").get(f.cin).op("i32and").op("i32or");
        }
        if (f.k === "add" && f.size === 8) return c.get(f.r).get(f.a).op("i64lt_u");
        aux(f); return c.i64(31).op("i64shr_u").op("wrap").i32(1).op("i32and");
      };
      const sf = () => {
        result(f).i64(0).op("i64lt_s");
        if (deltas(f) !== undefined) c.get(deltas(f)).op("wrap").i32(1).op("i32and").op("i32xor");
        return c;
      };
      const zf = () => result(f).op("i64eqz");
      const signedLess = () => {
        if (sub && f.size === 8) return c.get(f.a).get(f.b).op("i64lt_s");
        if (sub && f.size === 4) return c.get(f.a).op("i64ext32").get(f.b).op("i64ext32").op("i64lt_s");
        if (f.k === "logic") return sf();
        sf(); aux(f); return c.op("wrap").i32(0x40000000).op("i32add").i32(31).op("i32shr_u").op("i32xor");
      };
      switch (base) {
        case "Z": if (sub && f.r === undefined) c.get(f.a).get(f.b).op("i64eq"); else zf(); break;
        case "B": cf(); break;
        case "BE": cf(); zf(); c.op("i32or"); break;
        case "S": sf(); break;
        case "L": signedLess(); break;
        case "LE": signedLess(); zf(); c.op("i32or"); break;
        case "O": if (f.k === "split") { c.get(f.of); break; } aux(f); c.op("wrap").i32(0x40000000).op("i32add").i32(31).op("i32shr_u"); break;
        case "P":
          result(f); if (deltas(f) !== undefined) c.get(deltas(f)).i64(8).op("i64shr_u").op("i64xor");
          c.i64(255).op("i64and").op("i64popcnt").op("wrap").i32(1).op("i32and").op("i32eqz"); break;
        default: throw new Error("cc " + cc);
      }
      not();
    };

    const counted = (name, amount) => { // amount: function that leaves i64
      if (!this.counters) return;
      const at = this.counters + COUNTERS.indexOf(name) * 8;
      c.i32(at).i32(at).load(8); if (amount) amount(); else c.i64(1); c.op("i64add").store(8);
    };

    // ---- leaving
    const spill = () => {
      vspill();
      for (let n = 0; n < 16; n++) if (dirty & 1 << n) c.i32(o.regs + n * 8).get(R(n)).store(8);
      spillFlags();
    };
    const spillFlags = () => {
      if (flags.k === "mem" || flags.clean) return;
      const f = flags;
      c.i32(o.flagResult); result(f).store(8);
      c.i32(o.flagAux); aux(f).store(8);
    };
    const setRip = rip => { c.i32(o.rip); rip(); c.store(8); };
    const setPrevious = rip => { c.i32(o.prevRip); rip(); c.store(8); };
    const count = () => { // icount gets what is pending
      counted("instructions", () => pending().op("extend_s"));
      c.i32(o.icount).i32(o.icount).load(8); pending().op("extend_s").op("i64add").store(8);
    };
    const ripAt = off => () => c.get(L.base).i64(off).op("i64add");
    const copyOf = i => { return i.copy ??= this.copy(i); };
    // Leave at an instruction boundary: rip leaves the next RIP.
    const leaveTo = (rip, how, link) => {
      spill(); setRip(rip); setPrevious(rip); count(); counted(how);
      if (link) { link.linked = true; c.own(copyOf(link)).returnCall(LINK); } else if (how === "exitHandler") c.i32(0).returnCall(JUMP); else c.op("return");
    };
    // The interpreter's handler runs instruction i and what follows.
    // fault: right after a PLACE that failed. It raises the page fault if that was
    // why, and then the way goes back to the interpreter's loop.
    const raise = () => c.i64(0).i32(FAULT).call(PLACE);
    const handOver = (i, fault) => {
      spill(); counted("exitHandler"); setPrevious(ripAt(i.offset)); count();
      if (fault) { setRip(ripAt(i.offset)); raise().if(false).op("return").end(); }
      setRip(ripAt(i.end));
      const copy = copyOf(i);
      c.own(copy).i32(this.handler(i)).returnCallIndirect(T_HANDLER);
    };
    // Leave before instruction i, which the interpreter runs. This is rare but
    // stands behind each access to memory, so all of them share the code that
    // brings registers to memory (see leaveShared). L.left says which, and where.
    // A region that starts with i would only start again: its handler runs then.
    let left = 0, leftLabel;
    const leaveAt = (i, fault) => {
      if (i.offset === r.start) { handOver(i, fault); return; }
      vspill(); spillFlags(); counted("leaves"); left |= dirty;
      c.i64((fault ? 1n << 48n : 0n) | BigInt(dirty) << 32n | BigInt(since) << 12n | BigInt(i.offset)).set(L.left).br(leftLabel); c.usesLeft = true;
    };
    const leaveShared = () => {
      for (let n = 0; n < 16; n++) if (left & 1 << n) c.get(L.left).i64(1n << BigInt(32 + n)).op("i64and").op("i64eqz").op("i32eqz").if().i32(o.regs + n * 8).get(R(n)).store(8).end();
      const rip = () => c.get(L.base).get(L.left).i64(4095).op("i64and").op("i64add");
      setRip(rip); setPrevious(rip);
      since = 0; live = true;
      c.get(L.n).get(L.left).op("wrap").i32(12).op("i32shr_u").op("i32add").set(L.n); count();
      c.get(L.left).i64(1n << 48n).op("i64and").op("i64eqz").op("i32eqz").if(); raise().op("drop").end();
      c.op("return");
    };
    const limit = () => { if (loops) c.i32(o.countdown).load32().i32(o.icount).load32().i32(o.lastSync).load32().op("i32sub").op("i32sub").set(L.limit); };
    // Run the interpreter's handler of instruction i, and go on after it.
    // Both ways out of a memory access must agree on n and since.
    const step = i => {
      spill();
      counted("steps"); if (this.counters) { const at = o.stepsOf + i.op * 8; c.i32(at).i32(at).load(8).i64(1).op("i64add").store(8); }
      counted("instructions", () => pending().i32(1).op("i32add").op("extend_s"));
      const copy = copyOf(i);
      ripAt(i.offset)(); ripAt(i.end)(); pending().own(copy).i32(this.handler(i)).call(STEP).if(false).op("return").end();
      limit();
    };

    // ---- operands
    const ripBase = n => n === 16;
    const address = i => { // leaves i64
      let some = false;
      if (ripBase(i.base)) { c.get(L.base).i64(i.groupEnd + i.disp).op("i64add"); some = true; }
      else {
        if (i.base < 16) { c.get(R(i.base)); some = true; }
        if (i.disp || !some) { c.i64(i.disp); if (some) c.op("i64add"); some = true; }
      }
      if (i.index !== 4 && i.index < 16) { c.get(R(i.index)); if (i.scale) c.i64(i.scale).op("i64shl"); c.op("i64add"); }
      if (i.seg === 4) c.i32(o.fsBase).load(8).op("i64add");
      if (i.seg === 5) c.i32(o.gsBase).load(8).op("i64add");
      return c;
    };
    // address in ea -> entry in e; leaves i32: 1 when it is a plain hit
    // V8 (14.6) loads a value twice when it is only used by one comparison, AND
    // or OR of its own size, so none of the loads here is used that way: 5% of
    // the time of a database job. An invalid entry has the address -1, which
    // can be within the range below, but allows no access. The page of a device
    // allows it, and has 0x800 in its address: its upper half is within the range
    // too. Only its host address, 0, tells.
    const lookup = (size, write) => {
      c.get(L.ea).op("wrap").i32(7).op("i32shr_u").i32((o.tlbCount - 1) * 32).op("i32and").tee(L.e);
      c.load(8, o.tlb).get(L.ea).op("i64sub").later(I64, () => 4096 - size()).op("i64add").later(I64, () => 4096 - size()).op("i64le_u");
      c.get(L.e).load(4, o.tlb + o.tlbAccess).get(L.access).op("extend_u").i64(write ? 2 : 0).op("i64shl").op("i64and").i64(0).op("i64ne").op("i32and");
      c.get(L.e).load(4, o.tlb + o.tlbHost).tee(L.page).i64(0).op("i64ne").op("i32and");
      if (write) c.get(L.e).load(8, o.tlb + o.tlbPpf).i64(12).op("i64shr_u").op("wrap").i32(0xfffff).op("i32and").i32(2).op("i32shl").load(4, o.stamps).op("i64eqz").op("i32and");
      return c;
    };
    // Values of registers, as far as they are known: number of an unknown value
    // and what was added to it. Accesses with the same value and near each other
    // are a group. The first checks the range of all, which is
    // known at the end, and keeps its place in memory. A write needs a group that began with one: only
    // then is it sure that the page is written.
    let values = {}, groups = new Map(), unknown = 0;
    const valueOf = n => values[n] ??= [++unknown, 0];
    const forget = () => { values = {}; groups = new Map(); };
    const changed = i => { // after instruction i
      if (i.k === "other") { forget(); return; }
      const def = this.effects(i).def, added = [];
      if (["push", "pushm", "call", "calli"].includes(i.k)) added.push([4, -8]);
      else if (i.k === "pop" && i.dst !== 4) added.push([4, 8]);
      else if (i.k === "alu" && i.reg && i.form === "I" && i.size === 8 && (i.op === "ADD" || i.op === "SUB")) added.push([i.dst, i.op === "ADD" ? i.id : -i.id]);
      const kept = added.map(([n, d]) => { const [v, a] = valueOf(n); return [n, [v, a + d]]; });
      for (let n = 0; n < 16; n++) if (def & 1 << n) delete values[n];
      for (const [n, v] of kept) values[n] = v;
    };
    // Where the operand of i is, in L.host. All that can fail in an instruction is
    // here, before it changes anything: then the interpreter runs all of it.
    const place = (i, size, write, aligned) => {
      const rip = ripBase(i.base), b = rip ? [-1, i.groupEnd] : i.base < 16 ? valueOf(i.base) : [-2, 0], x = i.index !== 4 && i.index < 16 ? valueOf(i.index) : [-3, 0];
      const key = [b[0], x[0], x[0] < 0 ? 0 : i.scale, i.seg === 4 || i.seg === 5 ? i.seg : 0].join(), at = b[1] + i.disp + x[1] * 2 ** i.scale;
      const how = size | (write ? 256 : 0) | (aligned ? 512 : 0), g = groups.get(key);
      L.host = temp(I32);
      if (g && (g.write || !write) && Math.max(g.max, at + size) - Math.min(g.min, at) <= (g.write ? WRITE_SPAN : SPAN)) {
        g.min = Math.min(g.min, at); g.max = Math.max(g.max, at + size); counted("grouped");
        const own = () => c.get(g.host).later(I32, () => at - g.min).op("i32add");
        c.get(g.host); if (aligned) { c.op("i32eqz"); own().i32(size - 1).op("i32and").op("i32or").op("i32eqz"); }
        c.if(true, I32); own();
        c.else(); counted("alone"); address(i).i32(how).call(PLACE).tee(L.host).op("i32eqz").if(false); leaveAt(i.real ?? i, true); c.end();
        c.get(L.host).end().set(L.host);
        return;
      }
      const n = { min: at, max: at + size, write: !!write, host: temp(I32) }, span = () => n.max - n.min, own = () => at - n.min;
      groups.set(key, n); L.ea = temp(I64); L.e = temp(I32); L.page = temp(I64);
      address(i).later(I64, () => -own()).op("i64add").set(L.ea);
      lookup(span, write);
      if (aligned) c.get(L.ea).op("wrap").later(I32, own).op("i32add").i32(size - 1).op("i32and").op("i32eqz").op("i32and");
      c.if(true, I32).get(L.page).get(L.ea).i64(4095).op("i64and").op("i64or").op("wrap").tee(n.host).later(I32, own).op("i32add");
      c.else(); counted("fills");
      c.get(L.ea).later(I32, () => span() | (write ? 256 : 0)).call(PLACE).set(n.host);
      c.get(L.ea).later(I64, own).op("i64add").i32(how).call(PLACE).tee(L.host).op("i32eqz").if(false); leaveAt(i.real ?? i, true); c.end();
      c.get(L.host).end().set(L.host);
    };
    const host = () => c.get(L.host);
    const high = (i, n) => !i.ext && (n & 4) !== 0; // AH, CH, DH, BH
    const readReg = (i, n, size) => { // zero-extended i64
      if (size === 8) return c.get(R(n));
      if (size === 4) return c.get(R(n)).i64(0xffffffff).op("i64and");
      if (size === 2) return c.get(R(n)).i64(0xffff).op("i64and");
      return high(i, n) ? c.get(R(n - 4)).i64(8).op("i64shr_u").i64(255).op("i64and") : c.get(R(n)).i64(255).op("i64and");
    };
    const writeReg = (i, n, size, value) => { // value: function; zero-extended for size 4
      if (size >= 4) { value(); c.set(R(n)); return; }
      const h = size === 1 && high(i, n), l = R(h ? n - 4 : n), mask = size === 2 ? 0xffffn : h ? 0xff00n : 0xffn;
      c.get(l).i64(~mask).op("i64and"); value(); if (h) c.i64(8).op("i64shl"); c.op("i64or").set(l);
    };
    const signed = (f, size) => { f(); if (size === 4) c.op("i64ext32"); else if (size === 2) c.op("i64ext16"); else if (size === 1) c.op("i64ext8"); };
    const trunc = size => { if (size === 2) c.i64(0xffff).op("i64and"); else if (size === 4) c.i64(0xffffffff).op("i64and"); else if (size === 1) c.i64(255).op("i64and"); };

    // compute op on locals a, b (zero-extended): sets res (zero-extended) and flags
    const alu = (op, size, a, b) => {
      const res = temp(I64);
      if (op === "ADC" || op === "SBB") {
        const cin = temp(I32); condition("B"); c.set(cin);
        const plain = op === "ADC" ? "i64add" : "i64sub";
        c.get(a).get(b).op(plain).get(cin).op("extend_u").op(plain); trunc(size); c.set(res);
        const r2 = size === 8 ? res : temp(I64);
        if (size !== 8) { signed(() => c.get(res), size); c.set(r2); }
        flags = { k: op.toLowerCase(), size, a, b, r: r2, cin };
        return res;
      }
      c.get(a).get(b).op({ ADD: "i64add", SUB: "i64sub", CMP: "i64sub", AND: "i64and", TEST: "i64and", OR: "i64or", XOR: "i64xor" }[op]);
      if (op === "ADD" || op === "SUB" || op === "CMP") trunc(size);
      c.set(res);
      const r2 = size === 8 ? res : temp(I64);
      if (size !== 8) { signed(() => c.get(res), size); c.set(r2); }
      flags = op === "ADD" ? { k: "add", size, a, b, r: r2 } : op === "SUB" || op === "CMP" ? { k: "sub", size, a, b, r: r2 } : { k: "logic", size, r: r2 };
      return res;
    };
    const unary = (i, a) => {
      const size = i.size, res = temp(I64);
      if (i.op === "NOT") { c.get(a).i64(-1).op("i64xor"); trunc(size); c.set(res); return res; }
      if (i.op === "NEG") { const z = temp(I64); c.i64(0).set(z); return alu("SUB", size, z, a); }
      const cf = temp(I32); condition("B"); c.set(cf);
      c.get(a).i64(i.op === "INC" ? 1 : -1).op("i64add"); trunc(size); c.set(res);
      const r2 = size === 8 ? res : temp(I64);
      if (size !== 8) { signed(() => c.get(res), size); c.set(r2); }
      flags = { k: "inc", dec: i.op === "DEC", size, r: r2, cf };
      return res;
    };
    const shift = (i, a) => { // count is not 0
      const bits = i.size * 8, n = i.count, res = temp(I64), ax = temp(I64);
      if (i.op === "SHL") { c.get(a).i64(n).op("i64shl"); trunc(i.size); }
      else if (i.op === "SHR") c.get(a).i64(n).op("i64shr_u");
      else { signed(() => c.get(a), i.size); c.i64(n).op("i64shr_s"); trunc(i.size); }
      c.set(res);
      const r2 = i.size === 8 ? res : temp(I64);
      if (i.size !== 8) { signed(() => c.get(res), i.size); c.set(r2); }
      // CF to bit 31, CF ^ OF to bit 30
      const cf = () => c.get(a).i64(i.op === "SHL" ? bits - n : n - 1).op("i64shr_u").i64(1).op("i64and");
      cf(); c.i64(31).op("i64shl");
      if (i.op === "SHL") c.get(res).i64(bits - 1).op("i64shr_u"); // OF = CF ^ top, so CF ^ OF = top
      else if (i.op === "SHR") { cf(); c.get(res).i64(1).op("i64shl").get(res).op("i64xor").i64(bits - 1).op("i64shr_u").i64(1).op("i64and").op("i64xor"); }
      else cf();
      c.i64(30).op("i64shl").op("i64or").set(ax);
      flags = { k: "shift", size: i.size, r: r2, aux: ax };
      return res;
    };

    const shiftCl = (i, a) => { // the count can be 0: flags and value stay
      const bits = i.size * 8, res = temp(I64), r2 = temp(I64), n = temp(I64), some = temp(I32);
      materialise();
      c.get(R(1)).i64(bits - 1).op("i64and").tee(n).op("i64eqz").op("i32eqz").set(some);
      if (i.op === "SHL") { c.get(a).get(n).op("i64shl"); trunc(i.size); }
      else if (i.op === "SHR") c.get(a).get(n).op("i64shr_u");
      else { signed(() => c.get(a), i.size); c.get(n).op("i64shr_s"); trunc(i.size); }
      c.set(res); signed(() => c.get(res), i.size); c.set(r2);
      const cf = () => { c.get(a); if (i.op === "SHL") c.i64(bits).get(n).op("i64sub"); else c.get(n).i64(1).op("i64sub"); c.op("i64shr_u").i64(1).op("i64and"); };
      c.get(r2).get(L.fr).get(some).op("select").set(L.fr);
      cf(); c.i64(31).op("i64shl");
      if (i.op === "SHL") c.get(res).i64(bits - 1).op("i64shr_u");
      else if (i.op === "SHR") { cf(); c.get(res).i64(1).op("i64shl").get(res).op("i64xor").i64(bits - 1).op("i64shr_u").i64(1).op("i64and").op("i64xor"); }
      else cf();
      c.i64(30).op("i64shl").op("i64or").get(L.fa).get(some).op("select").set(L.fa);
      flags = { k: "local" };
      return res;
    };

    const split = () => {
      if (flags.k === "split") return;
      const f = { k: "split", cf: temp(I32), of: temp(I32), rest: temp(I64), r: temp(I64) };
      condition("B"); c.set(f.cf); condition("O"); c.set(f.of);
      aux(flags).i64(~0xc0000000n).op("i64and").set(f.rest); result(flags).set(f.r);
      flags = f;
    };
    // ADCX and ADOX: a plus b plus one flag, which gets the carry. The others stay.
    const adx = (i, a, b) => {
      split();
      const name = i.of ? "of" : "cf", cin = flags[name], carry = temp(I32), res = temp(I64);
      c.get(a).get(b).op("i64add").get(cin).op("extend_u").op("i64add").set(res);
      if (i.size === 8) c.get(res).get(a).op("i64lt_u").get(res).get(a).op("i64eq").get(cin).op("i32and").op("i32or").set(carry);
      else { c.get(res).i64(32).op("i64shr_u").op("wrap").set(carry); c.get(res); trunc(4); c.set(res); }
      flags = { ...flags, [name]: carry };
      return res;
    };
    const bitOf = (l, n) => c.get(l).i64(n).op("i64shr_u").op("wrap").i32(1).op("i32and");
    const rotated = (a, left, size) => { // leaves a rotated
      if (size === 8) c.op(left ? "i64rotl" : "i64rotr"); else c.op("i32rotl").op("extend_u");
    };
    const rotate = (i, a) => { // the count is not 0
      const res = temp(I64), top = i.size * 8 - 1; split();
      if (i.size === 8) c.get(a).i64(i.count); else c.get(a).op("wrap").i32(i.left ? i.count : 32 - i.count);
      rotated(a, i.left, i.size); c.set(res);
      const cf = temp(I32), of = temp(I32);
      bitOf(res, i.left ? 0 : top).set(cf); bitOf(res, i.left ? top : top - 1).get(cf).op("i32xor").set(of);
      flags = { ...flags, cf, of };
      return res;
    };
    // Reverse the bytes of the i64 on the stack.
    const swapped = size => c.v(V.splat64).vconst(0).shuffle([...Array(size).keys()].map(n => size - 1 - n).concat(Array(16 - size).fill(16))).lane(V.extract64, 0);
    // The high half of a * b, unsigned. WebAssembly has the low half only.
    const highHalf = (a, b) => {
      const part = () => temp(I64), low = 0xffffffff, [al, ah, bl, bh, m, k] = [part(), part(), part(), part(), part(), part()];
      c.get(a).i64(low).op("i64and").set(al).get(a).i64(32).op("i64shr_u").set(ah);
      c.get(b).i64(low).op("i64and").set(bl).get(b).i64(32).op("i64shr_u").set(bh);
      c.get(ah).get(bl).op("i64mul").get(al).get(bl).op("i64mul").i64(32).op("i64shr_u").op("i64add").set(m);
      c.get(al).get(bh).op("i64mul").get(m).i64(low).op("i64and").op("i64add").set(k);
      return c.get(ah).get(bh).op("i64mul").get(m).i64(32).op("i64shr_u").op("i64add").get(k).i64(32).op("i64shr_u").op("i64add");
    };
    // Flags of a product: as for logic, and CF and OF when wide (leaves i32) says that it does not fit.
    const productFlags = (size, lo, wide) => {
      const ax = temp(I64), r2 = size === 8 ? lo : temp(I64);
      if (size !== 8) { signed(() => c.get(lo), size); c.set(r2); }
      wide(); c.op("extend_u").i64(31).op("i64shl").set(ax);
      flags = { k: "shift", size, r: r2, aux: ax };
    };

    // ---- one instruction
    const canDo = i => i.k !== "other";
    const memory = (i, size, write, fast, aligned) => {
      need(this.effects(i).use);
      place(i, size, write, aligned);
      fast();
    };
    const loadValue = (i, size) => {
      const value = temp(I64);
      need(this.effects(i.real ?? i).use);
      place(i, size, false);
      host().load(size).set(value);
      return value;
    };
    const canonical = v => c.get(v).i64(16).op("i64shl").i64(16).op("i64shr_s").get(v).op("i64eq");

    const stackSlot = (i, disp) => ({ ...i, base: 4, index: 4, disp, seg: 2, scale: 0, writes: 0, real: i });
    const immediate = (i, size) => c.i64(size === 8 ? i.id : size === 4 ? i.id >>> 0 : size === 2 ? i.id & 0xffff : i.ib);

    const instruction = i => {
      if (i.k === "other") {
        this.stepped++;
        step(i);
        vhave = new Set(); vdirty = new Set();
        c.i32(0).set(L.n); live = true; since = -1; dirty = 0;
        if (!LEAVES_STATE.test(i.name)) { have = 0; flags = { k: "mem" }; }
        return;
      }
      const { use, def } = this.effects(i);
      need(use);
      translate(i);
      have |= def; dirty |= def;
    };
    const vector = i => {
      const { v } = i;
      if (v.upper) { for (let n = 0; n < 16; n++) { c.i32(vplace(2 * n + 1)).vconst(0).vstore(); vhave.delete(2 * n + 1); vdirty.delete(2 * n + 1); } return; }
      const halves = i.wide ? [0, 1] : [0], load = !i.reg && !v.store;
      // the last source: from memory, or a register
      const bReg = v.shift ? (v.vex ? i.src : i.dst) : v.sources === 2 && v.vex ? i.src2 : i.src;
      const aReg = v.vex ? i.src : i.dst;
      if (v.mask) { // PMOVMSKB and the like
        const [op, bits] = v.mask;
        vget(2 * bReg).v(op); if (i.wide) { vget(2 * bReg + 1).v(op).i32(bits).op("i32shl").op("i32or"); }
        c.op("extend_u").set(R(i.dst)); return;
      }
      if (v.to === "g" && i.reg) { vget(2 * bReg); c.lane(V.extract64, 0); if (i.bytes === 4) trunc(4); c.set(R(i.dst)); return; }
      if (v.from === "g" && i.reg) {
        c.vconst(0); readReg(i, i.src, i.bytes); c.lane(V.replace64, 0); vset(2 * i.dst);
        if (v.vex) { c.vconst(0); vset(2 * i.dst + 1); }
        return;
      }
      if (v.store && !i.reg) {
        const from = i.src;
        for (const h of i.bytes === 32 ? [0, 1] : [0]) vneed(2 * from + h);
        memory(i, i.bytes, true, () => {
          if (i.bytes < 16) { host(); vget(2 * from).lane(V.extract64, 0).store(i.bytes); return; }
          for (const h of i.bytes === 32 ? [0, 1] : [0]) { host(); vget(2 * from + h).vstore(16 * h); }
        }, v.aligned);
        return;
      }
      if (v.call) {
        // The handler reads and writes registers in memory. It also counts itself in icount.
        const sources = [i.dst, i.src, i.src2, i.src3 & 15, 0];
        const store = () => { for (const h of vdirty) if (sources.includes(h >> 1)) { c.i32(vplace(h)).get(H(h)).vstore(); vdirty.delete(h); } };
        const run = f => {
          c.own(copyOf(i)).i32(f).callIndirect(T_HANDLER);
          c.get(L.n).i32(1).op("i32sub").set(L.n); live = true;
          if (loops) c.get(L.limit).i32(1).op("i32sub").set(L.limit);
          for (const h of [2 * i.dst, 2 * i.dst + 1]) { vhave.delete(h); vdirty.delete(h); }
        };
        if (i.reg) { store(); run(this.handler(i)); return; }
        store();
        memory(i, i.bytes, false, () => {
          for (const h of halves) { c.i32(vplace(32 + h)); host().vload(16 * h).vstore(); }
          run(this.second(i));
        }, v.aligned);
        return;
      }
      const make = value => { // into temporaries first: a source can be the destination
        const out = halves.map(h => {
          if (v.result === false && h) { c.vconst(0); } else v.make(c, { h, ib: i.ib, memory: load, a: n => vget(2 * aReg + n), b: value ?? (n => vget(2 * bReg + n)) });
          const t = temp(V128); c.set(t); return t;
        });
        halves.forEach(h => { c.get(out[h]); vset(2 * i.dst + h); });
        if (v.vex && !i.wide) { c.vconst(0); vset(2 * i.dst + 1); }
      };
      if (!load) { make(); return; }
      if (v.sources === 2) for (const h of halves) vneed(2 * aReg + h);
      memory(i, i.bytes, false, () => {
        const parts = i.bytes === 32 ? [temp(V128), temp(V128)] : [temp(V128)];
        parts.forEach((t, h) => {
          host();
          if (i.bytes >= 16) c.vload(16 * h);
          else if (v.splat) c.vmemory({ 1: V.load8, 2: V.load16, 4: V.load32, 8: V.load64 }[i.bytes]);
          else c.vmemory(i.bytes === 4 ? V.load32zero : V.load64zero);
          c.set(t);
        });
        make(n => c.get(parts[n]));
      }, v.aligned);
    };
    const translate = i => {
      const { size, form } = i;
      switch (i.k) {
        case "nop": return;
        case "zero": { const z = temp(I64); c.i64(0).set(z); writeReg(i, i.dst, size, () => c.get(z)); flags = { k: "logic", size: 8, r: z }; return; }
        case "lea": address({ ...i, seg: 3 }); if (size === 4) trunc(4); c.set(R(i.dst)); return;
        case "cdqe": c.get(R(0)).op("i64ext32").set(R(0)); return;
        case "cdq": // RDX gets the sign of EAX or RAX
          c.get(R(0)); if (size === 4) c.op("i64ext32"); c.i64(63).op("i64shr_s"); trunc(size); c.set(R(2)); return;
        case "xchg": { const t = temp(I64); readReg(i, i.dst, size).set(t); readReg(i, i.src, size).set(R(i.dst)); c.get(t).set(R(i.src)); return; }
        case "mov":
          if (form === "Iq") { c.i64(i.iq).set(R(i.dst)); return; }
          if (form === "I") {
            if (i.reg) writeReg(i, i.dst, size, () => immediate(i, size));
            else memory(i, size, true, () => { host(); immediate(i, size).store(size); });
            return;
          }
          if (i.reg) { writeReg(i, i.dst, size, () => readReg(i, i.src, size)); return; }
          if (form === "GE") { const v = loadValue(i, size); writeReg(i, i.dst, size, () => c.get(v)); return; }
          memory(i, size, true, () => { host(); readReg(i, i.src, size).store(size); });
          return;
        case "movx": {
          let v; if (!i.reg) v = loadValue(i, size);
          const get = () => v !== undefined ? c.get(v) : readReg(i, i.src, size);
          if (i.signed) { signed(get, size); if (i.to === 4) trunc(4); } else get();
          c.set(R(i.dst)); return;
        }
        case "alu": {
          const { op } = i, test = op === "CMP" || op === "TEST", a = temp(I64), b = temp(I64);
          if (i.reg || form === "same") {
            readReg(i, i.dst, size).set(a);
            if (form === "same") c.get(a).set(b); else if (form === "I") immediate(i, size).set(b); else readReg(i, i.src, size).set(b);
            const res = alu(op, size, a, b);
            if (!test) writeReg(i, i.dst, size, () => c.get(res));
          } else if (form === "GE") {
            const v = loadValue(i, size);
            readReg(i, i.dst, size).set(a);
            const res = alu(op, size, a, v);
            if (!test) writeReg(i, i.dst, size, () => c.get(res));
          } else if (test) {
            const v = loadValue(i, size);
            if (form === "I") immediate(i, size).set(b); else readReg(i, i.src, size).set(b);
            alu(op, size, v, b);
          } else memory(i, size, true, () => {
            host().load(size).set(a);
            if (form === "I") immediate(i, size).set(b); else readReg(i, i.src, size).set(b);
            const res = alu(op, size, a, b);
            host().get(res).store(size);
          });
          return;
        }
        case "rotate": {
          if (i.reg) { const a = temp(I64); readReg(i, i.dst, size).set(a); const res = rotate(i, a); c.get(res).set(R(i.dst)); return; }
          memory(i, size, true, () => { const a = temp(I64); host().load(size).set(a); const res = rotate(i, a); host().get(res).store(size); });
          return;
        }
        case "rorx": case "shiftx": case "andn": case "count": {
          const v = i.reg ? temp(I64) : loadValue(i, size), res = temp(I64), bits = size * 8;
          if (i.reg) readReg(i, i.k === "andn" ? i.src2 : i.src, size).set(v);
          if (i.k === "rorx") {
            if (size === 8) c.get(v).i64(i.count); else c.get(v).op("wrap").i32(32 - i.count);
            rotated(v, false, size); c.set(R(i.dst)); return;
          }
          if (i.k === "shiftx") {
            if (i.op === "SAR") signed(() => c.get(v), size); else c.get(v);
            c.get(R(i.src2)).i64(bits - 1).op("i64and").op({ SHL: "i64shl", SHR: "i64shr_u", SAR: "i64shr_s" }[i.op]);
            if (i.op !== "SHR") trunc(size);
            c.set(R(i.dst)); return;
          }
          const logic = l => { const r2 = size === 8 ? l : temp(I64); if (size !== 8) { signed(() => c.get(l), size); c.set(r2); } flags = { k: "logic", size, r: r2 }; };
          if (i.k === "andn") { readReg(i, i.src, size).i64(-1).op("i64xor").get(v).op("i64and").set(res); logic(res); c.get(res).set(R(i.dst)); return; }
          // BSF and BSR leave the register when there is no bit; only ZF is defined, for the source.
          if (i.op === "BSF" || i.op === "BSR") {
            if (i.op === "BSF") c.get(v).op("i64ctz"); else c.i64(63).get(v).op("i64clz").op("i64sub");
            c.get(R(i.dst)).get(v).op("i64eqz").op("i32eqz").op("select").set(R(i.dst));
            logic(v); return;
          }
          if (i.op === "TZCNT") { c.get(v); if (size === 4) c.i64(0x100000000).op("i64or"); c.op("i64ctz"); }
          else if (i.op === "LZCNT") { c.get(v).op("i64clz"); if (size === 4) c.i64(32).op("i64sub"); }
          else c.get(v).op("i64popcnt");
          c.set(res);
          const f = { k: "split", cf: temp(I32), of: temp(I32), rest: temp(I64), r: res };
          if (i.op === "POPCNT") c.i32(0); else c.get(v).op("i64eqz");
          c.set(f.cf).i32(0).set(f.of);
          c.get(res).i64(1).op("i64xor").i64(8).op("i64shl").set(f.rest); // PF is 0
          flags = f; c.get(res).set(R(i.dst)); return;
        }
        case "crc": { // a lookup for each byte, in tables of the emulator (crc32.cc)
          const v = i.reg ? temp(I64) : loadValue(i, size), crc = temp(I64), x = temp(I64);
          if (i.reg) readReg(i, i.src, size).set(v);
          readReg(i, i.dst, 4).tee(crc).get(v).op("i64xor").set(x);
          if (size < 4) c.get(crc).i64(8 * size).op("i64shr_u"); else c.i64(0);
          c.op("wrap");
          for (let n = 0; n < size; n++) c.get(x).i64(8 * n).op("i64shr_u").op("wrap").i32(255).op("i32and").i32(2).op("i32shl").load32(this.o.crc + 1024 * (size - 1 - n)).op("i32xor");
          c.op("extend_u").set(R(i.dst)); return;
        }
        case "bswap": readReg(i, i.dst, size); swapped(size); c.set(R(i.dst)); return;
        case "movbe": {
          if (form === "GE") { const v = loadValue(i, size); c.get(v); swapped(size); c.set(R(i.dst)); return; }
          memory(i, size, true, () => { host(); readReg(i, i.src, size); swapped(size); c.store(size); });
          return;
        }
        case "bit": {
          const a = temp(I64), n = temp(I64), cf = temp(I32); split();
          readReg(i, i.dst, size).set(a);
          if (i.by === "I") c.i64(i.ib & size * 8 - 1); else c.get(R(i.src)).i64(size * 8 - 1).op("i64and");
          c.set(n);
          c.get(a).get(n).op("i64shr_u").op("wrap").i32(1).op("i32and").set(cf);
          flags = { ...flags, cf };
          if (!i.op) return;
          c.get(a).i64(1).get(n).op("i64shl");
          if (i.op === "S") c.op("i64or"); else if (i.op === "C") c.op("i64xor"); else c.i64(-1).op("i64xor").op("i64and");
          c.set(R(i.dst)); return;
        }
        case "vector": vector(i); return;
        case "adx": {
          const a = temp(I64), b = i.reg ? temp(I64) : loadValue(i, size);
          if (i.reg) readReg(i, i.src, size).set(b);
          readReg(i, i.dst, size).set(a);
          const res = adx(i, a, b);
          c.get(res).set(R(i.dst)); return;
        }
        case "mul": case "mulx": {
          const a = temp(I64), b = i.reg ? temp(I64) : loadValue(i, size), lo = temp(I64), hi = temp(I64), x = i.k === "mulx";
          if (i.reg) readReg(i, x ? i.src2 : i.src, size).set(b);
          readReg(i, x ? 2 : 0, size).set(a);
          c.get(a).get(b).op("i64mul").set(lo);
          if (size === 8) highHalf(a, b).set(hi);
          else { c.get(lo).i64(32).op("i64shr_u").set(hi); c.get(lo); trunc(4); c.set(lo); }
          c.get(lo).set(R(x ? i.src : 0)).get(hi).set(R(x ? i.dst : 2)); // the high half stays when both go to one register
          if (!x) productFlags(size, lo, () => c.get(hi).i64(0).op("i64ne"));
          return;
        }
        case "imul": {
          const a = temp(I64), b = temp(I64), lo = temp(I64), v = i.reg ? undefined : loadValue(i, size);
          signed(() => v !== undefined ? c.get(v) : readReg(i, i.src, size), size); c.set(a);
          if (i.three) c.i64(i.id); else signed(() => readReg(i, i.dst, size), size);
          c.set(b);
          c.get(a).get(b).op("i64mul").set(lo);
          if (size === 4) {
            const wide = temp(I32); c.get(lo).get(lo).op("i64ext32").op("i64ne").set(wide).get(lo); trunc(4); c.set(lo);
            productFlags(4, lo, () => c.get(wide));
          } else productFlags(8, lo, () => { // the signed high half is not the sign of the low half
            highHalf(a, b);
            c.get(a).i64(63).op("i64shr_s").get(b).op("i64and").op("i64sub").get(b).i64(63).op("i64shr_s").get(a).op("i64and").op("i64sub");
            c.get(lo).i64(63).op("i64shr_s").op("i64ne");
          });
          c.get(lo).set(R(i.dst)); return;
        }
        case "unary": case "shift": {
          const f = i.k === "unary" ? unary : i.cl ? shiftCl : shift;
          if (i.reg) { const a = temp(I64); readReg(i, i.dst, size).set(a); const res = f(i, a); writeReg(i, i.dst, size, () => c.get(res)); return; }
          memory(i, size, true, () => { const a = temp(I64); host().load(size).set(a); const res = f(i, a); host().get(res).store(size); });
          return;
        }
        case "cmov": {
          let v; if (!i.reg) v = loadValue(i, size);
          getFlags();
          if (v !== undefined) c.get(v); else readReg(i, i.src, size);
          readReg(i, i.dst, size); condition(i.cc); c.op("select").set(R(i.dst)); return;
        }
        case "set": {
          const v = temp(I64); condition(i.cc); c.i32(0).op("i32ne").op("extend_u").set(v);
          if (i.reg) writeReg(i, i.dst, 1, () => c.get(v)); else memory(i, 1, true, () => host().get(v).store(1));
          return;
        }
        case "push":
          memory(stackSlot(i, -8), 8, true, () => {
            host(); if (form === "I") c.i64(i.id); else c.get(R(i.dst)); c.store(8);
            c.get(R(4)).i64(8).op("i64sub").set(R(4));
          });
          return;
        case "pushm": {
          const v = loadValue(i, 8);
          memory(stackSlot(i, -8), 8, true, () => { host().get(v).store(8); c.get(R(4)).i64(8).op("i64sub").set(R(4)); });
          return;
        }
        case "cmpxchg": memory(i, size, true, () => { // it writes in any case
          const a = temp(I64), m = temp(I64);
          readReg(i, 0, size).set(a); host().load(size).set(m);
          alu("CMP", size, a, m);
          host(); readReg(i, i.src, size).get(m).get(a).get(m).op("i64eq").op("select").store(size);
          c.get(R(0)).get(m).get(a).get(m).op("i64eq").op("select").set(R(0));
        }); return;
        case "xadd": memory(i, size, true, () => {
          const m = temp(I64), b = temp(I64);
          readReg(i, i.src, size).set(b); host().load(size).set(m);
          const res = alu("ADD", size, m, b);
          host().get(res).store(size); c.get(m).set(R(i.src));
        }); return;
        case "swap": memory(i, size, true, () => {
          const m = temp(I64);
          host().load(size).set(m); host(); readReg(i, i.src, size).store(size);
          writeReg(i, i.src, size, () => c.get(m));
        }); return;
        case "pop": {
          const v = loadValue(stackSlot(i, 0), 8);
          c.get(R(4)).i64(8).op("i64add").set(R(4)); c.get(v).set(R(i.dst)); return;
        }
        case "leave": {
          const v = loadValue({ ...stackSlot(i, 0), base: 5 }, 8);
          c.get(R(5)).i64(8).op("i64add").set(R(4)); c.get(v).set(R(5)); return;
        }
      }
      throw new Error("kind " + i.k);
    };
    // Push the return address of a call.
    const pushReturn = i => {
      place(stackSlot(i, -8), 8, true);
      host(); ripAt(i.end)().store(8);
      c.get(R(4)).i64(8).op("i64sub").set(R(4));
      have |= 16; dirty |= 16;
    };

    // The call i as a call of WebAssembly, see callFunction(). It goes on behind it.
    const callOut = (i, to) => {
      const direct = i.k === "call";
      spill(); setRip(to); setPrevious(to); count(); counted("callOut");
      if (direct) { i.linked = true; c.own(copyOf(i)); } else c.i32(0);
      ripAt(i.end)(); c.i32(this.mode).call(CALL).if(false).op("return").end();
      counted("callBack");
      c.i32(1).i32(o.userPl).load8().op("i32shl").set(L.access);
      limit();
      vhave = new Set(); vdirty = new Set(); have = 0; dirty = 0; flags = { k: "mem" }; forget();
      c.i32(0).set(L.n); live = true; since = 0;
    };
    const goBack = to => {
      const depth = temp(I32);
      spill(); setRip(to); setPrevious(to); count();
      c.i32(o.depth).load32().tee(depth).if();
      c.get(depth).i32(3).op("i32shl").load(8, o.waiting - 8); to(); c.op("i64eq").if(true); counted("retBack"); c.op("return").end();
      c.end();
      counted("exitHandler"); c.i32(0).returnCall(JUMP);
    };

    // ---- the control flow
    const labels = new Map();
    const inside = (b, t) => r.blocks.has(t) && !b.cut?.has(t);
    // Go to target, with the instructions so far in since.
    const branch = (b, target, link) => {
      if (!inside(b, target)) { leaveTo(ripAt(target), link ? "exitLink" : "exitPlain", link); return; }
      const to = r.blocks.get(target);
      if (!to.merge && !to.header) { to.inline = true; tree(to); return; }
      vflush();
      if (!to.dead) { if (writesFlags) materialise(); }
      need(to.have & ~have);
      pending().set(L.n); live = true; since = 0;
      if (to.header && to.n <= b.n) { // a turn of a loop: time for an event?
        c.get(L.n).get(L.limit).op("i32ge_s").if(false);
        leaveTo(ripAt(target), "exitTurn");
        c.end().br(labels.get(to));
      } else if (to.merge) c.br(labels.get(to));
      else tree(to);
    };
    const body = b => {
      if (!b.inline) {
        have = b.have; dirty = b.dirty; since = 0; live = true;
        vhave = new Set(); vdirty = new Set(); forget();
        flags = { k: writesFlags ? "local" : "mem" };
      }
      for (const i of b.code) {
        const last = i === b.code.at(-1);
        if (i.k === "jcc") {
          since++;
          condition(i.cc);
          { const a = inside(b, i.target), z = inside(b, i.end); c.if(a === z ? undefined : a); }
          const saved = [have, dirty, since, live, flags, new Set(vhave), new Set(vdirty), { ...values }, new Map(groups)];
          branch(b, i.target, i);
          c.end(); [have, dirty, since, live, flags, vhave, vdirty, values, groups] = saved;
          branch(b, i.end);
          return;
        }
        if (i.k === "jmp") { since++; branch(b, i.target, i); return; }
        if (["call", "calli", "jmpi", "ret"].includes(i.k)) {
          need(this.effects(i).use);
          let v;
          if (i.k === "ret") v = loadValue(stackSlot(i, 0), 8);
          else if (i.k !== "call") { if (i.reg) c.get(R(i.dst)).set(v = temp(I64)); else v = loadValue(i, 8); }
          if (v !== undefined) { canonical(v).op("i32eqz").if(false); leaveAt(i); c.end(); }
          if (i.k === "ret") { c.get(R(4)).i64(8 + (i.id & 0xffff)).op("i64add").set(R(4)); have |= 16; dirty |= 16; }
          else if (i.k !== "jmpi") pushReturn(i);
          changed(i);
          since++;
          const to = i.k === "call" ? ripAt(i.target) : () => c.get(v);
          if (i.out && inside(b, i.end)) { callOut(i, to); branch(b, i.end); }
          else if (i.k === "call") branch(b, i.target, i);
          else if (i.k === "ret") goBack(to);
          else leaveTo(to, "exitHandler");
          return;
        }
        if (last && !b.succ.length) { handOver(i); return; } // ends the trace
        instruction(i); since++; changed(i);
      }
      branch(b, b.succ[0]);
    };
    const within = (b, merges) => {
      if (!merges.length) { body(b); return; }
      const [y, ...rest] = merges;
      c.block(); labels.set(y, c.depth);
      within(b, rest);
      c.end();
      tree(y);
    };
    const tree = b => {
      const merges = b.children.filter(x => x.merge).sort((x, y) => y.n - x.n);
      if (b.header) { c.loop(); labels.set(b, c.depth); within(b, merges); c.end(); }
      else within(b, merges);
    };

    // entry: RIP is after the first instruction, see attach()
    const start = r.order[0], first = start.code[0];
    copyOf(first);
    if (memoryUsed) {
      c.i32(o.alignMask).load32().if(false); this.fallback(c, first); c.end();
      c.i32(1).i32(o.userPl).b.push(0x2d, 0); uleb(c.b, 0); c.op("i32shl").set(L.access);
    }
    counted("entries");
    c.own(0).i32(1).store32();
    c.i32(o.rip).load(8).i64(first.end).op("i64sub").set(L.base);
    limit();
    c.block(); leftLabel = c.depth;
    if (start.header) {
      if (writesFlags && !start.dead) getFlags();
      need(start.have);
      tree(start);
    } else { start.inline = true; tree(start); }
    c.op("unreachable").end();
    if (left || c.usesLeft) leaveShared();
    c.fill(); r.code = c; r.first = first;
    return r;
  }
  // Leave to the interpreter: the usual handler, alone.
  fallback(c, first) {
    const o = this.o;
    c.own(first.copy).i32(this.handler(first)).returnCallIndirect(T_HANDLER);
  }

  // Registers that our code for an instruction needs in locals, and changes.
  // A partial write needs the old value too.
  effects(i) {
    if (i.fx) return i.fx;
    let use = 0, def = 0;
    const bit = (n, size) => n >= 16 ? 0 : 1 << (size === 1 && !i.ext && n & 4 ? n - 4 : n);
    const read = (n, size = 8) => { use |= bit(n, size); };
    const write = (n, size = 8) => { def |= bit(n, size); if (size < 4) use |= bit(n, size); };
    const size = i.size ?? 8, mem = MEMORY_KINDS.has(i.k) && !i.reg && i.form !== "Iq";
    if (i.k === "lea" || mem) { read(i.base); if (i.index !== 4) read(i.index); }
    switch (i.k) {
      case "zero": write(i.dst, size); break;
      case "lea": write(i.dst); break;
      case "push": if (i.form !== "I") read(i.dst); read(4); write(4); break;
      case "pushm": read(4); write(4); break;
      case "cmpxchg": read(0); write(0); read(i.src); break;
      case "xadd": read(i.src); write(i.src); break;
      case "swap": read(i.src, size); write(i.src, size); break;
      case "pop": read(4); write(4); write(i.dst); break;
      case "leave": read(5); write(4); write(5); break;
      case "cdqe": read(0); write(0); break;
      case "cdq": read(0); write(2); break;
      case "xchg": read(i.dst); read(i.src); write(i.dst); write(i.src); break;
      case "call": case "ret": read(4); write(4); break;
      case "calli": if (i.reg) read(i.dst); read(4); write(4); break;
      case "jmpi": if (i.reg) read(i.dst); break;
      case "movx": if (i.reg) read(i.src, size); write(i.dst); break;
      case "mov":
        if (i.form === "Iq") { write(i.dst); break; }
        if (i.reg || i.form === "GE") write(i.dst, size);
        if (i.form === "EG" || i.reg && i.form === "GE") read(i.src, size);
        break;
      case "alu": {
        const test = i.op === "CMP" || i.op === "TEST";
        if (i.reg || i.form === "GE" || i.form === "same") { read(i.dst, size); if (!test) write(i.dst, size); }
        if (i.form !== "I" && i.form !== "same" && (i.reg || i.form === "EG")) read(i.src, size);
        break;
      }
      case "rotate": if (i.reg) { read(i.dst); write(i.dst); } break;
      case "rorx": if (i.reg) read(i.src); write(i.dst); break;
      case "shiftx": if (i.reg) read(i.src); read(i.src2); write(i.dst); break;
      case "andn": read(i.src); if (i.reg) read(i.src2); write(i.dst); break;
      case "crc": read(i.dst); if (i.reg) read(i.src, size); write(i.dst); break;
      case "bswap": read(i.dst); write(i.dst); break;
      case "movbe": if (i.form === "GE") write(i.dst); else read(i.src); break;
      case "bit": read(i.dst); if (i.by === "G") read(i.src); if (i.op) write(i.dst); break;
      case "count": if (i.op[0] === "B") read(i.dst); if (i.reg) read(i.src); write(i.dst); break;
      case "vector": if (i.v.from === "g" && i.reg) read(i.src); if (i.v.to === "g" && i.reg) write(i.dst); break;
      case "adx": read(i.dst); if (i.reg) read(i.src); write(i.dst); break;
      case "mul": read(0); if (i.reg) read(i.src); write(0); write(2); break;
      case "mulx": read(2); if (i.reg) read(i.src2); write(i.src); write(i.dst); break;
      case "imul": if (!i.three) read(i.dst); if (i.reg) read(i.src); write(i.dst); break;
      case "cmov": read(i.dst); write(i.dst); if (i.reg) read(i.src, size); break;
      case "unary": case "shift": if (i.reg) { read(i.dst, size); write(i.dst, size); } if (i.cl) read(1); break;
      case "set": if (i.reg) write(i.dst, 1); break;
    }
    return i.fx = { use, def };
  }

  // Which registers are in locals ("have") and newer than memory ("dirty") at
  // the start of each block. A register is loaded where it is first used, but
  // before a loop that uses it.
  placeRegisters(r) {
    const after = (i, dirty, have) => {
      if (i.out) return [0, 0];
      if (i.k === "other") return [0, LEAVES_STATE.test(i.name) ? have : 0];
      const { use, def } = this.effects(i);
      return [dirty | def, have | use | def];
    };
    const inside = (b, t) => r.blocks.has(t) && !b.cut?.has(t);
    for (const b of r.order) {
      b.dirty = 0; b.have = 0xffff; b.force = 0; b.used = 0;
      for (const i of b.code) if (i.k !== "other") { const { use, def } = this.effects(i); b.used |= use | def; }
    }
    for (const h of r.order) if (h.header) {
      const loop = new Set([h]), work = h.pred.filter(p => p.n >= h.n);
      while (work.length) { const b = work.pop(); if (!loop.has(b)) { loop.add(b); work.push(...b.pred); } }
      for (const b of loop) h.force |= b.used;
      h.loop = loop;
    }
    for (let changed = true; changed;) {
      changed = false;
      for (const b of r.order) {
        let d = b.dirty; for (const i of b.code) [d] = after(i, d, 0);
        b.dirtyOut = d;
        for (const t of b.succ) if (inside(b, t)) { const to = r.blocks.get(t); if (d & ~to.dirty) { to.dirty |= d; changed = true; } }
      }
    }
    for (const b of r.order) b.out = 0xffff;
    for (let changed = true; changed;) {
      changed = false;
      for (const b of r.order) {
        let have = b === r.order[0] ? 0 : 0xffff;
        for (const p of b.pred) have &= p.out;
        have |= b.dirty | b.force;
        b.have = have;
        let d = b.dirty; for (const i of b.code) [d, have] = after(i, d, have);
        if (have !== b.out) { b.out = have; changed = true; }
      }
    }
  }

  // commit up to an instruction, run its handler; returns async_event
  stepFunction() {
    const c = new Code(5), o = this.o;
    c.i32(o.rip).get(1).store(8).i32(o.prevRip).get(0).store(8);
    c.i32(o.icount).i32(o.icount).load(8).get(2).op("extend_s").op("i64add").store(8);
    c.get(3).get(4).callIndirect(T_HANDLER);
    c.i32(o.asyncEvent).load32();
    return c;
  }
  // From one region straight to the next one, with the checks of linkTrace() and
  // td_jit_dispatch(). All else is up to these: no valid link, an event is due,
  // or code that is not translated, which they take samples of.
  // proceed: no event. go: next is a decoded instruction, or 0.
  proceed(c) {
    const o = this.o;
    c.i32(o.asyncEvent).load32().op("i32eqz");
    c.i32(o.icount).load32().i32(o.lastSync).load32().op("i32sub").i32(o.countdown).load32().op("i32lt_u").op("i32and");
  }
  go(c, next) {
    const o = this.o;
    c.get(next).i32(0).op("i32ne").op("i32and").get(next).load32(HANDLER).i32(o.base).op("i32ge_u").op("i32and").if(true);
    c.i32(o.rip).i32(o.rip).load(8).get(next).load8(LENGTH).op("extend_u").op("i64add").store(8);
    c.get(next).get(next).load32(HANDLER).returnCallIndirect(T_HANDLER);
    c.end();
  }
  nowhere(c, rip) { return c.i32(this.o.rip).load(8).tee(rip).i64(16).op("i64shl").i64(16).op("i64shr_s").get(rip).op("i64ne"); } // is RIP not canonical?
  // link(i): i keeps the link in its copy. No link ever leads to an address that is
  // not canonical, so only the slow way asks for that. The jump must not have
  // happened then: it is taken back, and the usual handler raises the fault.
  linkFunction() {
    const c = new Code(1), o = this.o, next = c.local(I32), rip = c.local(I64);
    this.proceed(c);
    c.get(0).load32(LINK_STAMP).i32(o.linkStamp).load32().op("i32ge_u").op("i32and");
    c.get(0).load32(NEXT).set(next);
    this.go(c, next);
    this.nowhere(c, rip); c.if(false);
    c.get(rip).get(0).load(4, ID).op("i64ext32").op("i64sub").set(rip);
    c.i32(o.rip).get(rip).store(8).i32(o.prevRip).get(rip).get(0).load(1, LENGTH).op("i64sub").store(8);
    c.i32(o.icount).i32(o.icount).load(8).i64(1).op("i64sub").store(8);
    c.get(0).load(2, OPCODE).i64(this.names.indexOf("CALL_Jq")).op("i64eq").if().i32(o.regs + 32).i32(o.regs + 32).load(8).i64(8).op("i64add").store(8).end();
    c.get(0).get(0).load32(HANDLER).returnCallIndirect(T_HANDLER).end();
    c.get(0).returnCall(SLOW_LINK);
    return c;
  }
  // jump(0): to RIP, by the table of td_jit_dispatch().
  jumpFunction() {
    const c = new Code(1), o = this.o, rip = c.local(I64), at = c.local(I32), next = c.local(I32);
    c.i32(o.rip).load(8).tee(rip).get(rip).i64(12).op("i64shr_u").op("i64xor").op("wrap").i32(o.jumpCount - 1).op("i32and").i32(4).op("i32shl").i32(o.jumps).op("i32add").set(at);
    this.proceed(c);
    c.get(at).load(8).get(rip).i32(o.userPl).load8().op("extend_u").i64(62).op("i64shl").op("i64xor").i32(o.mode).load32().op("extend_u").i64(50).op("i64shl").op("i64xor").op("i64eq").op("i32and");
    c.get(at).load32(8).i32(o.linkStamp).load32().op("i32eq").op("i32and");
    c.get(at).load32(12).set(next);
    this.go(c, next);
    c.i32(0).returnCall(SLOW_JUMP);
    return c;
  }
  // call(i or 0, end, mode): what runs from RIP on, up to the RET that goes to end,
  // see goBack(). i keeps the link; 0: by the table. Leaves 0 when the caller may go
  // on at end. Else all calls that wait return to the interpreter's loop: something
  // came back for another reason (an event, a store to code, too many links), or the
  // code behind the call may no longer be the same: TLB flush, mode, alignment check.
  callFunction() {
    const c = new Code(3), o = this.o, depth = c.local(I32), stamp = c.local(I32), rip = c.local(I64);
    c.i32(o.depth).load32().tee(depth).i32(o.waitingSize).op("i32ge_u").if(false);
    c.get(0).if(true); this.nowhere(c, rip); c.if(false).get(0).call(LINK).end().end().i32(1).op("return").end(); // LINK raises the fault
    c.get(depth).i32(3).op("i32shl").get(1).store(8, o.waiting);
    c.i32(o.depth).get(depth).i32(1).op("i32add").store32();
    c.i32(o.linkStamp).load32().set(stamp);
    c.get(0).if(true).get(0).call(LINK).else().i32(0).call(JUMP).end();
    c.i32(o.depth).get(depth).store32();
    c.i32(o.rip).load(8).get(1).op("i64ne");
    c.i32(o.asyncEvent).load32().i32(o.linkStamp).load32().get(stamp).op("i32xor").op("i32or");
    c.i32(o.mode).load32().get(2).op("i32xor").op("i32or").i32(o.alignMask).load32().op("i32or").op("i32or");
    c.i32(o.icount).load32().i32(o.lastSync).load32().op("i32sub").i32(o.countdown).load32().op("i32ge_u").op("i32or");
    return c;
  }
  shared() { return [this.stepFunction(), this.linkFunction(), this.jumpFunction(), this.callFunction()]; }
}
module.exports = { Jit, Code, buildModule, classify, environment, COUNTERS };
