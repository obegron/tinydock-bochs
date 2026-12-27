"use strict";
const { Jit, buildModule } = require(process.env.JIT ?? "../jit/jit.cjs");
const M64 = (1n << 64n) - 1n;
let s = BigInt(process.argv[2] ?? 1) * 0x9e3779b97f4a7c15n & M64;
const rnd = () => { s ^= s << 13n & M64; s ^= s >> 7n; s ^= s << 17n & M64; return s; };
const pick = n => Number((rnd() >> 20n) % BigInt(n));
const CCS = ["O", "NO", "B", "NB", "Z", "NZ", "BE", "NBE", "S", "NS", "P", "NP", "L", "NL", "LE", "NLE"];
const names = [""]; const opOf = n => { let k = names.indexOf(n); if (k < 0) { k = names.length; names.push(n); } return k; };
const INSERTED = 0xfff;
const A = { regs: 0x1000, rip: 0x1080, prevRip: 0x1088, icount: 0x1090, lastSync: 0x1098, asyncEvent: 0x10a0, flagResult: 0x10a8, flagAux: 0x10b0,
  alignMask: 0x10b8, userPl: 0x10bc, fsBase: 0x10c0, gsBase: 0x10c8, countdown: 0x10d0, linkStamp: 0x10d4, mode: 0x10d8, pageBias: 0x10e0, pageAddr: 0x10e8,
  xmm: 0x2000, tlb: 0x10000, stamps: 0x100000, jumps: 0x20000, jumpCount: 4096, entries: 0, pool: 0, crc: 0, tlbSize: 32, tlbCount: 1024, tlbPpf: 8, tlbHost: 16, tlbAccess: 20,
  instrSize: 32, entrySize: 24, entryCount: 1, inserted: INSERTED, countdownSize: 4, poolCount: 1, counters: 0, base: 1000 };
const BLOCK = 0x40000, HOST = 0x800000, LIN = 0x700000000000n, PPF = 0x9000n, RIPBASE = 0x400000n, AREA = 128;
const mem = new WebAssembly.Memory({ initial: 256, maximum: 65536 }), table = new WebAssembly.Table({ element: "anyfunc", initial: 16 });
const dv = new DataView(mem.buffer), g = a => dv.getBigUint64(a, true), p = (a, v) => dv.setBigUint64(a, BigInt.asUintN(64, v), true);
const mask = z => (1n << BigInt(z * 8)) - 1n, sx = (v, z) => BigInt.asIntN(z * 8, v), par = v => { v &= 255n; let n = 0; while (v) { n ^= Number(v & 1n); v >>= 1n; } return n ? 0 : 1; };
// flags: {c,p,a,z,s,o}
const decode = () => { const r = g(A.flagResult), x = g(A.flagAux); const c = Number(x >> 31n & 1n), po = Number(x >> 30n & 1n);
  return { c, p: par(r ^ x >> 8n), a: Number(x >> 3n & 1n), z: r === 0n ? 1 : 0, s: Number(r >> 63n) ^ Number(x & 1n), o: c ^ po }; };
