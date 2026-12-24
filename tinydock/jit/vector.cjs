"use strict";
// Vector instructions: what the integer and moving part of SSE, AVX and AVX2
// does, in terms of WebAssembly SIMD. A 256-bit register is two halves here;
// most instructions do the same in each. Not here: arithmetic with floating
// point (MXCSR, exceptions) and what changes the flags.
//
// describe(name) says what an opcode is, or null:
//   vex       the rest of the register is cleared
//   wide      256 bits; undefined: the instruction tells
//   from, to  "v", "m" or "g" (a general register), for forms with one of them
//   sources   1: b only, 2: a and b
//   make(c, x) leaves the v128 for half x.h, with x.a(h), x.b(h) that push a
//             half of a source, and x.ib, the immediate byte
//   bytes     of the memory operand, when it is not the whole vector
//   aligned   a memory operand has to be aligned, or it faults
//   call      no make: the interpreter's handler does it, without any other state

// ---- opcodes after 0xfd
const V = { load: 0x00, load8: 0x07, load16: 0x08, load32: 0x09, load64: 0x0a, store: 0x0b, const: 0x0c, shuffle: 0x0d, swizzle: 0x0e, splat64: 0x12,
  extract8: 0x16, extract32: 0x1b, extract64: 0x1d, replace64: 0x1e, and: 0x4e, andnot: 0x4f, load32zero: 0x5c, load64zero: 0x5d,
  bitmask8: 0x64, bitmask32: 0xa4, bitmask64: 0xc4, mulLowWide: 0xde };
