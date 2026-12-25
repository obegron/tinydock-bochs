// Would an emulator run code or read data that is not mapped there any more?
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/wait.h>
typedef int (*fn)(void);
static char *A = (char *) 0x500000000000, *B = (char *) 0x500000200000;
static long fails, checks;
#define CHECK(got, want, what) do { long g_ = (got), w_ = (want); checks++; if (g_ != w_ && fails++ < 20) printf("FAIL %s: %ld, not %ld (round %d)\n", what, g_, w_, r); } while (0)
static void code(char *at, int value) { at[0] = 0xb8; memcpy(at + 1, &value, 4); at[5] = 0xc3; }        // mov eax, value; ret
static void caller(char *at, char *to) { int d = to - (at + 9); memcpy(at, "\x48\x83\xec\x08\xe8", 5); memcpy(at + 5, &d, 4); memcpy(at + 9, "\x48\x83\xc4\x08\xc3", 5); } // sub rsp,8; call; add rsp,8; ret
static char *map(char *at, int size, int prot, int flags, int fd, long off) { char *p = mmap(at, size, prot, flags | MAP_FIXED, fd, off); if (p != at) { perror("mmap"); exit(2); } return p; }
static int hot(fn f, int n) { int s = 0; for (int i = 0; i < n; i++) s = f(); return s; }
static sigjmp_buf jump; static void segv(int s) { siglongjmp(jump, 1); }
// Data on both sides of code, in other parts of 128 bytes: at + 100, 330, and the number in the code at 180.
static __attribute__((noinline)) void around(char *at, long value) { __asm__ volatile ("mov %1, 100(%0); mov %1, 330(%0); movl %k1, 181(%0)" :: "r" (at), "r" (value) : "memory"); }
static __attribute__((noinline)) long read_first(char *at, long value) { long was; __asm__ volatile ("mov 100(%1), %0; movl %k2, 181(%1); mov %2, 100(%1)" : "=&r" (was) : "r" (at), "r" (value) : "memory"); return was; }
#define RWX (PROT_READ | PROT_WRITE | PROT_EXEC)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
int main(int argc, char **argv) {
  int rounds = argc > 1 ? atoi(argv[1]) : 300, n = argc > 2 ? atoi(argv[2]) : 300;
  signal(SIGSEGV, segv);
  map(B, 4096, RWX, ANON, -1, 0); caller(B, A);
  for (int r = 0; r < rounds; r++) { // new code at the same place, reached by a link from another page
    map(A, 4096, RWX, ANON, -1, 0); code(A, r); CHECK(hot((fn) B, n), r, "remapped");
    code(A, r + 7); CHECK(hot((fn) B, n), r + 7, "rewritten");
    if (r & 1) munmap(A, 4096);
  }
  map(A, 4096, RWX, ANON, -1, 0); code(A + 180, 0); caller(B + 64, A + 180);
  for (int r = 0; r < rounds; r++) { // written together with data around it
    for (int k = 0; k < n; k++) around(A, r + k);
    CHECK(hot((fn) (B + 64), n), r + n - 1, "between data"); CHECK(*(long *) (A + 100) + *(long *) (A + 330), 2L * (r + n - 1), "data around code");
    for (int k = 0; k < n; k++) read_first(A, r + k + 5);
    CHECK(hot((fn) (B + 64), n), r + n + 4, "after a read"); CHECK(read_first(A, 0), r + n + 4, "data read first");
  }
  int fd = memfd_create("code", 0); if (ftruncate(fd, 8 * 4096)) return 2;
  char *w = mmap(0, 8 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  for (int k = 0; k < 8; k++) code(w + k * 4096, 1000 + k);
  for (int r = 0; r < rounds; r++) { // the same pages change places, nothing is written
    map(A, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, (r % 8) * 4096L); CHECK(hot((fn) B, n), 1000 + r % 8, "swapped page");
  }
  for (int r = 0; r < rounds; r++) { // written through another address
    map(A, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0); code(w, r); CHECK(hot((fn) B, n), r, "written elsewhere");
  }
  for (int r = 0; r < rounds; r++) { // an instruction over two pages, of which the second changes
    map(A, 4096, RWX, ANON, -1, 0); map(A + 4096, 4096, RWX, MAP_PRIVATE, fd, (r % 8) * 4096L);
    A[4094] = 0xb8; A[4095] = 0x11; A[4096] = r; A[4097] = 0; A[4098] = 0; A[4099] = 0xc3;
    CHECK(hot((fn) (A + 4094), n), 0x11 | (r & 255) << 8, "over two pages");
  }
  for (int r = 0; r < rounds; r++) { // rights and contents of data
    map(A, 8192, PROT_READ | PROT_WRITE, ANON, -1, 0); A[5] = r | 1; A[4096] = 3;
    mprotect(A, 4096, PROT_READ); int hit = 0; if (! sigsetjmp(jump, 1)) A[5] = 0; else hit = 1; CHECK(hit, 1, "read only");
    mprotect(A, 4096, PROT_READ | PROT_WRITE); A[6] = 9; madvise(A, 8192, MADV_DONTNEED); CHECK(A[5] + A[6] + A[4096], 0, "dropped");
    munmap(A, 8192); hit = 0; if (! sigsetjmp(jump, 1)) *(volatile char *) A; else hit = 1; CHECK(hit, 1, "unmapped");
    map(A, 4096, PROT_READ | PROT_WRITE, ANON, -1, 0); A[0] = 0xc3; hit = 0; if (! sigsetjmp(jump, 1)) ((fn) A)(); else hit = 1; CHECK(hit, 1, "not executable");
  }
  // Processes with different code at one address, that take turns. Each also runs
  // shared code that the one before it has rewritten, and changes its own.
  enum { P = 9 }; int pipes[P][2]; for (int k = 0; k < P; k++) if (pipe(pipes[k])) return 2;
  map(A, 4096, RWX, ANON, -1, 0); code(A, 1); hot((fn) B, n); fflush(stdout);
  char *shared = map(A + 8192, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 4096); 
  int *cell = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  for (int k = 0; k < P; k++) if (! fork()) {
    checks = fails = 0; char c;
    for (int r = 0; r < rounds; r++) {
      if (read(pipes[k][0], &c, 1) != 1) _exit(3);
      if (r) { CHECK(hot((fn) B, n / 10 + 1), k * 100000 + r - 1, "own code after others ran"); CHECK(A[2048], (char) (r - 1 + k * 29), "own data after others ran"); }
      CHECK(hot((fn) shared, n / 10 + 1), *cell, "code another process wrote");
      code(A, k * 100000 + r); A[2048] = r + k * 29; CHECK(hot((fn) B, n / 10 + 1), k * 100000 + r, "own new code");
      if (r % 16 == k) { munmap(A, 4096); map(A, 4096, RWX, ANON, -1, 0); code(A, k * 100000 + r); A[2048] = r + k * 29; }
      code(w + 4096, *cell = r * P + k); 
      if (r % 8 == 3 && k == r % P) { pid_t q = fork(); if (! q) { code(A, -5); _exit(((fn) B)() != -5); } int st; waitpid(q, &st, 0); CHECK(st, 0, "child's copy"); CHECK(((fn) B)(), k * 100000 + r, "own code after a child"); }
      if (write(pipes[(k + 1) % P][1], "x", 1) != 1) _exit(3);
    }
    if (fails) fflush(stdout);
    _exit(fails ? 1 : 0);
  }
  *cell = 1001; if (write(pipes[0][1], "x", 1) != 1) return 2;
  { int r = 0; for (int k = 0; k < P; k++) { int st; wait(&st); CHECK(st, 0, "a process"); } }
  printf("%ld of %ld checks failed\n", fails, checks);
  return fails != 0;
}