const encode = f => { p(A.flagResult, f.z ? 0n : 256n); p(A.flagAux, BigInt(f.s) | BigInt(f.a) << 3n | (f.p ? 0n : 256n) | BigInt(f.c) << 31n | BigInt(f.c ^ f.o) << 30n); };
const cond = (cc, f) => { const n = cc[0] === "N", b = n ? cc.slice(1) : cc; const v = { O: f.o, B: f.c, Z: f.z, BE: f.c | f.z, S: f.s, P: f.p, L: f.s ^ f.o, LE: f.z | (f.s ^ f.o) }[b]; return !!v !== n; };
// ---- the reference
class Out extends Error {} // an address outside of the page
const inPage = (o, z) => { if (!(o >= 0 && o + z <= 4096)) throw new Out("address of an operand"); };
class Ref {
  constructor(prog) { this.prog = prog; this.r = Array(16).fill(0n); this.f = {}; this.x = Array(16).fill(0n); this.m = new Uint8Array(4096); this.mv = new DataView(this.m.buffer); this.rip = 0; this.n = 0; }
  rd(i, n, z) { return z === 1 && !i.ext && n & 4 ? this.r[n - 4] >> 8n & 255n : this.r[n] & mask(z); }
  wr(i, n, z, v) { v &= mask(z); if (z >= 4) this.r[n] = v; else if (z === 1 && !i.ext && n & 4) this.r[n - 4] = this.r[n - 4] & ~0xff00n | v << 8n; else this.r[n] = this.r[n] & ~mask(z) | v; }
  at(i) { return Number((this.r[i.base] + BigInt(i.disp) - LIN) & M64); }
  ld(o, z) { inPage(o, z); let v = 0n; for (let k = z - 1; k >= 0; k--) v = v << 8n | BigInt(this.m[o + k]); return v; }
  st(o, z, v) { inPage(o, z); for (let k = 0; k < z; k++) { this.m[o + k] = Number(v & 255n); v >>= 8n; } }
  logic(v, z) { v &= mask(z); this.f = { c: 0, o: 0, a: 0, z: v ? 0 : 1, s: Number(v >> BigInt(z * 8 - 1)), p: par(v) }; }
  alu(op, z, a, b) {
    const m = mask(z), top = BigInt(z * 8 - 1); let r;
    if (["AND", "TEST", "OR", "XOR"].includes(op)) { r = op === "OR" ? a | b : op === "XOR" ? a ^ b : a & b; this.logic(r, z); return r; }
    const ci = op === "ADC" || op === "SBB" ? BigInt(this.f.c) : 0n, add = op === "ADD" || op === "ADC";
    const full = add ? a + b + ci : a - b - ci; r = full & m; this.logic(r, z);
    this.f.c = add ? full > m ? 1 : 0 : full < 0n ? 1 : 0; this.f.a = Number((a ^ b ^ r) >> 4n & 1n);
    this.f.o = Number((add ? (a ^ r) & (b ^ r) : (a ^ b) & (a ^ r)) >> top & 1n); return r;
  }
  shift(op, z, a, n) {
    if (!n) return a; const N = BigInt(n), t = BigInt(z * 8 - 1); let r, c, o;
    if (op === "SHL") { r = a << N & mask(z); c = Number(a >> t + 1n - N & 1n); o = c ^ Number(r >> t); }
    else if (op === "SHR") { r = a >> N; c = Number(a >> N - 1n & 1n); o = Number((r << 1n ^ r) >> t & 1n); }
    else { r = sx(a, z) >> N & mask(z); c = Number(sx(a, z) >> N - 1n & 1n); o = 0; }
    this.logic(r, z); this.f.c = c; this.f.o = o; return r;
  }
  step() {
    const i = this.prog.get(this.rip); if (!i) throw new Error("no instruction at " + this.rip);
    let next = i.off + i.len; const { z } = i, t = i.t;
    const dst = () => i.mem && i.memDst ? this.ld(this.at(i), z) : this.rd(i, i.dst, z), out = v => { if (i.mem && i.memDst) this.st(this.at(i), z, v); else this.wr(i, i.dst, z, v); };
    const src = () => i.mem && !i.memDst ? this.ld(this.at(i), i.sz ?? z) : i.imm !== undefined ? BigInt(i.imm) & mask(z) : this.rd(i, i.src, i.sz ?? z);
    if (t === "alu") { const a = dst(), b = i.same ? a : src(), r = this.alu(i.op, z, a, b); if (i.op !== "CMP" && i.op !== "TEST") out(r); }
    else if (t === "incdec") { const a = dst(), c = this.f.c, r = this.alu(i.op === "INC" ? "ADD" : "SUB", z, a, 1n); this.f.c = c; out(r); }
    else if (t === "neg") out(this.alu("SUB", z, 0n, dst())); else if (t === "not") out(~dst() & mask(z));
    else if (t === "shift") { const n = i.cl ? Number(this.r[1] & BigInt(z === 8 ? 63 : 31)) : i.imm; out(this.shift(i.op, z, dst(), n)); }
    else if (t === "mov") out(src()); else if (t === "movx") { let v = src(); if (i.sg) v = sx(v, i.sz); this.wr(i, i.dst, z, v & mask(z)); }
    else if (t === "cmov") { const v = src(); this.wr(i, i.dst, z, cond(i.cc, this.f) ? v : this.rd(i, i.dst, z)); }
    else if (t === "set") out(cond(i.cc, this.f) ? 1n : 0n);
    else if (t === "lea") this.wr(i, i.dst, z, this.r[i.base] + (this.r[i.index] << BigInt(i.scale)) + BigInt(i.disp));
    else if (t === "bt") { const n = this.rd(i, i.src, z) & BigInt(z * 8 - 1), a = dst(), b = 1n << n; this.f.c = a & b ? 1 : 0; if (i.op) out(i.op === "S" ? a | b : i.op === "C" ? a ^ b : a & ~b); }
    else if (t === "rot") { const a = dst(), w = BigInt(z * 8), n = BigInt(i.imm), l = i.op === "ROL" ? n : w - n, r = (a << l | a >> w - l) & mask(z); const top = Number(r >> w - 1n), t2 = Number(r >> w - 2n & 1n);
      if (i.op === "ROL") { this.f.c = Number(r & 1n); this.f.o = this.f.c ^ top; } else { this.f.c = top; this.f.o = top ^ t2; } out(r); }
    else if (t === "adx") { const a = this.rd(i, i.dst, z), v = a + src() + BigInt(this.f[i.fl]); this.f[i.fl] = Number(v >> BigInt(z * 8)); this.wr(i, i.dst, z, v); }
    else if (t === "imul") { const v = sx(this.rd(i, i.dst, z), z) * sx(src(), z), r = v & mask(z); this.logic(r, z); this.f.c = this.f.o = sx(r, z) === v ? 0 : 1; this.wr(i, i.dst, z, r); }
    else if (t === "mul") { const v = this.rd(i, 0, z) * src(), r = v & mask(z), h = v >> BigInt(z * 8); this.logic(r, z); this.f.c = this.f.o = h ? 1 : 0; this.wr(i, 0, z, r); this.wr(i, 2, z, h); }
    else if (t === "tz") { const v = src(); let r = 0; if (i.op === "POPCNT") { for (let w = v; w; w >>= 1n) r += Number(w & 1n); this.f = { c: 0, o: 0, a: 0, s: 0, p: 0, z: v ? 0 : 1 }; }
      else { if (i.op === "TZCNT") while (r < z * 8 && !(v >> BigInt(r) & 1n)) r++; else while (r < z * 8 && !(v >> BigInt(z * 8 - 1 - r) & 1n)) r++; this.f = { c: v ? 0 : 1, o: 0, a: 0, s: 0, p: 0, z: r ? 0 : 1 }; } this.wr(i, i.dst, z, BigInt(r)); }
    else if (t === "xchgm") { const a = this.ld(this.at(i), z); this.st(this.at(i), z, this.rd(i, i.src, z)); this.wr(i, i.src, z, a); }
    else if (t === "xadd") { const a = this.ld(this.at(i), z), b = this.rd(i, i.src, z), r = this.alu("ADD", z, a, b); this.st(this.at(i), z, r); this.wr(i, i.src, z, a); }
    else if (t === "cmpx") { const o = this.at(i), m = this.ld(o, z), a = this.rd(i, 0, z); this.alu("CMP", z, a, m); if (a === m) this.st(o, z, this.rd(i, i.src, z)); else this.wr(i, 0, z, m); }
    else if (t === "vload") this.x[i.dst] = this.ld(this.at(i), 16); else if (t === "vstore") this.st(this.at(i), 16, this.x[i.src]);
    else if (t === "vxor") this.x[i.dst] ^= this.x[i.src];
    else if (t === "vadd") { const a = this.x[i.dst], b = this.x[i.src]; this.x[i.dst] = (a + b & M64) | ((a >> 64n) + (b >> 64n) & M64) << 64n; }
    else if (t === "jcc") { if (cond(i.cc, this.f)) next = i.target; } else if (t === "jmp") next = i.target;
    else if (t === "push") { const v = this.r[i.dst]; this.r[4] = this.r[4] - 8n; this.st(Number(this.r[4] - LIN), 8, v); }
    else if (t === "pop") { const v = this.ld(Number(this.r[4] - LIN), 8); this.r[4] = this.r[4] + 8n; this.r[i.dst] = v; }
    else if (t === "clc") this.f.c = 0; else if (t === "keep" || t === "end" || t === "nop") {} else throw new Error("ref " + t);
    this.rip = next; this.n++; return i;
  }
}
// ---- random programs. r14: address of the data. r15 and rsp move, in other parts
// of the page. A loop can bring them to its end: that ends the program (Out).
const S = { 1: "b", 2: "w", 4: "d", 8: "q" };
function program() {
  const n = 6 + pick(40), list = [], one = () => {
    const reg = () => { const r = pick(8); return r === 4 ? 3 : r === 7 ? 9 : r; }, z = [1, 2, 4, 4, 8, 8][pick(6)], w = z >= 4 ? z : 8, X = S[z], W = S[w];
    const far = pick(2); // by r15, which moves
    const i = { ext: pick(2) === 1, base: far ? 15 : 14, disp: far ? pick(100) : pick(AREA - 16), index: 4, scale: 0, dst: reg(), src: reg(), mem: pick(3) === 0 };
    const breg = zz => { if (zz === 1) { i.dst = pick(4) + (i.ext ? 0 : pick(2) * 4); i.src = pick(4) + (i.ext ? 0 : pick(2) * 4); } };
    const m = extra => Object.assign(i, extra);
    switch (pick(31)) {
      case 27: if (pick(2)) return m({ t: "mov", z: 8, name: "MOV_Op64_GqEq", memDst: false, mem: false, ext: true, dst: 15, src: 14 }); // falls through
      case 28: { const op = pick(2) ? "ADD" : "SUB"; return m({ t: "alu", op, z: 8, name: `${op}_EqId`, memDst: true, mem: false, ext: true, dst: 15, imm: 1 + pick(24) }); }
      case 29: return m({ t: "push", z: 8, name: "PUSH_Eq", mem: false });
      case 30: return m({ t: "pop", z: 8, name: "POP_Eq", mem: false });
      case 0: case 1: case 2: { const op = ["ADD", "SUB", "AND", "OR", "XOR", "CMP", "TEST", "ADC", "SBB"][pick(z === 1 ? 7 : 9)]; breg(z); const form = pick(3);
        if (form === 0) return m({ t: "alu", op, z, name: `${op}_E${X}G${X}`, memDst: true });
        if (form === 1 && op !== "TEST") return m({ t: "alu", op, z, name: `${op}_G${X}E${X}`, memDst: false });
        const imm = Number(sx(rnd() >> BigInt(pick(64)), z >= 4 ? 4 : z)); return m({ t: "alu", op, z, name: `${op}_E${X}${{ 1: "Ib", 2: "Iw", 4: "Id", 8: "Id" }[z]}`, memDst: true, imm }); }
      case 3: i.mem = false; return m({ t: "alu", op: "TEST", same: true, z: Math.max(z, 2), name: `TEST_E${S[Math.max(z, 2)]}G${S[Math.max(z, 2)]}_IDIOM` });
      case 4: i.mem = false; i.src = i.dst; { const zz = Math.max(z, 2); return m({ t: "alu", op: "XOR", z: zz, name: `XOR_E${S[zz]}G${S[zz]}_ZERO_IDIOM` }); }
      case 5: case 6: { const op = pick(2) ? "INC" : "DEC"; return m({ t: "incdec", op, z: w, name: `${op}_E${W}`, memDst: true }); }
      case 7: return pick(2) ? m({ t: "neg", z: w, name: `NEG_E${W}`, memDst: true }) : m({ t: "not", z: w, name: `NOT_E${W}`, memDst: true });
      case 8: case 9: { const op = ["SHL", "SHR", "SAR"][pick(3)]; if (pick(2)) return m({ t: "shift", op, z: w, cl: true, name: `${op}_E${W}`, memDst: true }); breg(z); return m({ t: "shift", op, z, imm: 1 + pick(z * 8 - 1), ib: true, name: `${op}_E${X}Ib`, memDst: true }); }
      case 10: breg(z); return m({ t: "mov", z, name: `MOV_${z === 8 ? "Op64_" : ""}E${X}G${X}`, memDst: true });
      case 11: breg(z); return m({ t: "mov", z, name: `MOV_${z === 8 ? "Op64_" : ""}G${X}E${X}`, memDst: false });
      case 12: { const sz = [1, 2, 4][pick(3)], sg = sz === 4 || pick(2), zz = sz === 4 ? 8 : w; const d = i.dst; breg(sz); i.dst = d; return m({ t: "movx", sz, sg, z: zz, name: `MOV${sg ? sz === 4 ? "SXD" : "SX" : "ZX"}_G${S[zz]}E${S[sz]}`, memDst: false }); }
      case 13: { const cc = CCS[pick(16)]; return m({ t: "cmov", cc, z: w, name: `CMOV${cc}_G${W}E${W}`, memDst: false }); }
      case 14: { const cc = CCS[pick(16)]; breg(1); return m({ t: "set", cc, z: 1, name: `SET${cc}_Eb`, memDst: true }); }
      case 15: i.mem = true; i.isLea = true; return m({ t: "lea", z: w, name: `LEA_G${W}M`, base: reg(), index: reg(), scale: pick(4), disp: pick(1000) - 500 });
      case 16: { const op = ["", "S", "R", "C"][pick(4)]; i.mem = false; return m({ t: "bt", op, z: w, name: `BT${op}_E${W}G${W}` }); }
      case 17: { const op = pick(2) ? "ROL" : "ROR"; return m({ t: "rot", op, z: w, imm: 1 + pick(w * 8 - 1), ib: true, name: `${op}_E${W}Ib`, memDst: true }); }
      case 18: { const fl = pick(2) ? "c" : "o"; return m({ t: "adx", fl, z: w, name: `AD${fl.toUpperCase()}X_G${W}E${W}`, memDst: false }); }
      case 19: return pick(2) ? m({ t: "imul", z: w, name: `IMUL_G${W}E${W}`, memDst: false }) : m({ t: "mul", z: w, name: w === 8 ? "MUL_RAXEq" : "MUL_EAXEd", memDst: false });
      case 20: { const op = ["TZCNT", "LZCNT", "POPCNT"][pick(3)]; return m({ t: "tz", op, z: w, name: `${op}_G${W}E${W}`, memDst: false }); }
      case 21: i.mem = true; { const k = pick(3); return k === 0 ? m({ t: "xchgm", z: w, name: `XCHG_E${W}G${W}` }) : k === 1 ? m({ t: "xadd", z: w, name: `XADD_E${W}G${W}` }) : m({ t: "cmpx", z: w, name: `CMPXCHG_E${W}G${W}` }); }
      case 22: { const k = pick(4); i.dst = pick(4); i.src = pick(4); i.mem = k < 2; return m({ t: ["vload", "vstore", "vxor", "vadd"][k], z: 16, name: ["MOVDQU_VdqWdq", "MOVDQU_WdqVdq", "PXOR_VdqWdq", "PADDQ_VdqWdq"][k] }); }
      case 23: i.mem = false; return pick(3) ? m({ t: "nop", name: "NOP" }) : pick(2) ? m({ t: "clc", name: "CLC" }) : m({ t: "keep", name: "SQRTPS_VpsWps" });
      default: { const cc = CCS[pick(16)]; i.mem = false; return pick(6) ? m({ t: "jcc", cc, name: `J${cc}_Jq` }) : m({ t: "jmp", name: "JMP_Jq" }); }
    }
  };
  let off = pick(3000); const start = off;
  for (let k = 0; k < n; k++) { const i = one(); i.off = off; i.len = 1 + pick(9); off += i.len; i.n = k; list.push(i); }
  list.push({ t: "end", name: "HLT", off, len: 1, dst: 0, src: 0, base: 0, index: 4, disp: 0, scale: 0, n });
  for (const i of list) if (i.t === "jcc" || i.t === "jmp") i.target = pick(12) === 0 && 0 ? 0 : list[i.t === "jmp" && i.n + 1 <= n ? Math.min(n, i.n + 1 + pick(6)) : pick(3) ? Math.max(0, i.n - pick(12)) : Math.min(n, i.n + pick(9))].off;
  return { list, start, map: new Map(list.map(i => [i.off, i])) };
}
const TR = 5; // handler number: a trampoline to JS
function pack(prog) {
  const traces = [], ins = [];
  prog.list.forEach((x, k) => { let len = 1; const max = 1 + pick(12), first = ins.length;
    for (let j = k; ; j++) { const i = prog.list[j]; ins.push(i); if (i.t === "jmp" || i.t === "end" || j - k + 1 >= max) break; }
    ins.push(null); traces.push([x.off, ins.length - first, first]); });
  const buf = new ArrayBuffer(16 + 8 * traces.length + 36 * ins.length + 4096), v = new DataView(buf);
  v.setUint32(0, buf.byteLength, true); v.setUint32(4, traces.length, true); v.setUint32(8, ins.length, true);
  traces.forEach(([o, l, f], k) => { v.setUint16(16 + 8 * k, o, true); v.setUint16(18 + 8 * k, l, true); v.setUint32(20 + 8 * k, f, true); });
  const base = 16 + 8 * traces.length, at = new Map();
  ins.forEach((i, k) => { const a = base + 32 * k; v.setUint32(base + 32 * ins.length + 4 * k, TR, true); if (!i) { v.setUint16(a + 8, INSERTED, true); return; }
    at.set(a, i); v.setUint32(a, TR, true); v.setUint16(a + 8, opOf(i.name), true);
    const extra = i.grp ??= pick(4) ? 0 : 1 + pick(20); v.setUint8(a + 10, i.len + extra); v.setUint8(a + 21, extra ? i.len : 0);
    v.setUint8(a + 11, 2 | (i.mem ? 0 : 16) | (i.ext ? 32 : 0)); v.setUint8(a + 12, i.dst); v.setUint8(a + 13, i.src); v.setUint8(a + 16, 3); v.setUint8(a + 17, i.base); v.setUint8(a + 18, i.index); v.setUint8(a + 19, i.scale);
    if (i.target !== undefined) v.setInt32(a + 24, i.target - (i.off + i.len + extra), true); else if (i.imm !== undefined) v.setInt32(a + 24, i.imm, true);
    if (i.t[0] === "v") v.setUint8(a + 25, 1);
    v.setInt32(a + 28, i.disp, true); });
  return { buf, at };
}
let ref, copies, jitErr = null, why = "", loopsSeen = 0;
const tlbEntry = A.tlb + Number(LIN >> 12n & 1023n) * 32;
// The entry for the page: 0 invalid, 1 and 2 valid, 3 as Bochs keeps a page of a
// device: no host address, 0x800 in the address, and all access allowed.
const tlb = n => { p(tlbEntry, n === 3 ? LIN | 0x800n : n ? LIN : M64); p(tlbEntry + 8, PPF); dv.setUint32(tlbEntry + 16, n === 3 ? 0 : HOST, true); dv.setUint32(tlbEntry + 20, 0xf, true); };
const stats = { checks: 0, places: 0, refused: 0, steps: 0, exits: 0, left: 0, instructions: 0 };
function check(where, prev) {
  stats.checks++; const n = Number(g(A.icount) - 1000n);
  if (n < ref.n) throw new Error(`${where}: count went back: ${n} after ${ref.n}`);
  while (ref.n < n) ref.step();
  const bad = [];
  for (let r = 0; r < 16; r++) if (g(A.regs + r * 8) !== ref.r[r]) bad.push(`r${r} ${g(A.regs + r * 8).toString(16)} want ${ref.r[r].toString(16)}`);
  const f = decode(); for (const k of "cpazso") if (f[k] !== ref.f[k]) bad.push(`${k}f ${f[k]} want ${ref.f[k]}`);
  for (let r = 0; r < 4; r++) { const x = g(A.xmm + r * 32) | g(A.xmm + r * 32 + 8) << 64n; if (x !== ref.x[r]) bad.push(`xmm${r}`); }
  const rip = Number(g(prev ? A.prevRip : A.rip) - RIPBASE); if (rip !== ref.rip) bad.push(`rip ${rip} want ${ref.rip}`);
  if (Buffer.compare(new Uint8Array(mem.buffer, HOST, 4096), ref.m)) { const m = new Uint8Array(mem.buffer, HOST, 4096); bad.push(`mem ${m.findIndex((x, k) => x !== ref.m[k])}`); }
  const low = new Uint8Array(mem.buffer, 0, 4096), hit = low.findIndex(x => x); if (hit >= 0) { low.fill(0); bad.push(`the host's own memory was written at ${hit}`); }
  if (bad.length) throw new Error(`${where} at count ${n}: ${bad.join(", ")}`);
}
const toMem = () => { for (let r = 0; r < 16; r++) p(A.regs + r * 8, ref.r[r]); encode(ref.f); for (let r = 0; r < 4; r++) { p(A.xmm + r * 32, ref.x[r]); p(A.xmm + r * 32 + 8, ref.x[r] >> 64n); } new Uint8Array(mem.buffer, HOST, 4096).set(ref.m); };
const handler = copy => { stats.steps++; check("handler", true); const i = copies.get(copy); const j = ref.step(); if (i !== j) throw new Error(`handler of ${i?.n} want ${j.n}`);
  toMem(); p(A.rip, RIPBASE + BigInt(ref.rip)); p(A.prevRip, RIPBASE + BigInt(ref.rip)); p(A.icount, g(A.icount) + 1n); if (i.t === "end") dv.setUint32(A.asyncEvent, 1, true); else tlb(pick(4)); };