// a op b, the same in each half
const PAIRS = {
  PXOR: 0x51, XORPS: 0x51, XORPD: 0x51, PAND: 0x4e, ANDPS: 0x4e, ANDPD: 0x4e, POR: 0x50, ORPS: 0x50, ORPD: 0x50,
  PADDB: 0x6e, PADDW: 0x8e, PADDD: 0xae, PADDQ: 0xce, PSUBB: 0x71, PSUBW: 0x91, PSUBD: 0xb1, PSUBQ: 0xd1,
  PADDSB: 0x6f, PADDUSB: 0x70, PADDSW: 0x8f, PADDUSW: 0x90, PSUBSB: 0x72, PSUBUSB: 0x73, PSUBSW: 0x92, PSUBUSW: 0x93,
  PCMPEQB: 0x23, PCMPEQW: 0x2d, PCMPEQD: 0x37, PCMPEQQ: 0xd6, PCMPGTB: 0x27, PCMPGTW: 0x31, PCMPGTD: 0x3b, PCMPGTQ: 0xd9,
  PMINSB: 0x76, PMINUB: 0x77, PMAXSB: 0x78, PMAXUB: 0x79, PMINSW: 0x96, PMINUW: 0x97, PMAXSW: 0x98, PMAXUW: 0x99,
  PMINSD: 0xb6, PMINUD: 0xb7, PMAXSD: 0xb8, PMAXUD: 0xb9, PMULLW: 0x95, PMULLD: 0xb5, PMADDWD: 0xba, PAVGB: 0x7b, PAVGW: 0x9b,
  PACKSSWB: 0x65, PACKUSWB: 0x66, PACKSSDW: 0x85, PACKUSDW: 0x86,
};
const range = (n, f) => Array.from({ length: n }, (_, i) => f(i));
// byte numbers for lanes of n bytes: lanes 0.. are of the first source, then the second
const lanes = (n, list) => list.flatMap(l => range(n, i => l * n + i));
const two = ib => [ib & 3, ib >> 2 & 3, ib >> 4 & 3, ib >> 6 & 3];
// Shuffles of a and b, from the immediate byte and which half it is.
const MIXES = {
  PUNPCKLBW: () => lanes(1, range(8, i => [i, 16 + i]).flat()), PUNPCKHBW: () => lanes(1, range(8, i => [8 + i, 24 + i]).flat()),
  PUNPCKLWD: () => lanes(2, range(4, i => [i, 8 + i]).flat()), PUNPCKHWD: () => lanes(2, range(4, i => [4 + i, 12 + i]).flat()),
  PUNPCKLDQ: () => lanes(4, [0, 4, 1, 5]), PUNPCKHDQ: () => lanes(4, [2, 6, 3, 7]), PUNPCKLQDQ: () => lanes(8, [0, 2]), PUNPCKHQDQ: () => lanes(8, [1, 3]),
};
Object.assign(MIXES, { UNPCKLPS: MIXES.PUNPCKLDQ, UNPCKHPS: MIXES.PUNPCKHDQ, UNPCKLPD: MIXES.PUNPCKLQDQ, UNPCKHPD: MIXES.PUNPCKHQDQ });
const MIXES_IB = {
  SHUFPS: ib => { const [a, b, c, d] = two(ib); return lanes(4, [a, b, 4 + c, 4 + d]); },
  SHUFPD: (ib, h) => lanes(8, [ib >> 2 * h & 1, 2 + (ib >> 2 * h + 1 & 1)]),
  PBLENDW: ib => lanes(2, range(8, i => ib >> i & 1 ? 8 + i : i)),
  BLENDPS: (ib, h) => lanes(4, range(4, i => ib >> 4 * h + i & 1 ? 4 + i : i)),
  BLENDPD: (ib, h) => lanes(8, range(2, i => ib >> 2 * h + i & 1 ? 2 + i : i)),
};
MIXES_IB.PBLENDD = MIXES_IB.BLENDPS;
// Shuffles of b alone.
const ORDERS = {
  PSHUFD: ib => lanes(4, two(ib)), PERMILPS: ib => lanes(4, two(ib)), PERMILPD: (ib, h) => lanes(8, [ib >> 2 * h & 1, ib >> 2 * h + 1 & 1]),
  PSHUFLW: ib => lanes(2, [...two(ib), 4, 5, 6, 7]), PSHUFHW: ib => lanes(2, [0, 1, 2, 3, ...two(ib).map(l => 4 + l)]),
};
const SHIFTS = { PSLLW: [0x8b, 16], PSRAW: [0x8c, 16], PSRLW: [0x8d, 16], PSLLD: [0xab, 32], PSRAD: [0xac, 32], PSRLD: [0xad, 32], PSLLQ: [0xcb, 64], PSRLQ: [0xcd, 64] };
// Handlers that use vector registers only, and cannot fault. The second list has other sizes in memory.
const CALLS = /^(AES(ENC|DEC)(LAST)?|AESIMC|AESKEYGENASSIST|SHA(1|256)\w+|PCLMULQDQ|PMADDUBSW|PMULH(W|UW|RSW)|PMULDQ|PSADBW|PH(ADD|SUB)(D|W|SW)|PSIGN[BWD]|PERMD|PBLENDVB)$/;
const CALLS_REGISTER = /^(PS(LL|RL)[WDQ]|PSRA[WD]|PMOV[SZ]X(BW|BD|BQ|WD|WQ|DQ))$/;

