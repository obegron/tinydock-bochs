// All x87 instructions with special and random values, in all roundings and
// precisions. Run it on a real CPU and in the guest, and compare the output:
//   gcc -O2 -static -o x87 x87.c && ./x87 > host.txt
// One line per instruction with a digest; "x87 NAME" prints each case of one.
// The approximations (fsin and so on) are printed to 15 digits, as CPUs differ.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef union { long double v; struct { uint64_t m; uint16_t e; }; uint8_t b[16]; } X;
static uint64_t seed = 88172645463325252ull, digest; static const char *only; static long cases;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
static void mix(uint64_t v) { digest = (digest ^ v) * 0x100000001b3ull; digest ^= digest >> 29; }
#define SPECIAL 24
static X value(int n) {
  static const struct { uint16_t e; uint64_t m; } s[SPECIAL] = {
    {0, 0}, {0x8000, 0}, {0x3fff, 1ull << 63}, {0xbfff, 1ull << 63}, {0x7fff, 1ull << 63}, {0xffff, 1ull << 63},
    {0x7fff, 3ull << 62}, {0xffff, 0xc000000000000123}, {0x7fff, 0x8000000000000001}, {0xffff, 0xa000000000000000},
    {0, 1}, {0x8000, 0x7fffffffffffffff}, {0, 0x4000000000000000}, {0, 1ull << 63}, {1, 1ull << 63}, {0x7ffe, ~0ull}, {0xfffe, ~0ull},
    {0x4004, 0xf000000000000000}, {0x3ffe, 1ull << 63}, {0x4000, 0xc000000000000000}, {0x403e, ~0ull}, {0x3c00, 1ull << 63}, {0x3fff, 0x4000000000000000} /* unsupported */, {0x7fff, 0} };
  X x; memset(&x, 0, sizeof x);
  if (n < SPECIAL) { x.e = s[n].e; x.m = s[n].m; return x; }
  uint64_t r = rnd(); x.m = rnd() | 1ull << 63; if (r & 1) x.m &= ~0ull << (r >> 1 & 63); x.m |= 1ull << 63;
  x.e = (r & 0x80 ? 0x3fff - 40 + (r >> 8) % 80 : r & 0x100 ? 0x3fff - 1100 + (r >> 9) % 2200 : (r >> 9) % 0x7fff) | (r >> 40 & 0x8000); return x;
}
static const uint16_t words[] = { 0x37f, 0x77f, 0xb7f, 0xf7f, 0x27f, 0x07f, 0xe7f, 0x47f };
static uint16_t cw, sw;
#define IN "fninit; fldcw %[c]; "
#define OUT "fnstsw %[s]; "
static void show(const char *name, X a, X b, X r) { printf("%s cw %x: %04x %016llx, %04x %016llx = %04x %016llx sw %04x\n", name, cw, a.e, (unsigned long long) a.m, b.e, (unsigned long long) b.m, r.e, (unsigned long long) r.m, sw); }
static void result(const char *name, X a, X b, X r, unsigned mask) { sw &= mask; cases++; mix(r.m); mix(r.e); mix(sw); if (only) show(name, a, b, r); }
static int start(const char *name) { digest = 0xcbf29ce484222325ull; seed = 88172645463325252ull; cases = 0; return !only || !strcmp(only, name); }
static void done(const char *name) { if (!only) printf("%-10s %6ld %016llx\n", name, cases, (unsigned long long) digest); }
#define EACH2(N) for (int w = 0; w < 8; w++) for (int n = 0; n < SPECIAL * SPECIAL + (N); n++) if (cw = words[w], a = value(n < SPECIAL * SPECIAL ? n / SPECIAL : 99), b = value(n < SPECIAL * SPECIAL ? n % SPECIAL : 99), 1)
#define EACH1(N) for (int w = 0; w < 8; w++) for (int n = 0; n < SPECIAL + (N); n++) if (cw = words[w], a = value(n), 1)
#define ARITH 0x82ff /* C1 and the exceptions; the others are not defined */
#define ALL 0xc7ff /* without TOP */
#define TWO(name, code, mask) if (start(name)) { EACH2(4000) { memset(&r, 0, 16); __asm__ volatile(IN "fldt %[b]; fldt %[a]; " code "; " OUT "fstpt %[r]" : [r] "=m"(r.v), [s] "=m"(sw) : [a] "m"(a.v), [b] "m"(b.v), [c] "m"(cw) : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", "cc"); result(name, a, b, r, mask); } done(name); }
#define ONE(name, code, mask) if (start(name)) { memset(&b, 0, 16); EACH1(6000) { memset(&r, 0, 16); __asm__ volatile(IN "fldt %[a]; " code "; " OUT "fstpt %[r]" : [r] "=m"(r.v), [s] "=m"(sw) : [a] "m"(a.v), [c] "m"(cw) : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", "cc"); result(name, a, b, r, mask); } done(name); }
#define STORE(name, code) if (start(name)) { memset(&b, 0, 16); EACH1(6000) { memset(&r, 0, 16); __asm__ volatile(IN "fldt %[a]; " code " %[r]; " OUT "fninit" : [r] "+m"(r), [s] "=m"(sw) : [a] "m"(a.v), [c] "m"(cw) : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)"); result(name, a, b, r, ARITH); } done(name); }
#define LOAD(name, code) if (start(name)) { memset(&b, 0, 16); EACH1(6000) { memset(&r, 0, 16); __asm__ volatile(IN code " %[a]; " OUT "fstpt %[r]" : [r] "=m"(r.v), [s] "=m"(sw) : [a] "m"(a), [c] "m"(cw) : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)"); result(name, a, b, r, ARITH); } done(name); }
#define MEMORY(name, code) if (start(name)) { EACH2(4000) { memset(&r, 0, 16); __asm__ volatile(IN "fldt %[a]; " code " %[b]; " OUT "fstpt %[r]" : [r] "=m"(r.v), [s] "=m"(sw) : [a] "m"(a.v), [b] "m"(b), [c] "m"(cw) : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)"); result(name, a, b, r, ARITH); } done(name); }
#define FLAGS(name, code) if (start(name)) { EACH2(4000) { unsigned long f; memset(&r, 0, 16); __asm__ volatile(IN "fldt %[b]; fldt %[a]; " code "; pushf; pop %[f]; " OUT "fstpt %[r]" : [r] "=m"(r.v), [s] "=m"(sw), [f] "=r"(f) : [a] "m"(a.v), [b] "m"(b.v), [c] "m"(cw) : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", "cc"); mix(f & 0x45); result(name, a, b, r, ARITH); } done(name); }
#define CMOV(name) if (start(name)) { EACH2(500) for (unsigned long f = 0; f < 8; f++) { unsigned long v = (f & 1) | (f & 2) << 1 | (f & 4) << 4 | 2; memset(&r, 0, 16); __asm__ volatile(IN "fldt %[b]; fldt %[a]; push %[f]; popf; " name " %%st(1), %%st; " OUT "fstpt %[r]" : [r] "=m"(r.v), [s] "=m"(sw) : [a] "m"(a.v), [b] "m"(b.v), [c] "m"(cw), [f] "r"(v) : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", "cc"); result(name, a, b, r, ARITH); } done(name); }
// approximations: ordinary values, to 15 digits
#define NEAR(name, code, set) if (start(name)) { cw = 0x37f; for (int n = 0; n < 4000; n++) { double p = (double) (rnd() >> 11) / (1ull << 53), q = (double) (rnd() >> 11) / (1ull << 53); long double x, y; int sign = rnd() & 1; set; if (sign && name[1] != 'y') x = -x; a.v = x; b.v = y; long double z; __asm__ volatile(IN "fldt %[b]; fldt %[a]; " code "; " OUT "fstpt %[r]" : [r] "=m"(z), [s] "=m"(sw) : [a] "m"(a.v), [b] "m"(b.v), [c] "m"(cw) : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)"); printf("%s %d %.15Lg\n", name, n, z); } }
#define NEARS \
  NEAR("fsin", "fsin", (x = p * 30, y = q)) NEAR("fcos", "fcos", (x = p * 30, y = q)) NEAR("fsincos", "fsincos; faddp", (x = p * 30, y = q)) NEAR("fptan", "fptan; faddp", (x = p, y = q)) \
  NEAR("fpatan", "fpatan", (x = p * 10, y = q * 10 - 5)) NEAR("fyl2x", "fyl2x", (x = p * 1000 + 0.001, y = q * 10 - 5)) NEAR("fyl2xp1", "fyl2xp1", (x = p * 0.29, y = q * 10 - 5)) NEAR("f2xm1", "f2xm1", (x = p, y = q))