// Where the operand at la is, or 0: the region is left before the instruction then,
// and the check after it compares all registers, flags and memory.
const place = (la, how) => { stats.places++; const o = Number(BigInt.asUintN(64, la) - LIN); tlb(pick(4)); if (o >= 0 && o + (how & 255) <= 4096 && pick(8)) return HOST + o; stats.refused++; return 0; };
const leave = () => { stats.exits++; };
// a module that turns the JS handler into one for the table
const tramp = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array([0,0x61,0x73,0x6d,1,0,0,0, 1,5,1,0x60,1,0x7f,0, 2,7,1,1,0x65,1,0x68,0,0, 3,2,1,0, 7,5,1,1,0x66,0,1, 10,8,1,6,0,0x20,0,0x10,0,0x0b])), { e: { h: handler } });
table.set(TR, tramp.exports.f);
const count = Number(process.argv[3] ?? 2000); let failures = 0;
for (let k = 0; k < count; k++) {
  const prog = program(), { buf, at } = pack(prog);
  const jit = new Jit({ o: A, names }, {}); jit.block = pick(2) ? BLOCK : 0; jit.next = 8; jit.end = 1 << 17; jit.load(buf);
  let inst;
  try { const r = jit.generate(0x5000 + prog.start, 14); const mod = buildModule([r.code], jit.shared());
    inst = new WebAssembly.Instance(new WebAssembly.Module(mod), { e: { m: mem, t: table, b: BLOCK, link: leave, place, dispatch: leave } });
    copies = new Map(jit.fills.map(([to, i]) => [BLOCK + to, at.get(i.at)]));
  } catch (e) { failures++; console.log("GENERATE", k, e.message); continue; }
  try { for (let run = 0; run < 6; run++) {
    ref = new Ref(prog.map); ref.rip = prog.start;
    for (let r = 0; r < 16; r++) ref.r[r] = pick(3) ? rnd() >> BigInt(pick(64)) : [0n, 1n, M64, 1n << 63n, 0x7fffffffn, 0x80000000n, 0xffffffffn, (1n << 63n) - 1n][pick(8)];
    ref.r[14] = LIN; ref.r[15] = LIN + 1500n; ref.r[4] = LIN + 3000n; for (let r = 0; r < 4; r++) ref.x[r] = rnd() | rnd() << 64n; for (let b = 0; b < 4096; b += 8) ref.st(b, 8, rnd());
    ref.f = { c: pick(2), p: pick(2), a: pick(2), z: pick(2), s: pick(2), o: pick(2) }; toMem();
    p(A.icount, 1000n); p(A.lastSync, 1000n); dv.setUint32(A.countdown, 1 + pick(400), true); dv.setUint32(A.asyncEvent, 0, true); dv.setUint8(A.userPl, 1); dv.setUint32(A.alignMask, 0, true); dv.setUint32(A.linkStamp, 7, true); tlb(pick(4));
    const first = prog.list[0]; p(A.rip, RIPBASE + BigInt(first.off + first.len)); p(A.prevRip, RIPBASE + BigInt(first.off));
    inst.exports.f0(0); check("exit", false); stats.instructions += ref.n;
    const over = ref.n - dv.getUint32(A.countdown, true); if (over > 200) throw new Error("ran too long: " + over);
  } } catch (e) {
    // Right if the reference gets there too. It can be behind by a few instructions.
    if (e instanceof Out) try { for (let n = 0; n < 5000; n++) ref.step(); } catch (e) { if (e instanceof Out) { stats.left++; continue; } }
    failures++; if (failures < 12) console.log("FAIL", process.argv[2], k, e.message, "\n  " + prog.list.map(i => `${i.n}@${i.off} ${i.name}${i.mem ? "[m]" : ""} ${i.dst},${i.src}${i.imm !== undefined ? " #" + i.imm : ""}${i.target !== undefined ? " ->" + prog.map.get(i.target).n : ""}`).join("; ").slice(0, 1500)); }
}
console.log(JSON.stringify({ programs: count, failures, ...stats }));
