// Floating point in SSE, AVX, F16C and FMA with special and random values, in
// all roundings, with and without denormals. Compare the output of a real CPU
// with that of the guest: gcc -O2 -static -o simd-float simd-float.c
// One line per instruction with a digest; "simd-float NAME" prints each case.
// RCPPS and RSQRTPS are missing: their approximations differ between CPUs.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef union { uint64_t q[4]; uint32_t d[8]; } Y;
static uint64_t seed, digest; static const char *only;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
static void mix(uint64_t v) { digest = (digest ^ v) * 0x100000001b3ull; digest ^= digest >> 29; }
static uint32_t single(void) {
  static const uint32_t s[] = { 0, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00123, 0x7f800001, 0xffa00000, 1, 0x80000001, 0x007fffff, 0x00800000, 0x80800000, 0x7f7fffff, 0xff7fffff, 0x3f000000, 0xbf000000, 0x3fc00000, 0x40200000, 0x4f000000, 0xcf000000, 0x4effffff, 0x5f000000, 0xdf000000, 0x4b000001, 0x47800000, 0x477fe000, 0x33000000 };
  uint64_t r = rnd(); if (r & 1) return s[(r >> 8) % (sizeof s / 4)];
  if (r & 2) return r >> 32; return (r >> 32 & 0x807fffff) | (127 - 12 + (r >> 8) % 24) << 23;
}
static uint64_t dbl(void) {
  static const uint64_t s[] = { 0, 1ull << 63, 0x3ff0000000000000, 0xbff0000000000000, 0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000, 0xfff8000000000123, 0x7ff0000000000001, 0xfff4000000000000, 1, 0x8000000000000001, 0x000fffffffffffff, 0x0010000000000000, 0x7fefffffffffffff, 0xffefffffffffffff, 0x3fe0000000000000, 0xbfe0000000000000, 0x3ff8000000000000, 0x4004000000000000, 0x41e0000000000000, 0xc1e0000000000000, 0x41dfffffffc00000, 0x43e0000000000000, 0xc3e0000000000000, 0x43dfffffffffffff, 0x4330000000000001, 0x47efffffe0000000, 0x47effffff0000000, 0x36a0000000000000, 0x3690000000000000 };
  uint64_t r = rnd(); if (r & 1) return s[(r >> 8) % (sizeof s / 8)];
  if (r & 2) return rnd(); return (rnd() & 0x800fffffffffffff) | (uint64_t) (1023 - 12 + (r >> 8) % 24) << 52;
}
static Y value(int kind) { Y y; for (int i = 0; i < 4; i++) if (kind == 's') y.q[i] = single() | (uint64_t) single() << 32; else if (kind == 'd') y.q[i] = dbl(); else y.q[i] = rnd() >> (rnd() & 1 ? rnd() % 60 : 0); return y; }
static const uint32_t modes[] = { 0x1f80, 0x3f80, 0x5f80, 0x7f80, 0x9fc0, 0x1fc0, 0x9f80 };
static Y a, b, c, r; static uint32_t csr;
static void result(const char *name, uint32_t mode) {
  for (int i = 0; i < 4; i++) mix(r.q[i]); mix(csr);
  if (only) { printf("%s mxcsr %x:", name, mode); for (int k = 0; k < 4; k++) { Y *y = k == 0 ? &a : k == 1 ? &b : k == 2 ? &c : &r; printf(k == 3 ? " = " : ","); for (int i = 3; i >= 0; i--) printf("%016llx%s", (unsigned long long) y->q[i], i ? "_" : ""); } printf(" flags %x\n", csr & 0x3f); }
}
// a in ymm0, b in ymm1, c in ymm2; the result comes from ymm0
#define T(kind, code) if (!only || !strcmp(only, code)) { digest = 0xcbf29ce484222325ull; seed = 88172645463325252ull; \
  for (int m = 0; m < 7; m++) for (int n = 0; n < 3000; n++) { a = value(kind); b = value(kind); c = value(kind); csr = modes[m]; \
    __asm__ volatile("ldmxcsr %[s]; vmovups %[a], %%ymm0; vmovups %[b], %%ymm1; vmovups %[c], %%ymm2; " code "; vmovups %%ymm0, %[r]; stmxcsr %[s]" \
      : [r] "=m"(r), [s] "+m"(csr) : [a] "m"(a), [b] "m"(b), [c] "m"(c) : "ymm0", "ymm1", "ymm2", "rax", "cc", "mm0", "st"); result(code, modes[m]); } \
  if (!only) printf("%016llx %s\n", (unsigned long long) digest, code); }