const swizzleMask = Array(16).fill(0x8f);
function describe(name) {
  if (name === "VZEROUPPER") return { upper: true, vex: true };
  let m = /^(?:V(128|256)_)?(V?)([A-Z][A-Z0-9]*)_(\w+)$/.exec(name);
  if (!m) return null;
  let [, wide, vex, op, form] = m;
  const d = { vex: !!vex, wide: wide ? wide === "256" : vex ? undefined : false, from: "v", to: "v", sources: 1 };
  if (form.endsWith("_ZERO_IDIOM")) return PAIRS[op] ? { ...d, zero: true, make: c => c.vconst(0) } : null;
  // ---- moves
  if (/^(MOV(APS|UPS|APD|UPD|DQA|DQU)|LDDQU)$/.test(op) || /^MOVNT(PS|PD|DQ|DQA)$/.test(op)) {
    const store = /^[WM]/.test(form), ok = /^(V(ps|pd|dq)[WM](ps|pd|dq)|[WM](ps|pd|dq)V(ps|pd|dq))$/.test(form);
    return ok ? { ...d, store, aligned: !/U/.test(op), make: (c, x) => x.b(x.h) } : null;
  }
  if (/^(MOVD_VdqEd|MOVQ_VdqEq|MOVQ_VqWq|MOVQ_WqVq|MOVD_EdVd|MOVQ_EqVq|MOVLPS_MqVps|MOVLPD_MqVsd|MOVS[SD]_(Vss|Vsd)(Wss|Wsd)|MOVS[SD]_(Wss|Wsd)(Vss|Vsd))$/.test(`${op}_${form}`)) {
    const bytes = /^MOV(D|SS)$/.test(op) ? 4 : 8, store = /^[WEM]/.test(form), general = /E/.test(form);
    d.vex ||= !!vex;
    const low = (c, x) => { x.b(0); c.vconst(0).shuffle([...range(bytes, i => i), ...range(16 - bytes, i => 16 + i)]); };
    if (/^MOVS/.test(op)) return { ...d, store, bytes, wide: false, sources: vex ? 1 : 2, only: vex ? "m" : undefined, // from a register, the rest stays
      make: (c, x) => { if (x.memory) return x.b(0); x.b(0); x.a(0); c.shuffle([...range(bytes, i => i), ...range(16 - bytes, i => 16 + bytes + i)]); } };
    if (/^MOVL/.test(op)) return { ...d, store, bytes, wide: false, only: "m" };
    if (general) return { ...d, store, bytes, wide: false, from: store ? "v" : "g", to: store ? "g" : "v", make: (c, x) => x.b(0) };
    return { ...d, store, bytes, wide: false, make: (c, x) => x.memory ? x.b(0) : low(c, x) };
  }
  if (/^MOVS[SD]$/.test(op) && /^(VssHpsWss|VsdHpdWsd|WssHpsVss|WsdHpdVsd)$/.test(form)) {
    const bytes = op === "MOVSS" ? 4 : 8;
    return { ...d, wide: false, sources: 2, only: "r", make: (c, x) => { x.b(0); x.a(0); c.shuffle([...range(bytes, i => i), ...range(16 - bytes, i => 16 + bytes + i)]); } };
  }
  if (/^(PMOVMSKB|MOVMSKP[SD])$/.test(op) && /^GdU/.test(form)) return { ...d, to: "g", only: "r", mask: op === "PMOVMSKB" ? [V.bitmask8, 16] : op === "MOVMSKPS" ? [V.bitmask32, 4] : [V.bitmask64, 2] };
  // ---- from two sources
  const binary = vex ? /^V(ps|pd|dq)H(ps|pd|dq)W(ps|pd|dq)(Ib)?$/ : /^V(ps|pd|dq)W(ps|pd|dq)(Ib)?$/, b = binary.exec(form), ib = b?.at(-1);
  const unary = /^V(ps|pd|dq)W(ps|pd|dq)(Ib)?$/.exec(form);
  d.aligned = !vex;
  if (b && CALLS.test(op)) return { ...d, call: true, sources: 2 };
  if (unary && /^(AESIMC|AESKEYGENASSIST)$/.test(op)) return { ...d, call: true };
  if (CALLS_REGISTER.test(op) && !/Ib/.test(form) && !/Pq|Nq|Qq/.test(form)) return { ...d, call: true, only: "r" };
  if (b && !ib) {
    d.sources = 2;
    if (PAIRS[op]) return { ...d, make: (c, x) => { x.a(x.h); x.b(x.h); c.v(PAIRS[op]); } };
    if (MIXES[op]) return { ...d, make: (c, x) => { x.a(x.h); x.b(x.h); c.shuffle(MIXES[op]()); } };
    if (/^(PANDN|ANDNPS|ANDNPD)$/.test(op)) return { ...d, make: (c, x) => { x.b(x.h); x.a(x.h); c.v(V.andnot); } };
    if (op === "PSHUFB") return { ...d, make: (c, x) => { x.a(x.h); x.b(x.h); c.vbytes(swizzleMask).v(V.and).v(V.swizzle); } };
    if (op === "PMULUDQ") return { ...d, make: (c, x) => { for (const s of [x.a, x.b]) { s(x.h); s(x.h); c.shuffle(lanes(4, [0, 2, 0, 2])); } c.v(V.mulLowWide); } };
  }
  if (b && ib) {
    d.sources = 2;
    if (MIXES_IB[op]) return { ...d, make: (c, x) => { x.a(x.h); x.b(x.h); c.shuffle(MIXES_IB[op](x.ib, x.h)); } };
    if (op === "PALIGNR") return { ...d, make: (c, x) => { // b is the low part
      if (x.ib >= 32) c.vconst(0);
      else if (x.ib >= 16) { x.a(x.h); c.vconst(0).shuffle(range(16, i => x.ib - 16 + i)); }
      else { x.b(x.h); x.a(x.h); c.shuffle(range(16, i => x.ib + i)); }
    } };
    if (/^PERM2[IF]128$/.test(op)) return { ...d, make: (c, x) => { const s = x.ib >> 4 * x.h; if (s & 8) c.vconst(0); else (s & 2 ? x.b : x.a)(s & 1); } };
    if (/^INSERT[IF]128$/.test(op)) return { ...d, bytes: 16, make: (c, x) => (x.ib & 1) === x.h ? x.b(0) : x.a(x.h) };
  }
  if (unary && unary[3]) {
    if (ORDERS[op]) return { ...d, make: (c, x) => { x.b(x.h); x.b(x.h); c.shuffle(ORDERS[op](x.ib, x.h)); } };
    if (op === "PERMQ") return { ...d, make: (c, x) => { x.b(0); x.b(1); c.shuffle(lanes(8, x.h ? two(x.ib).slice(2) : two(x.ib).slice(0, 2))); } };
  }
  if (unary && !unary[3] && /^PABS[BWD]$/.test(op)) return { ...d, make: (c, x) => { x.b(x.h); c.v({ B: 0x60, W: 0x80, D: 0xa0 }[op[4]]); } };
  if (/^EXTRACT[IF]128$/.test(op)) return { ...d, wide: true, only: "r", result: false, make: (c, x) => x.b(x.ib & 1) };
  if (/^BROADCAST[IF]128$/.test(op)) return { ...d, bytes: 16, aligned: false, make: (c, x) => x.b(0) };
  if ((m = /^P?BROADCAST(B|W|D|Q|SS|SD)$/.exec(op)) && /^V(dq|ps|pd)[WM](b|w|d|q|ss|sd)$/.test(form)) {
    const bytes = { B: 1, W: 2, D: 4, SS: 4, Q: 8, SD: 8 }[m[1]];
    return { ...d, bytes, splat: true, make: (c, x) => { x.b(0); x.b(0); c.shuffle(lanes(bytes, Array(16 / bytes).fill(0))); } };
  }
  // ---- shifts by an immediate byte
  if (form === "UdqIb") {
    d.sources = 0; d.shift = true;
    if (SHIFTS[op]) return { ...d, make: (c, x) => {
      const [code, bits] = SHIFTS[op], arithmetic = op.startsWith("PSRA");
      if (x.ib >= bits && !arithmetic) { c.vconst(0); return; }
      x.b(x.h); c.i32(Math.min(x.ib, bits - 1)).v(code);
    } };
    if (op === "PSLLDQ") return { ...d, make: (c, x) => { const n = Math.min(x.ib, 16); c.vconst(0); x.b(x.h); c.shuffle(range(16, i => 16 - n + i)); } };
    if (op === "PSRLDQ") return { ...d, make: (c, x) => { const n = Math.min(x.ib, 16); x.b(x.h); c.vconst(0).shuffle(range(16, i => n + i)); } };
  }
  return null;
}
module.exports = { describe, V };