int main(int c, char **v)
{
  X a, b, r; only = c > 1 ? v[1] : NULL;
  if (only && !strcmp(only, "near")) { only = NULL; NEARS return 0; }
  TWO("fadd", "fadd %%st(1), %%st", ARITH) TWO("fsub", "fsub %%st(1), %%st", ARITH) TWO("fsubr", "fsubr %%st(1), %%st", ARITH) TWO("fmul", "fmul %%st(1), %%st", ARITH)
  TWO("fdiv", "fdiv %%st(1), %%st", ARITH) TWO("fdivr", "fdivr %%st(1), %%st", ARITH) TWO("faddp", "faddp", ARITH) TWO("fsubp", "fsubp", ARITH) TWO("fdivp", "fdivp", ARITH) TWO("fmulp", "fmulp", ARITH)
  TWO("fprem", "fprem", ALL) TWO("fprem1", "fprem1", ALL) TWO("fscale", "fscale", ARITH) TWO("fxch", "fxch", ARITH) TWO("fld st", "fld %%st(1)", ARITH) TWO("fst st", "fst %%st(1); fxch", ARITH)
  TWO("fcom", "fcom", ALL) TWO("fucom", "fucom", ALL) TWO("fcompp", "fcompp; fnstsw %[s]; fldz; fldcw %[c]", ALL)
  ONE("fsqrt", "fsqrt", ARITH) ONE("frndint", "frndint", ARITH) ONE("fchs", "fchs", ARITH) ONE("fabs", "fabs", ARITH) ONE("fxam", "fxam", ALL) ONE("ftst", "ftst", ALL)
  ONE("fxtract", "fxtract", ARITH) ONE("fxtract e", "fxtract; fxch", ARITH) ONE("constants", "fld1; fldl2t; fldl2e; fldpi; fldlg2; fldln2; fldz; fxch %%st(1); fxch %%st(2); fxch %%st(3)", ARITH)
  STORE("fst m32", "fsts") STORE("fst m64", "fstl") STORE("fstp m80", "fstpt") STORE("fist m16", "fists") STORE("fist m32", "fistl") STORE("fistp m64", "fistpll") STORE("fisttp m16", "fisttps") STORE("fisttp m32", "fisttpl") STORE("fisttp m64", "fisttpll") STORE("fbstp", "fbstp")
  LOAD("fld m32", "flds") LOAD("fld m64", "fldl") LOAD("fld m80", "fldt") LOAD("fild m16", "filds") LOAD("fild m32", "fildl") LOAD("fild m64", "fildll")
  MEMORY("fadd m32", "fadds") MEMORY("fadd m64", "faddl") MEMORY("fsub m64", "fsubl") MEMORY("fsubr m32", "fsubrs") MEMORY("fmul m64", "fmull") MEMORY("fdiv m64", "fdivl") MEMORY("fdivr m32", "fdivrs") MEMORY("fcom m64", "fcoml") MEMORY("fiadd m32", "fiaddl") MEMORY("fisub m16", "fisubs") MEMORY("fidiv m32", "fidivl") MEMORY("fimul m16", "fimuls")
  FLAGS("fcomi", "fcomi %%st(1), %%st") FLAGS("fucomi", "fucomi %%st(1), %%st")
  CMOV("fcmovb") CMOV("fcmove") CMOV("fcmovbe") CMOV("fcmovu") CMOV("fcmovnb") CMOV("fcmovne") CMOV("fcmovnbe") CMOV("fcmovnu")
  return 0;
}