#define P(op) T('s', op "ps %%xmm1, %%xmm0") T('d', op "pd %%xmm1, %%xmm0")
#define A(op) P(op) T('s', op "ss %%xmm1, %%xmm0") T('d', op "sd %%xmm1, %%xmm0") T('s', "v" op "ps %%ymm1, %%ymm0, %%ymm0") T('d', "v" op "pd %%ymm1, %%ymm0, %%ymm0") T('s', "v" op "ss %[c], %%xmm1, %%xmm0") T('d', "v" op "sd %[c], %%xmm1, %%xmm0")
#define C(n) T('s', "cmpps $" #n ", %%xmm1, %%xmm0") T('d', "cmppd $" #n ", %%xmm1, %%xmm0") T('s', "cmpss $" #n ", %%xmm1, %%xmm0") T('d', "cmpsd $" #n ", %%xmm1, %%xmm0")
#define V(n) T('s', "vcmpps $" #n ", %%ymm1, %%ymm0, %%ymm0") T('d', "vcmppd $" #n ", %%ymm1, %%ymm0, %%ymm0") T('d', "vcmpsd $" #n ", %%xmm1, %%xmm0, %%xmm0") T('s', "vcmpss $" #n ", %%xmm1, %%xmm0, %%xmm0")
#define R(n) T('s', "roundps $" #n ", %%xmm1, %%xmm0") T('d', "roundpd $" #n ", %%xmm1, %%xmm0") T('s', "roundss $" #n ", %%xmm1, %%xmm0") T('d', "roundsd $" #n ", %%xmm1, %%xmm0") T('s', "vroundps $" #n ", %%ymm1, %%ymm0") T('d', "vroundpd $" #n ", %%ymm1, %%ymm0")
#define G(kind, code) T(kind, code " %%xmm1, %%eax; vmovd %%eax, %%xmm0") T(kind, code " %%xmm1, %%rax; vmovq %%rax, %%xmm0")
#define L(kind, code) T(kind, code " %%xmm1, %%xmm0; pushf; pop %%rax; and $0x8d5, %%eax; vmovd %%eax, %%xmm0")
#define F(op) T('s', op "ps %%ymm2, %%ymm1, %%ymm0") T('d', op "pd %%ymm2, %%ymm1, %%ymm0") T('d', op "pd %%xmm2, %%xmm1, %%xmm0")
#define S(op) F(op) T('s', op "ss %%xmm2, %%xmm1, %%xmm0") T('d', op "sd %%xmm2, %%xmm1, %%xmm0") T('d', op "sd %[c], %%xmm1, %%xmm0")
int main(int n, char **v)
{
  only = n > 1 ? v[1] : NULL;
  A("add") A("sub") A("mul") A("div") A("min") A("max") P("and") P("andn") P("or") P("xor") P("hadd") P("hsub") P("addsub") P("unpckl") P("unpckh") P("sqrt")
  T('s', "sqrtss %%xmm1, %%xmm0") T('d', "sqrtsd %%xmm1, %%xmm0") T('s', "vsqrtps %%ymm1, %%ymm0") T('d', "vsqrtpd %%ymm1, %%ymm0")
  T('s', "vhaddps %%ymm1, %%ymm0, %%ymm0") T('d', "vhaddpd %%ymm1, %%ymm0, %%ymm0") T('s', "vaddsubps %%ymm1, %%ymm0, %%ymm0") T('d', "vhsubpd %%ymm1, %%ymm0, %%ymm0")
  C(0) C(1) C(2) C(3) C(4) C(5) C(6) C(7)
  V(8) V(9) V(10) V(11) V(12) V(13) V(14) V(15) V(16) V(17) V(18) V(19) V(20) V(21) V(22) V(23) V(24) V(25) V(26) V(27) V(28) V(29) V(30) V(31)
  R(0) R(1) R(2) R(3) R(4) R(8) R(9) R(10) R(11) R(12)
  T('s', "dpps $0xff, %%xmm1, %%xmm0") T('s', "dpps $0x75, %%xmm1, %%xmm0") T('d', "dppd $0x33, %%xmm1, %%xmm0") T('d', "dppd $0x12, %%xmm1, %%xmm0") T('s', "vdpps $0xf1, %%ymm1, %%ymm0, %%ymm0")
  L('s', "ucomiss") L('d', "ucomisd") L('s', "comiss") L('d', "comisd") L('s', "vucomiss") L('d', "vcomisd")
  G('s', "cvtss2si") G('d', "cvtsd2si") G('s', "cvttss2si") G('d', "cvttsd2si") G('s', "vcvtss2si") G('d', "vcvttsd2si")
  T('i', "movd %%xmm1, %%eax; cvtsi2ss %%eax, %%xmm0") T('i', "movd %%xmm1, %%eax; cvtsi2sd %%eax, %%xmm0") T('i', "movq %%xmm1, %%rax; cvtsi2ssq %%rax, %%xmm0") T('i', "movq %%xmm1, %%rax; cvtsi2sdq %%rax, %%xmm0") T('i', "movq %%xmm1, %%rax; vcvtsi2sdq %%rax, %%xmm2, %%xmm0") T('i', "cvtsi2sdl %[b], %%xmm0") T('i', "cvtsi2ssq %[b], %%xmm0")
  T('s', "cvtss2sd %%xmm1, %%xmm0") T('d', "cvtsd2ss %%xmm1, %%xmm0") T('s', "cvtps2pd %%xmm1, %%xmm0") T('d', "cvtpd2ps %%xmm1, %%xmm0") T('i', "cvtdq2ps %%xmm1, %%xmm0") T('i', "cvtdq2pd %%xmm1, %%xmm0") T('s', "cvtps2dq %%xmm1, %%xmm0") T('s', "cvttps2dq %%xmm1, %%xmm0") T('d', "cvtpd2dq %%xmm1, %%xmm0") T('d', "cvttpd2dq %%xmm1, %%xmm0")
  T('s', "vcvtps2pd %%xmm1, %%ymm0") T('d', "vcvtpd2psy %%ymm1, %%xmm0") T('i', "vcvtdq2ps %%ymm1, %%ymm0") T('i', "vcvtdq2pd %%xmm1, %%ymm0") T('s', "vcvtps2dq %%ymm1, %%ymm0") T('s', "vcvttps2dq %%ymm1, %%ymm0") T('d', "vcvtpd2dqy %%ymm1, %%xmm0") T('d', "vcvttpd2dqy %%ymm1, %%xmm0")
  T('s', "cvtps2pi %%xmm1, %%mm0; movq2dq %%mm0, %%xmm0; emms") T('d', "cvtpd2pi %%xmm1, %%mm0; movq2dq %%mm0, %%xmm0; emms") T('i', "movdq2q %%xmm1, %%mm0; cvtpi2ps %%mm0, %%xmm0; emms") T('i', "movdq2q %%xmm1, %%mm0; cvtpi2pd %%mm0, %%xmm0; emms")
  T('i', "vcvtph2ps %%xmm1, %%ymm0") T('i', "vcvtph2ps %%xmm1, %%xmm0") T('s', "vcvtps2ph $0, %%ymm1, %%xmm0") T('s', "vcvtps2ph $1, %%ymm1, %%xmm0") T('s', "vcvtps2ph $2, %%xmm1, %%xmm0") T('s', "vcvtps2ph $3, %%ymm1, %%xmm0") T('s', "vcvtps2ph $4, %%ymm1, %%xmm0")
  S("vfmadd132") S("vfmadd213") S("vfmadd231") S("vfmsub132") S("vfmsub213") S("vfmsub231") S("vfnmadd132") S("vfnmadd213") S("vfnmadd231") S("vfnmsub132") S("vfnmsub213") S("vfnmsub231")
  F("vfmaddsub132") F("vfmaddsub213") F("vfmaddsub231") F("vfmsubadd132") F("vfmsubadd213") F("vfmsubadd231")
  return 0;
}
