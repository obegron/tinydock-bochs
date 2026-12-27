// Faults in the middle of hot code, and unusual calls and returns. The output of
// a real CPU and of the guest must be the same:
//   gcc -O2 -static -o faults faults.c && ./faults
// A handler records all registers and the flags at each fault, repairs what was
// wrong and goes on, so each instruction must have done nothing before its fault.
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
static uint64_t digest, faults, seed = 88172645463325252ull; static uint8_t *area, *code; static int cure;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
static void mix(uint64_t v) { digest = (digest ^ v) * 0x100000001b3ull; digest ^= digest >> 29; }
static uint64_t code_base;
static void on_fault(int sig, siginfo_t *info, void *context) {
  ucontext_t *u = context; greg_t *g = u->uc_mcontext.gregs; faults++;
  if (cure == 3) { // a page of code
    mix(g[REG_RIP] - code_base); mix((uint64_t) info->si_addr - code_base); mix(g[REG_ERR]); mix(g[REG_RDI]); mix(sig);
    mprotect(code, 12288, PROT_READ | PROT_WRITE | PROT_EXEC); return;
  }
  if (cure == 4) { // a jump to nowhere: go back to the caller, whose address is still the last on the stack
    mix(g[REG_RIP] - code_base); mix(g[REG_RAX]); mix(g[REG_RSP] & 15); mix(g[REG_EFL] & 0x8d5); mix((uint64_t) info->si_addr); mix(g[REG_ERR]); mix(sig);
    g[REG_RIP] = *(uint64_t *) g[REG_RSP]; g[REG_RSP] += 8; return;
  }
  // RAX to R15 as the instructions left them. RSP, RDI and RSI hold addresses.
  static const int regs[] = { REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
  for (unsigned n = 0; n < 12; n++) mix(g[regs[n]]);
  mix(g[REG_RSI] - (uint64_t) area); mix(g[REG_EFL] & 0x8d5); mix(g[REG_RIP] - code_base); mix(sig);
  mix(sig == SIGSEGV && info->si_addr ? (uint64_t) info->si_addr - (uint64_t) area : 0); mix(g[REG_ERR]);
  if (u->uc_mcontext.fpregs) for (int n = 0; n < 4; n++) for (int k = 0; k < 4; k++) mix(u->uc_mcontext.fpregs->_xmm[n].element[k]);
  if (cure == 0) mprotect(area + 4096, 4096, PROT_READ | PROT_WRITE);      // the page
  else if (cure == 1) g[REG_RSI] = (uint64_t) area + 256;                  // the address
  else g[REG_RSI] &= ~31ull;                                               // its alignment
}
// Before the access: registers are changed and flags are pending. After it: used.
#define WORK "add %%rcx, %%rax; lea 7(%%rax,%%rbx,2), %%rbx; xor %%rax, %%r8; imul $29, %%r8, %%r9; inc %%r10; mov %%ebx, %%r11d; paddq %%xmm1, %%xmm0; pxor %%xmm0, %%xmm2; sub %%rdx, %%r12; "
#define FAULT(name, instruction, how, address) { digest = 0xcbf29ce484222325ull; faults = 0; seed = 88172645463325252ull; cure = how; mprotect(area + 4096, 4096, PROT_READ | PROT_WRITE); code_base = (uint64_t) &&end_##name; \
  for (int n = 0; n < 6000; n++) { uint64_t a = rnd(), b = rnd(), c = n, d = 3, r8 = 5, r9 = 6, r10 = 7, r11 = 8, r12 = rnd(), f; int bad = n > 200 && n % 23 == 0; \
    if (cure == 0 && bad) mprotect(area + 4096, 4096, n % 2 ? PROT_NONE : PROT_READ); \
    uint8_t *p = bad || cure == 0 ? (uint8_t *) (address) : area + 4096 + 32 * (n % 100); uint64_t x[2] = { a, b }; \
    __asm__ volatile("mov %[r8], %%r8; mov %[r9], %%r9; mov %[r10], %%r10; mov %[r11], %%r11; mov %[r12], %%r12; xor %%r13d, %%r13d; xor %%r14d, %%r14d; xor %%r15d, %%r15d; movdqu %[x], %%xmm0; movdqu %[x], %%xmm1; movdqa %%xmm0, %%xmm2; pxor %%xmm3, %%xmm3; " \
      WORK instruction "; pushfq; pop %[f]; " WORK "paddq %%xmm3, %%xmm2; add %%r13, %%r12; xor %%r14, %%r12; mov %%r8, %[r8]; mov %%r9, %[r9]; mov %%r10, %[r10]; mov %%r11, %[r11]; mov %%r12, %[r12]; movdqu %%xmm2, %[x]" \
      : "+a"(a), "+b"(b), "+c"(c), "+d"(d), "+S"(p), [f] "=&D"(f), [r8] "+m"(r8), [r9] "+m"(r9), [r10] "+m"(r10), [r11] "+m"(r11), [r12] "+m"(r12), [x] "+m"(x) : : "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "xmm0", "xmm1", "xmm2", "xmm3", "memory", "cc"); \
    mix(a); mix(b); mix(c); mix(d); mix(r8); mix(r9); mix(r10); mix(r11); mix(r12); mix(f & 0x8d5); mix(x[0]); mix(x[1]); } \
  end_##name: for (int n = 0; n < 12288; n += 8) mix(*(uint64_t *) (area + n)); printf("%-18s %5lu faults %016lx\n", #name, faults, digest); fflush(stdout); }
#define PAGE area + 4096 + 32 * (n % 100)
#define CROSS area + 4096 - 1 - n % 7 /* begins in the page before */
#define NEAR area + 4096 - 4 - 4 * (n % 30) /* the first is in the page before, others are not */
#define ODD (uint8_t *) (0x8000000000000000ull | (uint64_t) area) /* not canonical */
#define LOW area + 4096 + 32 * (n % 100) + 1 + n % 15
#define SEVERAL(way, how, address) /* one check for several accesses */ \
  FAULT(load_store_##way, "mov (%%rsi), %%rdx; mov %%rbx, 8(%%rsi)", how, address) FAULT(loads_store_##way, "mov 8(%%rsi), %%rdx; add 16(%%rsi), %%rdx; add %%rdx, 1(%%rsi)", how, address) FAULT(stores_##way, "mov %%rbx, (%%rsi); mov %%edx, 12(%%rsi); movb $7, 5(%%rsi)", how, address) \
  FAULT(moved_##way, "mov (%%rsi), %%rdx; add $16, %%rsi; add (%%rsi), %%rdx; sub $8, %%rsi; mov %%rdx, (%%rsi); sub $8, %%rsi", how, address) FAULT(wide_##way, "mov 100(%%rsi), %%rdx; movdqu 40(%%rsi), %%xmm3; mov %%rdx, 60(%%rsi)", how, address) \
  FAULT(branch_##way, "mov (%%rsi), %%rdx; test $1, %%dl; jz 1f; mov %%rbx, 16(%%rsi); jmp 2f; 1: add 24(%%rsi), %%rdx; 2: add 8(%%rsi), %%rdx", how, address)
#define EACH(way, how, address) \
  FAULT(load8_##way, "mov (%%rsi), %%rdx", how, address) FAULT(load4_##way, "mov 0x4(%%rsi), %%edx", how, address) FAULT(load1_##way, "movzbl 0x3(%%rsi), %%edx", how, address) FAULT(store8_##way, "mov %%rbx, (%%rsi)", how, address) FAULT(store2_##way, "mov %%bx, 0x2(%%rsi)", how, address) \
  FAULT(add_##way, "add %%rbx, (%%rsi)", how, address) FAULT(cmp_##way, "cmp %%rbx, (%%rsi)", how, address) FAULT(adc_##way, "adc (%%rsi), %%rdx", how, address) FAULT(inc_##way, "incl (%%rsi)", how, address) FAULT(cmpxchg_##way, "lock cmpxchg %%rbx, (%%rsi)", how, address) FAULT(xadd_##way, "lock xadd %%rbx, (%%rsi)", how, address) FAULT(xchg_##way, "xchg %%rbx, (%%rsi)", how, address) \
  FAULT(setc_##way, "setc (%%rsi)", how, address) FAULT(cmov_##way, "cmovs (%%rsi), %%rdx", how, address) FAULT(shift_##way, "shll $3, (%%rsi); setc %%dl; sets %%dh; cmovz %%r8, %%rdx; cmp $1, %%rdx" /* AF is undefined */, how, address) FAULT(movdqu_##way, "movdqu (%%rsi), %%xmm3", how, address) FAULT(storedqu_##way, "movdqu %%xmm0, (%%rsi)", how, address) FAULT(paddd_##way, "vpaddd (%%rsi), %%xmm0, %%xmm3", how, address) FAULT(pushm_##way, "push (%%rsi); pop %%rdx", how, address) FAULT(mul_##way, "mulx (%%rsi), %%r13, %%r14", how, address)

// ---- calls and returns
static uint64_t __attribute__((noinline)) deep(uint64_t n, uint64_t x) { if (!n) return x; x = deep(n - 1, x * 31 + n) ^ n; return x + (x >> 7); }
static uint64_t __attribute__((noinline)) twice(uint64_t n, uint64_t x) { return n < 2 ? x + n : twice(n - 1, x + 1) * 3 + twice(n - 2, x + 2); }
static jmp_buf back; static uint64_t __attribute__((noinline)) far(int n, uint64_t x) { if (!n) longjmp(back, (int) (x & 0xffff) | 1); return far(n - 1, x * 7 + 1) + 1; }
static uint64_t (*volatile table[4])(uint64_t, uint64_t); static uint64_t __attribute__((noinline)) f0(uint64_t a, uint64_t b) { return a * b + 1; } static uint64_t __attribute__((noinline)) f1(uint64_t a, uint64_t b) { return a ^ (b << 3); } static uint64_t __attribute__((noinline)) f2(uint64_t a, uint64_t b) { return deep(a & 3, b); } static uint64_t __attribute__((noinline)) f3(uint64_t a, uint64_t b) { return a - b; }
static ucontext_t main_context, other[3]; static char stacks[3][65536]; static uint64_t shared_value;
static void __attribute__((noinline)) change(int from) { swapcontext(&other[from], from == 2 ? &main_context : &other[from + 1]); }
static void coroutine(int n) { for (;;) { shared_value = shared_value * 5 + n; deep(n + 2, 1); change(n); shared_value ^= deep(3, n); } }
static volatile int signals; static void on_signal(int s) { signals++; mix(0); }
static uint64_t __attribute__((noinline)) odd_returns(uint64_t x) {
  uint64_t r; __asm__ volatile( // to an address from the stack, past the caller's code, with an operand, and out of two calls at once
    "lea 1f(%%rip), %%rcx; push %%rcx; ret; ud2; 1: add $3, %%rax; call 2f; add $100, %%rax; jmp 3f; 2: addq $4, (%%rsp); ret; ud2; 3: call 4f; jmp 6f; 4: call 5f; ud2; 5: add $8, %%rsp; add $9, %%rax; ret; 6: push %%rcx; call 7f; jmp 8f; 7: inc %%rax; ret $8; 8: lea 9f(%%rip), %%rcx; call *%%rcx; add $5, %%rax; jmp 10f; 9: xor $0x55, %%rax; ret; 10:"
    : "=a"(r) : "0"(x) : "rcx", "cc", "memory"); return r; }
// Code that is missing when the CPU gets there: by a call, by running on from the
// page before, and in the middle of an instruction that crosses the pages.
static void __attribute__((noinline)) fetches(void)
{
  static const uint8_t wide[] = { 0x48, 0xb8, 1, 2, 3, 4, 5, 6, 7, 8, 0x48, 0x01, 0xf8, 0xc3 }; // mov $..., %rax; add %rdi, %rax; ret
  static const int starts[] = { 4096, 4096 - 3, 4096 - 10, 4096 - 40, 4096 + 100, 64 };
  code = mmap(0, 12288, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  cure = 3; code_base = (uint64_t) code;
  for (int s = 0; s < 6; s++) {
    memset(code, 0x90, 12288); memcpy(code + starts[s] + (s == 3 ? 40 : 0), wide, sizeof wide);
    uint64_t (*volatile call)(uint64_t) = (uint64_t (*)(uint64_t)) (code + starts[s]);
    for (int n = 0; n < 4000; n++) {
      if (n % 5 == 0) mprotect(code + (n % 3 && starts[s] + 14 > 4096 ? 4096 : 0), 4096, n % 2 ? PROT_NONE : PROT_READ);
      mix(call(n));
    }
  }
  mix(faults); munmap(code, 12288);
}
// Direct jumps and calls from the last page of the address space to behind its end,
// where addresses are not canonical: the jump itself faults, and changes nothing.
static uint64_t nested(uint64_t n, uint64_t (*f)(uint64_t), uint64_t x); static uint64_t (*volatile nest)(uint64_t, uint64_t (*)(uint64_t), uint64_t) = nested;
static uint64_t __attribute__((noinline)) nested(uint64_t n, uint64_t (*f)(uint64_t), uint64_t x) { return n ? nest(n - 1, f, x + 1) * 3 + n : f(x) + 1; }
static void __attribute__((noinline)) beyond(void)
{
  static const uint8_t jumps[][24] = { // lea 5(%rdi), %rax; test $7, %dil; then the jump, and ret
    { 0x48, 0x8d, 0x47, 5, 0x40, 0xf6, 0xc7, 7, 0xe9, 0, 0x20, 0, 0, 0xc3 },         // jmp
    { 0x48, 0x8d, 0x47, 5, 0x40, 0xf6, 0xc7, 7, 0xe8, 0, 0x20, 0, 0, 0xc3 },         // call
    { 0x48, 0x8d, 0x47, 5, 0x40, 0xf6, 0xc7, 7, 0x0f, 0x84, 0, 0x20, 0, 0, 0xc3 },   // jz: one time in eight
    { 0x48, 0x8d, 0x47, 5, 0x40, 0xf6, 0xc7, 7, 0x74, 1, 0xc3, 0xe8, 0, 0, 0, 0x7f, 0xc3 } }; // the same with a call far away
  code = mmap((void *) 0x7fffffffe000, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (code != (void *) 0x7fffffffe000) { printf("beyond: no page there\n"); return; }
  cure = 4; code_base = (uint64_t) code; uint64_t before = faults;
  for (int j = 0; j < 4; j++) {
    memcpy(code + 256 * j, jumps[j], sizeof jumps[j]); uint64_t (*volatile call)(uint64_t) = (uint64_t (*)(uint64_t)) (code + 256 * j);
    for (int n = 0; n < 6000; n++) mix(call(n));
  }
  // The same call inside of up to 40 others. The code behind it must have run once to be translated with it.
  memcpy(code + 2048, jumps[1], sizeof jumps[1]);
  uint64_t (*volatile call)(uint64_t) = (uint64_t (*)(uint64_t)) (code + 2048), (*volatile behind)(uint64_t) = (uint64_t (*)(uint64_t)) (code + 2048 + 13);
  for (int n = 0; n < 20000; n++) { behind(n); mix(nest(n % 41, call, n)); }
  mix(faults - before); munmap(code, 4096);
}
#define DONE(name) printf("%-18s %016lx\n", name, digest); fflush(stdout); digest = 0xcbf29ce484222325ull;
int main(void)
{
  static char stack[65536]; stack_t alternate = { .ss_sp = stack, .ss_size = sizeof stack }; sigaltstack(&alternate, 0);
  struct sigaction a = { .sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK }; sigaction(SIGSEGV, &a, 0); sigaction(SIGBUS, &a, 0);
  area = mmap(0, 12288, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); for (int n = 0; n < 12288; n++) area[n] = n * 7 + (n >> 8);
  EACH(page, 0, PAGE) EACH(cross, 0, CROSS) EACH(canonical, 1, ODD)
  SEVERAL(page, 0, PAGE) SEVERAL(cross, 0, CROSS) SEVERAL(near, 0, NEAR) SEVERAL(canonical, 1, ODD)
  FAULT(movdqa, "movdqa (%%rsi), %%xmm3", 2, LOW) FAULT(storedqa, "movdqa %%xmm0, (%%rsi)", 2, LOW) FAULT(pxor, "pxor (%%rsi), %%xmm3", 2, LOW)
  digest = 0xcbf29ce484222325ull; fetches(); DONE("fetches") beyond(); DONE("beyond")
  for (int n = 0; n < 3000; n++) mix(deep(n % 90, n)); DONE("deep") for (int n = 0; n < 200; n++) mix(twice(n % 14, n)); DONE("twice")
  for (volatile int n = 0; n < 3000; n++) { int v = setjmp(back); if (v) mix(v); else mix(far(n % 50, n)); } DONE("longjmp")
  table[0] = f0; table[1] = f1; table[2] = f2; table[3] = f3; uint64_t x = 1; for (int n = 0; n < 60000; n++) x = table[(x >> 5 ^ n) & 3](x, n) + 1; mix(x); DONE("indirect")
  for (int n = 0; n < 5000; n++) mix(odd_returns(n)); DONE("returns")
  for (int n = 0; n < 3; n++) { getcontext(&other[n]); other[n].uc_stack.ss_sp = stacks[n]; other[n].uc_stack.ss_size = sizeof stacks[n]; other[n].uc_link = 0; makecontext(&other[n], (void (*)(void)) coroutine, 1, n); }
  for (int n = 0; n < 1000; n++) { swapcontext(&main_context, &other[0]); mix(shared_value); } DONE("stacks")
  signal(SIGUSR1, on_signal); for (int n = 0; n < 1500; n++) { x = deep(n % 40, x); if (n % 3 == 0) raise(SIGUSR1); mix(x); } mix(signals); DONE("signals")
  return 0;
}
