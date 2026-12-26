// Guest side of tools/cpu-correctness.mjs: instruction results the emulator
// has gotten wrong before, checked against the architectural definition.
//
//   gcc -O2 -static -mavx2 -maes -mpclmul -mno-red-zone -o out/cpucheck tools/cpucheck.c
//
// Prints one line per failure and a summary; exits 1 on any failure.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include <immintrin.h>

static unsigned failures, checks;

static void expect(const char *what, uint64_t count, uint64_t got, uint64_t want) {
    checks++;
    if (got == want) return;
    failures++;
    printf("FAIL %s count=%llu got=%016llx want=%016llx\n", what,
           (unsigned long long)count, (unsigned long long)got, (unsigned long long)want);
}

// ---- packed shifts: counts >= element width give 0 (logical) or the sign (arithmetic)
static uint64_t ref_srl(uint64_t v, uint64_t c, int bits) {
    uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
    return c >= (uint64_t)bits ? 0 : (v & mask) >> c;
}
static uint64_t ref_sll(uint64_t v, uint64_t c, int bits) {
    uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
    return c >= (uint64_t)bits ? 0 : (v << c) & mask;
}
static uint64_t ref_sra(uint64_t v, uint64_t c, int bits) {
    int64_t s = bits == 64 ? (int64_t)v : bits == 32 ? (int32_t)v : (int16_t)v;
    uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
    if (c >= (uint64_t)bits) c = bits - 1;
    return (uint64_t)(s >> c) & mask;
}

#define REG_SHIFT(name, insn, bits, ref)                                          \
    static void name(uint64_t v, uint64_t c) {                                    \
        __m128i x = _mm_set1_epi64x((long long)v), n = _mm_set_epi64x(0, (long long)c); \
        __asm__(insn " %1, %0" : "+x"(x) : "x"(n));                               \
        uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;                  \
        expect(insn " xmm,xmm", c, (uint64_t)_mm_cvtsi128_si64(x) & mask, ref(v, c, bits)); \
    }
REG_SHIFT(t_psrlq, "psrlq", 64, ref_srl)
REG_SHIFT(t_psllq, "psllq", 64, ref_sll)
REG_SHIFT(t_psrld, "psrld", 32, ref_srl)
REG_SHIFT(t_pslld, "pslld", 32, ref_sll)
REG_SHIFT(t_psrad, "psrad", 32, ref_sra)
REG_SHIFT(t_psrlw, "psrlw", 16, ref_srl)
REG_SHIFT(t_psraw, "psraw", 16, ref_sra)

#define IMM_SHIFT(insn, bits, ref, imm)                                           \
    do {                                                                          \
        __m128i x = _mm_set1_epi64x((long long)v);                                \
        __asm__(insn " $" #imm ", %0" : "+x"(x));                                 \
        uint64_t mask = bits == 64 ? ~0ull : (1ull << bits) - 1;                  \
        expect(insn " imm", imm, (uint64_t)_mm_cvtsi128_si64(x) & mask, ref(v, imm, bits)); \
    } while (0)

static void imm_shifts(uint64_t v) {
    IMM_SHIFT("psrlq", 64, ref_srl, 63); IMM_SHIFT("psrlq", 64, ref_srl, 64);
    IMM_SHIFT("psrlq", 64, ref_srl, 65); IMM_SHIFT("psrlq", 64, ref_srl, 255);
    IMM_SHIFT("psllq", 64, ref_sll, 64); IMM_SHIFT("psllq", 64, ref_sll, 65);
    IMM_SHIFT("psrld", 32, ref_srl, 32); IMM_SHIFT("psrlw", 16, ref_srl, 16);
}

static void avx2_shifts(uint64_t v, uint64_t c) {
    // VEX forms: vpsrlq ymm, ymm, xmm and per-element vpsrlvq / vpsllvq.
    __m256i x = _mm256_set1_epi64x((long long)v);
    __m128i n = _mm_set_epi64x(0, (long long)c);
    __m256i r;
    __asm__("vpsrlq %2, %1, %0" : "=x"(r) : "x"(x), "x"(n));
    expect("vpsrlq ymm,xmm", c, (uint64_t)_mm256_extract_epi64(r, 3), ref_srl(v, c, 64));
    __m256i cv = _mm256_set1_epi64x((long long)c);
    __asm__("vpsrlvq %2, %1, %0" : "=x"(r) : "x"(x), "x"(cv));
    expect("vpsrlvq", c, (uint64_t)_mm256_extract_epi64(r, 2), ref_srl(v, c, 64));
    __asm__("vpsllvq %2, %1, %0" : "=x"(r) : "x"(x), "x"(cv));
    expect("vpsllvq", c, (uint64_t)_mm256_extract_epi64(r, 1), ref_sll(v, c, 64));
}

// ---- REP MOVS with overlapping buffers: each iteration reads one whole
// element, then writes it (Intel SDM), so a forward copy with the
// destination just after the source replicates the first elements.
static void model_movs(uint8_t *mem, size_t src, size_t dst, size_t count, size_t size, int down) {
    for (size_t i = 0; i < count; i++) {
        uint8_t tmp[8];
        memcpy(tmp, mem + src, size);
        memcpy(mem + dst, tmp, size);
        if (down) { src -= size; dst -= size; } else { src += size; dst += size; }
    }
}

static void run_movs(uint8_t *mem, size_t src, size_t dst, size_t count, size_t size, int down) {
    void *s = mem + src, *d = mem + dst;
    size_t c = count;
    if (down) __asm__ volatile("std");
    switch (size) {
    case 1: __asm__ volatile("rep movsb" : "+S"(s), "+D"(d), "+c"(c) :: "memory"); break;
    case 2: __asm__ volatile("rep movsw" : "+S"(s), "+D"(d), "+c"(c) :: "memory"); break;
    case 4: __asm__ volatile("rep movsl" : "+S"(s), "+D"(d), "+c"(c) :: "memory"); break;
    case 8: __asm__ volatile("rep movsq" : "+S"(s), "+D"(d), "+c"(c) :: "memory"); break;
    }
    if (down) __asm__ volatile("cld");
}

static void movs_checks(void) {
    const size_t span = 3 * 4096;
    uint8_t *mem = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *ref = malloc(span);
    if (mem == MAP_FAILED || !ref) { puts("FAIL mmap"); failures++; return; }
    static const size_t sizes[] = {1, 2, 4, 8};
    // Source near the start of a page, near a page end (copies cross pages), and mid-page.
    static const size_t bases[] = {4096, 2 * 4096 - 200, 4096 + 1000};
    static const size_t counts[] = {1, 2, 3, 7, 64, 300};
    for (size_t si = 0; si < 4; si++)
    for (size_t bi = 0; bi < 3; bi++)
    for (size_t ci = 0; ci < 6; ci++)
    for (int down = 0; down < 2; down++)
    for (long off = -17; off <= 17; off++) {
        size_t size = sizes[si], count = counts[ci], src = bases[bi];
        size_t bytes = size * count;
        if (down) src += bytes - size;           // RSI/RDI point at the last element
        long dst = (long)src + off;
        if (dst < 64 || (size_t)dst + bytes + 64 > span || src < bytes + 64) continue;
        for (size_t i = 0; i < span; i++) mem[i] = ref[i] = (uint8_t)(i * 131 + 7);
        model_movs(ref, src, (size_t)dst, count, size, down);
        run_movs(mem, src, (size_t)dst, count, size, down);
        checks++;
        if (memcmp(mem, ref, span)) {
            failures++;
            size_t i = 0;
            while (mem[i] == ref[i]) i++;
            printf("FAIL rep movs%zu %s count=%zu src=%zu off=%ld first diff at %zu\n",
                   size, down ? "down" : "up", count, src, off, i);
        }
    }
    munmap(mem, span);
    free(ref);
}

// ---- an instruction across two pages, after the second page is remapped.
// The decoded copy must not survive, although the first page is unchanged.
static void page_split_check(void) {
    static const uint32_t results[] = {0x11111111, 0x22222222, 0x33333333};
    int fd = memfd_create("code", 0);
    if (fd < 0 || ftruncate(fd, 4 * 4096)) { perror("memfd"); exit(2); }
    uint8_t *file = mmap(NULL, 4 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (file == MAP_FAILED) { perror("mmap"); exit(2); }
    // mov eax, imm32; ret. The first page holds the opcode and one byte.
    file[4094] = 0xb8;
    file[4095] = 0x55;
    for (int i = 0; i < 3; i++) {
        memcpy(file + (i + 1) * 4096, &results[i], 3);
        file[(i + 1) * 4096 + 3] = 0xc3;
    }
    uint8_t *code = mmap(NULL, 2 * 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    if (code == MAP_FAILED) { perror("mmap"); exit(2); }
    for (int i = 0; i < 30; i++) {
        if (mmap(code + 4096, 4096, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, fd, (i % 3 + 1) * 4096) == MAP_FAILED) {
            perror("mmap"); exit(2);
        }
        uint32_t want = results[i % 3] << 8 | 0x55;
        for (int n = 0; n < 3; n++) expect("remapped page split", i, ((uint32_t (*)(void))(code + 4094))(), want);
    }
    munmap(code, 2 * 4096);
    munmap(file, 4 * 4096);
    close(fd);
}

// ---- faults while fetching code
static volatile uint64_t fault_rip, fault_rsp, fault_address, resume_rip, resume_rsp, pushed;
static volatile unsigned faults;
static uint8_t *closed_page, *scratch_page;
static uint32_t (*fresh_code)(void);

static void on_fault(int sig, siginfo_t *info, void *context) {
    greg_t *regs = ((ucontext_t *)context)->uc_mcontext.gregs;
    (void)sig;
    if (++faults > 100000) _exit(3);
    fault_rip = (uint64_t)regs[REG_RIP];
    fault_rsp = (uint64_t)regs[REG_RSP];
    fault_address = (uint64_t)info->si_addr;
    if (closed_page) {
        // Decode something new, then flush the TLB before the retry.
        fresh_code();
        if (mprotect(closed_page, 4096, PROT_READ | PROT_EXEC)) _exit(4);
        closed_page = NULL;
        // Linux does not flush for added permissions, but does for removed ones.
        if (mprotect(scratch_page, 4096, PROT_READ | PROT_WRITE)) _exit(4);
        *(volatile uint8_t *)scratch_page = 1;
        if (mprotect(scratch_page, 4096, PROT_READ)) _exit(4);
        return;
    }
    pushed = *(uint64_t *)regs[REG_RSP];
    regs[REG_RIP] = (greg_t)resume_rip;
    regs[REG_RSP] = (greg_t)resume_rsp;
}

// RIP, RSP and the address of a fault at the target of each indirect branch.
static void branch_faults(uint64_t target) {
    uint64_t slot = target;
#define BRANCH(name, code, depth) do {                                            \
        __asm__ volatile("leaq 1f(%%rip), %%rax\n\tmovq %%rax, %0\n\tmovq %%rsp, %1\n\t" \
            code "\n1:" : "=m"(resume_rip), "=m"(resume_rsp) : "r"(target), "r"(&slot) \
            : "rax", "memory", "cc");                                             \
        expect(name " fault rip", target, fault_rip, target);                     \
        expect(name " fault address", target, fault_address, target);             \
        expect(name " fault rsp", target, fault_rsp, resume_rsp - (depth));       \
        if (depth) expect(name " return address", target, pushed, resume_rip);    \
    } while (0)
    for (int i = 0; i < 20; i++) {
        BRANCH("jmp reg", "jmp *%2", 0);
        BRANCH("jmp mem", "jmp *(%3)", 0);
        BRANCH("call reg", "call *%2", 8);
        BRANCH("call mem", "call *(%3)", 8);
        BRANCH("ret", "pushq %2\n\tret", 0);
        BRANCH("ret imm", "subq $16, %%rsp\n\tpushq %2\n\tret $16", 0);
    }
}

static uint64_t page_frame(int pagemap, const void *at) {
    uint64_t entry = 0;
    if (pagemap < 0 || pread(pagemap, &entry, 8, (off_t)((uintptr_t)at / 4096 * 8)) != 8) return 0;
    return entry & ((1ull << 55) - 1);
}

// The fetch of a page-crossing instruction faults in its second page, while
// its cache entry was used by another such instruction. New code decoded
// before the retry must survive the TLB flush. A failure hangs the guest.
// Needs root, to find two pages that share a cache entry.
static unsigned split_faults(void) {
    enum { PAGES = 256, STUBS = 200 };
    int fd = memfd_create("split", 0), map = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0 || ftruncate(fd, (PAGES + 2) * 4096)) { perror("memfd"); exit(2); }
    uint8_t *file = mmap(NULL, (PAGES + 2) * 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0);
    if (file == MAP_FAILED) { perror("mmap"); exit(2); }
    int first = -1, second = -1;
    for (int i = 0; i < PAGES && first < 0; i++) {
        uint64_t frame = page_frame(map, file + i * 4096);
        for (int j = 0; frame && j < i; j++) {
            if ((page_frame(map, file + j * 4096) & 63) == (frame & 63)) { first = j; second = i; break; }
        }
    }
    if (map >= 0) close(map);
    if (first < 0) { munmap(file, (PAGES + 2) * 4096); close(fd); return 0; }
    // mov eax, imm32; ret, with only the opcode in the first page
    file[first * 4096 + 4095] = file[second * 4096 + 4095] = 0xb8;
    static const uint8_t tail[2][5] = {{0x11, 0x11, 0x11, 0x11, 0xc3}, {0x22, 0x22, 0x22, 0x22, 0xc3}};
    memcpy(file + PAGES * 4096, tail[0], 5);
    memcpy(file + (PAGES + 1) * 4096, tail[1], 5);
    uint8_t *code[2];
    for (int i = 0; i < 2; i++) {
        code[i] = mmap(NULL, 8192, PROT_READ | PROT_EXEC, MAP_SHARED, fd, (i ? second : first) * 4096);
        if (code[i] == MAP_FAILED || mmap(code[i] + 4096, 4096, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, fd,
                                          (PAGES + i) * 4096) == MAP_FAILED) { perror("mmap"); exit(2); }
    }
    uint8_t *stubs = mmap(NULL, STUBS * 64, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stubs == MAP_FAILED) { perror("mmap"); exit(2); }
    for (uint32_t i = 0; i < STUBS; i++) {
        stubs[i * 64] = 0xb8;
        memcpy(stubs + i * 64 + 1, &i, 4);
        stubs[i * 64 + 5] = 0xc3;
    }
    scratch_page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (scratch_page == MAP_FAILED) { perror("mmap"); exit(2); }
    if (mprotect(stubs, STUBS * 64, PROT_READ | PROT_EXEC)) { perror("mprotect"); exit(2); }
    typedef uint32_t (*function)(void);
    for (uint32_t i = 0; i < STUBS; i++) {
        if (mprotect(code[1] + 4096, 4096, PROT_NONE)) { perror("mprotect"); exit(2); }
        fresh_code = (function)(stubs + i * 64);
        expect("split, first page", i, ((function)(code[0] + 4095))(), 0x11111111);
        closed_page = code[1] + 4096;
        expect("split, after a fault", i, ((function)(code[1] + 4095))(), 0x22222222);
        expect("split, new code", i, fresh_code(), i);
    }
    return STUBS;
}

// ---- single steps: one trap after each instruction, and none skipped
static volatile unsigned steps;
static uint64_t step_rip[64];
static void on_step(int sig, siginfo_t *info, void *context) {
    (void)sig; (void)info;
    if (steps < 64) step_rip[steps] = (uint64_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
    steps++;
}
static void single_steps(void) {
    struct sigaction action = {.sa_sigaction = on_step, .sa_flags = SA_SIGINFO}, before;
    sigaction(SIGTRAP, &action, &before);
    uint64_t value = 5, *at = &value, first, last;
    for (int round = 0; round < 5; round++) {
        steps = 0;
        __asm__ volatile(
            "leaq 1f(%%rip), %0\n\tleaq 2f(%%rip), %1\n\t"
            "pushfq\n\torq $0x100, (%%rsp)\n\tpopfq\n"
            "\tnop\n1:\tmovq %%rax, %%rcx\n\taddq $1, %%rcx\n\tmovq (%2), %%rdx\n\tleaq 1(%%rdx,%%rcx), %%rdx\n\txorl %%eax, %%eax\n"
            "\ttestq %%rdx, %%rdx\n\tjz 1b\n\tmovl (%2), %%eax\n\tmovq %%rax, (%2)\n\tpushfq\n\tandq $~0x100, (%%rsp)\n\tpopfq\n2:"
            : "=&r"(first), "=&r"(last) : "r"(at) : "rax", "rcx", "rdx", "memory", "cc");
        // NOP to the POPFQ that clears the flag, which still traps.
        expect("single steps", round, steps, 13);
        expect("first step", round, step_rip[0], first);
        expect("last step", round, step_rip[12], last);
        for (int i = 1; i < 13; i++) expect("step forward", i, step_rip[i] > step_rip[i - 1] && step_rip[i] - step_rip[i - 1] < 9, 1);
    }
    sigaction(SIGTRAP, &before, NULL);
}

// ---- code that rewrites the next instructions
static void self_modifying(void) {
    uint8_t *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) { perror("mmap"); exit(2); }
    // mov [rdi], esi; jmp +0; mov eax, imm32; ret
    static const uint8_t body[] = {0x89, 0x37, 0xeb, 0x00, 0xb8, 0, 0, 0, 0, 0xc3};
    memcpy(code, body, sizeof body);
    for (uint32_t i = 1; i < 200; i++) {
        expect("rewritten code", i, ((uint32_t (*)(void *, uint32_t))code)(code + 5, i * 0x01010101u), i * 0x01010101u);
    }
    munmap(code, 4096);
}

// The stack is in the second page of a jump that crosses pages, and a push
// changes that jump. Nothing else runs in the second page, as decoding there
// would make the emulator look at the page again.
static void push_over_code(void) {
    for (int n = 0; n < 50; n++) {
        uint8_t *page = mmap(NULL, 8192, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) { perror("mmap"); exit(2); }
        static const uint8_t code[] = {0xb8, 1, 0, 0, 0, 0xc3, 0, 0, 0xb8, 2, 0, 0, 0, 0xc3}; // mov $1, %eax; ret; ...
        memcpy(page, code, sizeof code);
        page[4095] = 0xe9;                                                                  // jmp page
        int32_t delta = -4100;
        memcpy(page + 4096, &delta, 4);
        uint64_t top = (uint64_t)page + 4096 + 2048, first, second;
        __asm__ volatile("mov %%rsp, %%r12\n\tmov %[top], %%rsp\n\tpush %%rax\n\tpop %%rax\n\tcall *%[code]\n\tmov %%rax, %[first]\n\t"
            "lea -2040(%[top]), %%rsp\n\tpush %[change]\n\tmov %[top], %%rsp\n\tcall *%[code]\n\tmov %%r12, %%rsp"
            : [first] "=&r"(first), "=&a"(second)
            : [top] "r"(top), [code] "r"(page + 4095), [change] "r"((uint64_t)(uint32_t)(delta + 8)) : "r12", "memory", "cc");
        expect("code before push", n, first, 1);
        expect("code after push", n, second, 2);
        munmap(page, 8192);
    }
}

static void fetch_faults(void) {
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_NODEFER}, before;
    sigaction(SIGSEGV, &action, &before);
    uint8_t *page = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) { perror("mmap"); exit(2); }
    page[0] = 0xc3;
    branch_faults((uint64_t)page); // present, not executable
    mprotect(page + 4096, 4096, PROT_NONE);
    branch_faults((uint64_t)page + 4096 + 100);
    // A load or store that runs into a closed page, from both sides.
#define ACCESS(name, code) do {                                                   \
        faults = 0;                                                               \
        __asm__ volatile("leaq 1f(%%rip), %%rax\n\tmovq %%rax, %0\n\tmovq %%rsp, %1\n\tmovq $5, %%rcx\n\txorl %%edx, %%edx\n\t" \
            code "\n1:" : "=m"(resume_rip), "=m"(resume_rsp) : "r"(page + 4096 - 3) : "rax", "rcx", "rdx", "memory", "cc"); \
        expect(name " faults", 0, faults, 1);                                     \
        expect(name " address", 0, fault_address, (uint64_t)page + 4096);         \
    } while (0)
    for (int i = 0; i < 5; i++) {
        ACCESS("load 8", "movq (%2), %%rcx"); ACCESS("load 4", "movl (%2), %%ecx"); ACCESS("load 1", "movzbl 3(%2), %%ecx");
        ACCESS("load index", "movq (%2,%%rdx,8), %%rcx"); ACCESS("compare", "cmpq (%2), %%rcx");
        page[4093] = 7;
        ACCESS("store 8", "movq %%rcx, (%2)"); expect("store 8 partly done", 0, page[4093], 7);
        ACCESS("store 4", "movl %%ecx, (%2)"); expect("store 4 partly done", 0, page[4093], 7);
    }
    printf("%u page-crossing faults checked\n", split_faults());
    sigaction(SIGSEGV, &before, NULL);
}

// ---- a digest over many results, for comparison with a real CPU.
// The operands mix random values with the edges of each width.
static uint64_t state = 88172645463325252ull, digests[6];
static uint64_t rnd(void) {
    state ^= state << 13; state ^= state >> 7; state ^= state << 17;
    return state;
}
static uint64_t operand(void) {
    static const uint64_t edges[] = {0, 1, 2, 0x7f, 0x80, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000,
        0x7fffffffffffffff, 0x8000000000000000, 0x8000000000000001, 0xfffffffffffffffe, ~0ull, 0xffffffff00000000};
    uint64_t r = rnd();
    switch (r & 3) {
    case 0: return edges[(r >> 8) & 15];
    case 1: return rnd() >> ((r >> 8) & 63);
    case 2: return ~(rnd() >> ((r >> 8) & 63));
    default: return rnd();
    }
}
static void mix(int n, uint64_t v) {
    digests[n] = ((digests[n] << 7) | (digests[n] >> 57)) + (v ^ 0x9e3779b97f4a7c15ull);
}

static void integer_round(void) {
    uint64_t a = operand(), b = operand(), d = operand(), lo, hi, flags;
    __asm__("mulq %3" : "=a"(lo), "=d"(hi) : "a"(a), "r"(b) : "cc"); mix(0, lo); mix(0, hi);
    // CF and OF are the only flags that multiplication defines.
    __asm__("imulq %4\n\tpushfq\n\tpopq %2" : "=a"(lo), "=d"(hi), "=r"(flags) : "a"(a), "r"(b) : "cc");
    mix(0, lo); mix(0, hi); mix(0, flags & 0x801);
    lo = a;
    __asm__("imulq %2, %0\n\tpushfq\n\tpopq %1" : "+r"(lo), "=r"(flags) : "r"(b) : "cc"); mix(0, lo); mix(0, flags & 0x801);
    if (d) {
        // The quotient fits when the upper half is below the divisor.
        __asm__("divq %4" : "=a"(lo), "=d"(hi) : "a"(a), "d"(b % d), "r"(d) : "cc"); mix(0, lo); mix(0, hi);
        __asm__("divq %4" : "=a"(lo), "=d"(hi) : "a"(a), "d"(0ull), "r"(d) : "cc"); mix(0, lo); mix(0, hi);
        // Signed: keep the magnitude of the upper half below half the divisor.
        int64_t sd = (int64_t)d, top = 0;
        uint64_t magnitude = sd < 0 ? 0 - (uint64_t)sd : (uint64_t)sd;
        if (magnitude > 3) top = (int64_t)(b % (magnitude / 2 - 1 + (magnitude < 6)));
        if (b & 1) top = -top;
        if (magnitude > 3 && (uint64_t)(top < 0 ? -top : top) < magnitude / 2 - 1) {
            __asm__("idivq %4" : "=a"(lo), "=d"(hi) : "a"(a), "d"(top), "r"(d) : "cc"); mix(0, lo); mix(0, hi);
        }
    }
    uint32_t c = (uint32_t)rnd();
    mix(1, _mm_crc32_u64(c, a)); mix(1, _mm_crc32_u32(c, (uint32_t)a));
    mix(1, _mm_crc32_u16(c, (uint16_t)a)); mix(1, _mm_crc32_u8(c, (uint8_t)a));
}

// Condition flags: CF 1, PF 4, ZF 0x40, SF 0x80, OF 0x800.
#define ONE(width, insn, flags, in) do {                                          \
        uint##width##_t r_; uint64_t f_;                                          \
        __asm__(insn " %2, %0\n\tpushfq\n\tpopq %1" : "=&r"(r_), "=&r"(f_) : "r"((uint##width##_t)(in)) : "cc"); \
        mix(3, r_); mix(3, f_ & (flags));                                         \
    } while (0)
#define SAME(width, insn, in) do {                                                \
        uint##width##_t r_ = (uint##width##_t)(in); uint64_t f_;                  \
        __asm__(insn " %0, %0\n\tpushfq\n\tpopq %1" : "+r"(r_), "=&r"(f_) : : "cc"); \
        mix(3, r_); mix(3, f_ & 0x8c5);                                           \
    } while (0)
static void bit_round(void) {
    uint64_t a = operand(), b = operand(), r, f;
    ONE(64, "tzcntq", 0x41, a); ONE(32, "tzcntl", 0x41, a); ONE(16, "tzcntw", 0x41, a);
    ONE(64, "lzcntq", 0x41, a); ONE(32, "lzcntl", 0x41, a); ONE(16, "lzcntw", 0x41, a);
    ONE(64, "popcntq", 0x8d5, a); ONE(32, "popcntl", 0x8d5, a); ONE(16, "popcntw", 0x8d5, a);
    // The result of BSR and BSF is undefined for 0.
    if (a) { ONE(64, "bsrq", 0x40, a); ONE(64, "bsfq", 0x40, a); }
    if ((uint32_t)a) { ONE(32, "bsrl", 0x40, a); ONE(32, "bsfl", 0x40, a); }
    if ((uint16_t)a) { ONE(16, "bsrw", 0x40, a); ONE(16, "bsfw", 0x40, a); }
    __asm__("pextq %2, %1, %0" : "=r"(r) : "r"(a), "r"(b)); mix(3, r);
    __asm__("pdepq %2, %1, %0" : "=r"(r) : "r"(a), "r"(b)); mix(3, r);
    uint32_t d;
    __asm__("pextl %2, %1, %0" : "=r"(d) : "r"((uint32_t)a), "r"((uint32_t)b)); mix(3, d);
    __asm__("pdepl %2, %1, %0" : "=r"(d) : "r"((uint32_t)a), "r"((uint32_t)b)); mix(3, d);
    SAME(64, "testq", a); SAME(32, "testl", a); SAME(16, "testw", a);
    SAME(64, "xorq", a); SAME(32, "xorl", a); SAME(16, "xorw", a); SAME(64, "subq", a); SAME(32, "subl", a);
    // Register numbers that match in their low three bits only, and memory.
    __asm__("movq %1, %%r8\n\tmovq %2, %%rax\n\ttestq %%rax, %%r8\n\tpushfq\n\tpopq %0" : "=r"(f) : "r"(a), "r"(b) : "rax", "r8", "cc");
    mix(3, f & 0x8c5);
    uint64_t *at = &b;
    __asm__("movq %1, %%rax\n\ttestq %%rax, (%%rax)\n\tpushfq\n\tpopq %0" : "=r"(f) : "r"(at), "m"(b) : "rax", "cc");
    mix(3, ((f & 0x40) != 0) == ((b & (uint64_t)at) == 0));
    __m128i x = _mm_set_epi64x((long long)a, (long long)b), y = _mm_set_epi64x((long long)b, (long long)rnd());
    uint64_t q[2];
#define ZERO(insn, reg, other) do {                                               \
        __m128i z_;                                                               \
        __asm__("movdqu %1, %%xmm1\n\tmovdqu %2, %%xmm9\n\t" insn " %%" other ", %%" reg "\n\tmovdqa %%" reg ", %0" \
                : "=x"(z_) : "m"(x), "m"(y) : "xmm1", "xmm9");                    \
        _mm_storeu_si128((__m128i *)q, z_); mix(3, q[0]); mix(3, q[1]);           \
    } while (0)
    ZERO("pxor", "xmm1", "xmm1"); ZERO("pxor", "xmm1", "xmm9"); ZERO("pxor", "xmm9", "xmm9");
    ZERO("xorps", "xmm1", "xmm1"); ZERO("xorps", "xmm9", "xmm1"); ZERO("xorpd", "xmm9", "xmm9"); ZERO("xorpd", "xmm1", "xmm9");
    // An indirect jump through memory.
    void *targets[2] = {&&zero, &&one};
    __asm__ goto("jmp *(%0,%1,8)" : : "r"(targets), "r"(a & 1) : "memory" : zero, one);
one: mix(3, 1); goto end;
zero: mix(3, 2);
end:;
}

// ---- loads and stores in every address form, within and across pages
static void memory_round(uint8_t *area) {
    uint64_t base = (uint64_t)area + 4096 - 24 + rnd() % 48, index = rnd() % 9, v = operand(), q, f;
    uint32_t d;
#define LOAD(insn, out, form) do {                                                \
        __asm__(insn " " form ", %0" : "=r"(out) : "r"(base), "r"(index), "r"(base + 4096 * 3) : "memory"); \
        mix(4, out);                                                              \
    } while (0)
#define FORMS(M) M("(%1)"); M("-7(%1)"); M("1000(%1)"); M("(%1,%2)"); M("8(%1,%2,8)"); M("-12288(%3,%2,2)"); M("-12280(%3)")
#define LOADS(form) LOAD("movq", q, form); LOAD("movl", d, form); LOAD("movzbl", d, form); \
    __asm__("leaq " form ", %0" : "=r"(q) : "r"(base), "r"(index), "r"(base + 4096 * 3)); mix(4, q - (uint64_t)area)
    FORMS(LOADS);
#define STORES(form)                                                              \
    __asm__ volatile("movq %0, " form : : "r"(v), "r"(base), "r"(index), "r"(base + 4096 * 3) : "memory"); \
    __asm__ volatile("movl %k0, 9" form : : "r"(v), "r"(base), "r"(index), "r"(base + 4096 * 3) : "memory")
    STORES("(%1)"); STORES("(%1,%2)"); STORES("(%1,%2,4)");
    __asm__("cmpq (%2,%3,2), %1\n\tpushfq\n\tpopq %0" : "=r"(f) : "r"(v), "r"(base), "r"(index) : "cc", "memory"); mix(4, f & 0x8d5);
    __asm__("cmpq 3(%2), %1\n\tpushfq\n\tpopq %0" : "=r"(f) : "r"(v), "r"(base) : "cc", "memory"); mix(4, f & 0x8d5);
    // Destination and address in the same register, a 32-bit address, and RIP.
    q = base; __asm__("movq (%0), %0" : "+r"(q) : : "memory"); mix(4, q);
    static uint64_t low[2] = {0x1122334455667788, 0x99aabbccddeeff00};
    __asm__("movq %1, %0" : "=r"(q) : "m"(*(uint64_t *)((uint8_t *)low + 4))); mix(4, q);
    if ((uint64_t)low < 1ull << 32) { __asm__("movq 1(%k1), %0" : "=r"(q) : "r"(low)); mix(4, q); }
    // The FS segment has a base: both ways to read the same thread variable.
    static __thread uint64_t local;
    local = v;
    __asm__("movq %%fs:0, %0" : "=r"(q)); expect("fs base", 0, q, (uint64_t)__builtin_thread_pointer());
    __asm__("movq %%fs:(%1), %0" : "=r"(q) : "r"((uint8_t *)&local - (uint8_t *)q)); expect("fs offset", 0, q, v);
    __asm__(".byte 0x64\n\tleaq 5(%1), %0" : "=r"(q) : "r"(base)); expect("lea ignores fs", 0, q, base + 5);
}

static void mix256(__m256i v) {
    uint64_t q[4];
    _mm256_storeu_si256((__m256i *)q, v);
    for (int i = 0; i < 4; i++) mix(2, q[i]);
}
static void vector_round(void) {
    __m256i a = _mm256_set_epi64x(operand(), operand(), operand(), operand());
    __m256i b = _mm256_set_epi64x(operand(), operand(), operand(), operand());
    __m128i x = _mm256_castsi256_si128(a), y = _mm256_castsi256_si128(b);
#define V(op) mix256(_mm256_##op(a, b))
    V(add_epi8); V(add_epi16); V(add_epi32); V(add_epi64); V(sub_epi8); V(sub_epi16); V(sub_epi32); V(sub_epi64);
    V(adds_epi8); V(adds_epu8); V(adds_epi16); V(adds_epu16); V(subs_epi8); V(subs_epu8); V(subs_epi16); V(subs_epu16);
    V(mullo_epi16); V(mulhi_epi16); V(mulhi_epu16); V(mulhrs_epi16); V(mullo_epi32); V(mul_epu32); V(mul_epi32);
    V(madd_epi16); V(maddubs_epi16); V(sad_epu8); V(avg_epu8); V(avg_epu16); V(hadd_epi16); V(hadd_epi32); V(hadds_epi16);
    V(min_epi8); V(min_epu8); V(min_epi16); V(min_epu16); V(min_epi32); V(min_epu32);
    V(max_epi8); V(max_epu8); V(max_epi16); V(max_epu16); V(max_epi32); V(max_epu32);
    V(cmpeq_epi8); V(cmpeq_epi16); V(cmpeq_epi32); V(cmpeq_epi64); V(cmpgt_epi8); V(cmpgt_epi16); V(cmpgt_epi32); V(cmpgt_epi64);
    V(and_si256); V(andnot_si256); V(or_si256); V(xor_si256); V(shuffle_epi8); V(sign_epi8); V(sign_epi16); V(sign_epi32);
    V(packs_epi16); V(packus_epi16); V(packs_epi32); V(packus_epi32);
    V(unpacklo_epi8); V(unpackhi_epi8); V(unpacklo_epi16); V(unpackhi_epi16); V(unpacklo_epi32); V(unpackhi_epi32); V(unpacklo_epi64); V(unpackhi_epi64);
    V(sllv_epi32); V(sllv_epi64); V(srlv_epi32); V(srlv_epi64); V(srav_epi32); V(permutevar8x32_epi32);
    mix256(_mm256_abs_epi8(a)); mix256(_mm256_abs_epi16(a)); mix256(_mm256_abs_epi32(a));
    mix256(_mm256_shuffle_epi32(a, 0x1b)); mix256(_mm256_alignr_epi8(a, b, 5)); mix256(_mm256_permute4x64_epi64(a, 0x4e));
    mix256(_mm256_cvtepu8_epi16(x)); mix256(_mm256_cvtepi8_epi32(x)); mix256(_mm256_cvtepi32_epi64(x)); mix256(_mm256_cvtepu32_epi64(x));
    mix(2, (uint32_t)_mm256_movemask_epi8(a));
    // Finite floating-point values, so that no result depends on NaN rules.
    __m256d p = _mm256_cvtepi32_pd(x), q = _mm256_add_pd(_mm256_cvtepi32_pd(y), _mm256_set1_pd(0.5));
#define D(op) mix256(_mm256_castpd_si256(_mm256_##op(p, q)))
    D(add_pd); D(sub_pd); D(mul_pd); D(div_pd); D(min_pd); D(max_pd); D(hadd_pd); D(unpacklo_pd);
    mix256(_mm256_castpd_si256(_mm256_sqrt_pd(_mm256_mul_pd(p, p)))); mix256(_mm256_castpd_si256(_mm256_cmp_pd(p, q, _CMP_LT_OQ)));
    __m256 f = _mm256_cvtepi32_ps(a), g = _mm256_add_ps(_mm256_cvtepi32_ps(b), _mm256_set1_ps(0.5f));
#define F(op) mix256(_mm256_castps_si256(_mm256_##op(f, g)))
    F(add_ps); F(sub_ps); F(mul_ps); F(min_ps); F(max_ps); F(unpackhi_ps);
    mix256(_mm256_cvttps_epi32(_mm256_mul_ps(f, _mm256_set1_ps(0.25f))));
    mix256(_mm256_castsi128_si256(_mm_aesenc_si128(x, y))); mix256(_mm256_castsi128_si256(_mm_aesenclast_si128(x, y)));
    mix256(_mm256_castsi128_si256(_mm_aesdec_si128(x, y))); mix256(_mm256_castsi128_si256(_mm_aesdeclast_si128(x, y)));
    mix256(_mm256_castsi128_si256(_mm_aesimc_si128(x))); mix256(_mm256_castsi128_si256(_mm_aeskeygenassist_si128(x, 0x1b)));
    mix256(_mm256_castsi128_si256(_mm_clmulepi64_si128(x, y, 0x10)));
    mix256(_mm256_castsi128_si256(_mm_clmulepi64_si128(x, y, 0x01)));
}

// Random sequences of the most common instructions. The emulator groups their
// bookkeeping, so what counts is the state in between: at a fault, at a jump, at
// a single step, and when an instruction changes one further on. A sequence runs
// at the same address here and in the guest and ends in a signal, whose handler
// adds all registers and flags to the digest.
enum { SEQ_PAGE = 4096, SEQ_CODE = 2 * SEQ_PAGE, SEQ_AREA = 5 * SEQ_PAGE };
static uint8_t *seq_code, *seq_area, *seq_at;   // area: closed, data, data, read-only, closed
static int seq_trace, seq_pending;
static struct { uint8_t *field; int size, after; } seq_fix[64];
static uint8_t *seq_patch;                      // displacement of a store to code still to come
static int seq_patch_wide;                      // a store of all 64 bits of a register, or of 32
static uint64_t seq_base, seq_index;
uint64_t seq_regs[16], seq_flags, seq_rsp;
uint8_t *seq_start;
extern void seq_enter(void);
extern char seq_leave[];
__asm__(".text\nseq_enter:\n"
    "push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n mov %rsp, seq_rsp(%rip)\n"
    "mov seq_regs+0(%rip), %rax\n mov seq_regs+8(%rip), %rcx\n mov seq_regs+16(%rip), %rdx\n mov seq_regs+24(%rip), %rbx\n"
    "mov seq_regs+40(%rip), %rbp\n mov seq_regs+48(%rip), %rsi\n mov seq_regs+56(%rip), %rdi\n mov seq_regs+64(%rip), %r8\n"
    "mov seq_regs+72(%rip), %r9\n mov seq_regs+80(%rip), %r10\n mov seq_regs+88(%rip), %r11\n mov seq_regs+96(%rip), %r12\n"
    "mov seq_regs+104(%rip), %r13\n mov seq_regs+112(%rip), %r14\n mov seq_regs+120(%rip), %r15\n"
    "pushq seq_flags(%rip)\n popfq\n mov seq_regs+32(%rip), %rsp\n jmp *seq_start(%rip)\n"
    "seq_leave:\n pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n cld\n ret\n");

static unsigned seq_defined;   // flags that every instruction of this sequence defines
static int seq_vectors;        // are vector registers compared too?
static void on_sequence(int sig, siginfo_t *info, void *context) {
    static const int order[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
        REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    greg_t *r = ((ucontext_t *)context)->uc_mcontext.gregs;
    uint64_t at = r[REG_RIP] - (uint64_t)seq_code;
    if (sig == SIGTRAP && at >= SEQ_CODE) return;   // still in seq_enter
    mix(5, at); mix(5, sig);
    mix(5, r[REG_EFL] & (sig == SIGTRAP ? seq_defined : 0x8c5));
    if (seq_vectors) {
        // The upper halves are at 576 in the state that XSAVE wrote, if it says that they are not 0.
        const uint8_t *state = (const uint8_t *)((ucontext_t *)context)->uc_mcontext.fpregs;
        int upper = *(const uint64_t *)(state + 512) >> 2 & 1;
        for (int n = 0; n < 32; n++) mix(5, ((const uint64_t *)(state + 160))[n]);
        for (int n = 0; n < 32; n++) mix(5, upper ? ((const uint64_t *)(state + 576))[n] : 0);
    }
//                   // not AF, which logic leaves undefined
    for (int n = 0; n < 16; n++) mix(5, r[order[n]]);
    if (sig == SIGSEGV) mix(5, (uint64_t)info->si_addr);
    if (seq_trace) {
        printf("  signal %d at %llx flags %llx:", sig, (unsigned long long)at, (unsigned long long)r[REG_EFL] & 0x8c5);
        for (int n = 0; n < 16; n++) printf(" %llx", (unsigned long long)r[order[n]]);
        printf("\n");
    }
    if (seq_trace && seq_vectors) {
        const uint8_t *state = (const uint8_t *)((ucontext_t *)context)->uc_mcontext.fpregs;
        int upper = *(const uint64_t *)(state + 512) >> 2 & 1;
        printf("  vectors");
        for (int n = 0; n < 32; n++) printf(" %016llx", ((const unsigned long long *)(state + 160))[n]);
        for (int n = 0; n < 32; n++) printf(" %016llx", upper ? ((const unsigned long long *)(state + 576))[n] : 0);
        printf("\n");
    }
    if (sig == SIGTRAP) return;
    r[REG_RIP] = (greg_t)seq_leave; r[REG_RSP] = seq_rsp; r[REG_EFL] &= ~0x100;
}

static unsigned pick(unsigned n) { return (unsigned)(rnd() >> 20) % n; }
static void put(uint64_t v, int bytes) { memcpy(seq_at, &v, bytes); seq_at += bytes; }
static unsigned pick_reg(void) { unsigned r = pick(13); return r == 4 ? 13 : r; }   // not rsp, r14, r15

static int seq_vex, seq_vex_bits = 3;   // VEX: the second source plus 1; L and the prefix
static int seq_align, seq_align_all;    // a vector in memory, mostly (or always) aligned to this
// Prefix, opcode and operands. memory: 0 register, 1 load, 2 store.
static uint64_t seq_target; static int seq_repeat;   // the address of the last operand, once more
static void modrm(int wide, unsigned opcode, unsigned reg, unsigned rm, int memory, int imm_bytes, int byte_regs) {
    unsigned rex = wide ? 8 : 0;
    unsigned form = memory ? pick(4) : 0, scale = pick(4);
    if (memory) rm = form == 3 ? 5 : 14;
    if (reg > 7) rex |= 4;
    if (rm > 7) rex |= 1;
    if (memory && (form == 1 || form == 2)) rex |= 2;
    unsigned map = opcode > 0x39ff ? 3 : opcode > 0x37ff ? 2 : 1;
    if (seq_vex) put(0xc4 | ((0xe0 | map) ^ (rex & 7) << 5) << 8 | ((rex & 8) << 4 | (~(seq_vex - 1) & 15) << 3 | seq_vex_bits) << 16, 3);
    else if (rex || (byte_regs && pick(2))) put(0x40 | rex, 1);
    if (! seq_vex) { if (map > 1) put(map == 2 ? 0x380f : 0x3a0f, 2); else if (opcode > 0xff) put(0x0f, 1); }
    put(opcode & 0xff, 1);
    if (! memory) { put(0xc0 | (reg & 7) << 3 | (rm & 7), 1); return; }
    // Mostly in the two data pages and often across them, sometimes where it faults.
    uint64_t target = (uint64_t)seq_area + SEQ_PAGE, where = pick(40);
    if (where == 0) target += 2 * SEQ_PAGE - pick(9);
    else if (where == 1) target -= pick(9);
    else if (where == 2) target += 2 * SEQ_PAGE + pick(SEQ_PAGE);
    else if (where < 10) target += SEQ_PAGE - pick(9);
    else target += pick(2 * SEQ_PAGE - (seq_align ? 32 : 8));
    if (seq_align && (pick(12) || seq_align_all)) target &= - (uint64_t)seq_align;
    if (seq_repeat) target = seq_target;
    seq_target = target;
    if (form == 3) {
        put((reg & 7) << 3 | 5, 1);
        put(target - ((uint64_t)seq_at + 4 + imm_bytes), 4);
    } else if (form == 0) {
        put(0x80 | (reg & 7) << 3 | 6, 1); put(target - seq_base, 4);
    } else {
        put(0x80 | (reg & 7) << 3 | 4, 1); put(scale << 6 | 7 << 3 | 6, 1);
        put(target - seq_base - (seq_index << scale), 4);
    }
}

static void resolve(int all) {
    for (int n = 0; n < seq_pending; ) {
        if (! all && seq_fix[n].after-- > 0) { n++; continue; }
        int64_t delta = seq_at - (seq_fix[n].field + seq_fix[n].size);
        memcpy(seq_fix[n].field, &delta, seq_fix[n].size);
        seq_fix[n] = seq_fix[--seq_pending];
    }
}
static void later(int size) {
    seq_fix[seq_pending].field = seq_at; seq_fix[seq_pending].size = size; seq_fix[seq_pending++].after = pick(3);
    put(0, size);
}

// What compilers use less: 8 and 16 bits, instructions that change memory, and
// jumps to an address in a register.
static int seq_more;
static void any_flags(unsigned a) { modrm(1, 0x39, pick_reg(), a, 0, 0, 0); }   // after undefined flags
static void more(void) {
    static const uint8_t alu[] = {0x00, 0x08, 0x10, 0x18, 0x20, 0x28, 0x30, 0x38, 0x88};
    unsigned a = pick_reg(), b = pick_reg(), wide = pick(3) == 0, op = alu[pick(sizeof alu)], n = pick(8), kind = pick(24);
    unsigned word = ! wide && pick(2), memory = pick(2) ? 2 : 0;
    if (kind < 14 && kind != 2 && word) put(0x66, 1);
    switch (kind) {
    case 0: case 1: modrm(wide, op + 1 + 2 * pick(2), a, pick(3) ? b : a, 0, 0, 0); break;
    case 2: modrm(0, op + 2 * pick(2), pick(8), pick(8), 0, 0, 1); break;
    case 3: modrm(wide, op + 3, a, 0, 1, 0, 0); break;
    case 4: modrm(wide, op + 1, a, 0, 2, 0, 0); break;
    case 5: modrm(wide, 0x81, n, b, memory, word ? 2 : 4, 0); put(rnd(), word ? 2 : 4); break;
    case 6: modrm(wide, 0x83, n, b, memory, 1, 0); put(rnd(), 1); break;
    case 7: if (wide) put(0x48, 1); put((n << 3) | 5, 1); put(rnd(), word ? 2 : 4); break;   // ax, eax, rax
    case 8: modrm(wide, 0xff, pick(2), b, memory, 0, 0); break;
    case 9: modrm(wide, 0xf7, 2 + pick(2), b, memory, 0, 0); break;
    case 10: { static const uint8_t shifts[] = {0, 1, 4, 5, 7}; op = shifts[pick(5)]; }  // rol, ror, shl, shr, sar
        if (pick(3) == 0) modrm(wide, 0xd1, op, b, memory, 0, 0);
        else if (word || pick(2)) { modrm(wide, 0xc1, op, b, memory, 1, 0); put(word ? 1 + pick(15) : rnd(), 1); }
        else modrm(wide, 0xd3, op, b, memory, 0, 0);
        any_flags(a); break;
    case 11: modrm(wide, 0x140 + pick(16), a, 0, 1, 0, 0); break;
    case 12: op = pick(3);                                                  // xchg, xadd, cmpxchg
        modrm(wide, op == 0 ? 0x87 : op == 1 ? 0x1c1 : 0x1b1, a, b, memory, 0, 0); break;
    case 13: op = pick(3);
        if (op == 2) { modrm(0, pick(4) ? 0x118 : 0x10d, pick(4), 0, 1, 0, 0); break; }   // prefetch
        if (wide) put(0x48, 1); put(op ? 0x99 : 0x98, 1); break;            // cbw, cwde, cdqe; cwd, cdq, cqo
    case 14: modrm(0, 0x190 + pick(16), 0, pick(8), memory, 0, 1); break;
    case 15: op = pick(4);
        if (op == 0) { modrm(0, 0x80, n, pick(8), memory, 1, 1); put(rnd(), 1); }
        else if (op == 1) modrm(0, alu[pick(8)], pick(8), 0, 2, 0, 1);
        else if (op == 2) modrm(0, alu[pick(8)] + 2, pick(8), 0, 1, 0, 1);
        else { put((n << 3) | 4, 1); put(rnd(), 1); }                       // al
        break;
    case 16: put(0xf0, 1);                                                  // lock
        op = pick(3);
        if (op == 0) modrm(wide, alu[pick(7)] + 1, a, 0, 2, 0, 0);
        else if (op == 1) modrm(wide, 0xff, pick(2), 0, 2, 0, 0);
        else modrm(wide, pick(2) ? 0x1c1 : 0x1b1, a, 0, 2, 0, 0);
        break;
    case 17: op = pick(4);
        if (op == 0) { put(0x68, 1); put(rnd(), 4); }                       // push
        else if (op == 1) { put(0x6a, 1); put(rnd(), 1); }
        else if (op == 2) modrm(0, 0xff, 6, 0, 1, 0, 0);
        else { put(0xe58948, 3); put(0xc9, 1); }                            // mov %rsp, %rbp; leave
        break;
    case 18: if (pick(2)) { put(0x48 | b >> 3, 1); put(0x90 | (b & 7), 1); } // xchg with rax
        else { put((wide ? 0x48 : 0x40) | b >> 3, 1); put(0x0f, 1); put(0xc8 | (b & 7), 1); } // bswap
        break;
    case 20: { static const uint8_t shifts[] = {4, 5, 7}; op = shifts[pick(3)]; }   // shl, shr, sar of a byte
        if (pick(2)) modrm(0, 0xd0, op, pick(8), memory, 0, 1);
        else { modrm(0, 0xc0, op, pick(8), memory, 1, 1); put(1 + pick(7), 1); any_flags(a); }
        break;
    case 21: modrm(0, 0x86, pick(8), 0, 2, 0, 1); break;                    // xchg of a byte
    case 23: op = pick(2); if (op && word) put(0x66, 1);                    // crc32
        put(0xf2, 1); modrm(op && wide, 0x38f0 | op, a, op ? b : pick(8), pick(2), 0, ! op); break;
    case 22: modrm(wide, 0x8b, 0, 0, 1, 0, 0);                              // cmpxchg that finds what is in rax
        seq_repeat = 1; if (pick(2)) put(0xf0, 1);
        modrm(wide, 0x1b1, a, 0, 2, 0, 0); seq_repeat = 0; break;
    default:                                                                // lea, and jump or call there
        put(0x48 | (a >> 3) << 2, 1); put(0x8d, 1); put((a & 7) << 3 | 5, 1); later(4);
        modrm(0, 0xff, pick(2) ? 4 : 2, a, 0, 0, 0);
    }
}

// Large numbers: multiplications, and carries in CF and OF.
static void large(void) {
    unsigned a = pick_reg(), b = pick_reg(), wide = pick(3) != 0, memory = pick(3) == 0, op = pick(12);
    if (op < 5) { put(pick(2) ? 0x66 : 0xf3, 1); modrm(wide, 0x38f6, a, b, memory, 0, 0); return; }  // adcx, adox
    if (op < 7) { seq_vex = 1 + pick_reg(); modrm(wide, 0x38f6, pick(6) ? a : seq_vex - 1, b, memory, 0, 0); seq_vex = 0; return; }
    if (op < 9) {                                                            // adc, sbb
        static const uint8_t carry[] = {0x11, 0x13, 0x19, 0x1b};
        op = carry[pick(4)]; modrm(wide, op, a, pick(4) ? b : a, memory ? op & 2 ? 1 : 2 : 0, 0, 0); return;
    }
    seq_defined &= 0x801;
    if (op == 9) modrm(wide, 0xf7, 4 + (pick(4) == 0), b, memory, 0, 0);     // mul, sometimes imul
    else if (op == 10) modrm(wide, 0x1af, a, b, memory, 0, 0);
    else if (pick(2)) { modrm(wide, 0x6b, a, b, memory, 1, 0); put(rnd(), 1); }
    else { modrm(wide, 0x69, a, b, memory, 4, 0); put(rnd(), 4); }
    op = pick(4);                                                            // use CF or OF, then define all flags
    if (op == 0) { modrm(wide, 0x11, a, b, 0, 0, 0); return; }
    if (op == 1) modrm(1, 0x140 + pick(4), a, b, 0, 0, 0);
    if (op == 2) { put(pick(2) ? 0x66 : 0xf3, 1); modrm(wide, 0x38f6, a, b, 0, 0, 0); }
    any_flags(a);
}

// Vector instructions. Low byte: opcode; then the map (1: 0f, 2: 0f 38, 3: 0f 3a), the
// prefix (1: 66, 2: f3, 3: f2), and what is special.
enum { ONE = 1 << 12, IB = 1 << 13, REG = 1 << 14, MEM = 1 << 15, SSE = 1 << 16, VEX = 1 << 17, L0 = 1 << 18, L1 = 1 << 19, STORE = 1 << 20,
    W1 = 1 << 21, SLASH = 1 << 22, GP = 1 << 23, WANY = 1 << 24 };
#define P(map, prefix, op) ((map) << 8 | (prefix) << 10 | (op))
static void vector(void) {
    static const uint8_t pairs[] = {0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x74, 0x75, 0x76,
        0xd4, 0xd5, 0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf, 0xe0, 0xe3, 0xe4, 0xe5, 0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef,
        0xf4, 0xf5, 0xf6, 0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xd1, 0xd2, 0xd3, 0xe1, 0xe2, 0xf1, 0xf2, 0xf3, 0x54, 0x55, 0x56, 0x57, 0x14, 0x15};
    static const uint8_t pairs38[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x28, 0x29, 0x2b, 0x37,
        0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40};
    static const int others[] = {
        P(1, 0, 0x54), P(1, 0, 0x55), P(1, 0, 0x56), P(1, 0, 0x57), P(1, 0, 0x14), P(1, 0, 0x15), P(1, 0, 0xc6) | IB, P(1, 1, 0xc6) | IB,
        P(1, 1, 0x70) | IB | ONE, P(1, 2, 0x70) | IB | ONE, P(1, 3, 0x70) | IB | ONE,
        P(2, 1, 0x1c) | ONE, P(2, 1, 0x1d) | ONE, P(2, 1, 0x1e) | ONE, P(2, 1, 0x10) | SSE,
        P(2, 1, 0x20) | ONE, P(2, 1, 0x21) | ONE, P(2, 1, 0x22) | ONE, P(2, 1, 0x23) | ONE, P(2, 1, 0x24) | ONE, P(2, 1, 0x25) | ONE,
        P(2, 1, 0x30) | ONE, P(2, 1, 0x31) | ONE, P(2, 1, 0x32) | ONE, P(2, 1, 0x33) | ONE, P(2, 1, 0x34) | ONE, P(2, 1, 0x35) | ONE,
        P(2, 1, 0xdc) | L0, P(2, 1, 0xdd) | L0, P(2, 1, 0xde) | L0, P(2, 1, 0xdf) | L0, P(2, 1, 0xdb) | ONE | L0, P(3, 1, 0xdf) | ONE | IB | L0, P(3, 1, 0x44) | IB | L0,
        P(2, 0, 0xc8) | SSE, P(2, 0, 0xc9) | SSE, P(2, 0, 0xca) | SSE, P(2, 0, 0xcb) | SSE, P(2, 0, 0xcc) | SSE, P(2, 0, 0xcd) | SSE, P(3, 0, 0xcc) | SSE | IB,
        P(3, 1, 0x0c) | IB, P(3, 1, 0x0d) | IB, P(3, 1, 0x0e) | IB, P(3, 1, 0x0f) | IB, P(3, 1, 0x02) | IB | VEX, P(3, 1, 0x04) | IB | ONE | VEX, P(3, 1, 0x05) | IB | ONE | VEX,
        P(3, 1, 0x38) | IB | VEX | L1, P(3, 1, 0x18) | IB | VEX | L1, P(3, 1, 0x39) | IB | ONE | VEX | L1, P(3, 1, 0x19) | IB | ONE | VEX | L1,
        P(3, 1, 0x46) | IB | VEX | L1, P(3, 1, 0x06) | IB | VEX | L1, P(3, 1, 0x00) | IB | ONE | VEX | L1 | W1, P(2, 1, 0x36) | VEX | L1,
        P(2, 1, 0x78) | ONE | VEX, P(2, 1, 0x79) | ONE | VEX, P(2, 1, 0x58) | ONE | VEX, P(2, 1, 0x59) | ONE | VEX, P(2, 1, 0x18) | ONE | VEX, P(2, 1, 0x19) | ONE | VEX | L1,
        P(2, 1, 0x5a) | ONE | VEX | L1 | MEM, P(2, 1, 0x1a) | ONE | VEX | L1 | MEM,
        P(1, 1, 0xd7) | ONE | REG | GP, P(1, 0, 0x50) | ONE | REG | GP, P(1, 1, 0x50) | ONE | REG | GP};
    static const int moves[] = {
        P(1, 0, 0x10) | ONE, P(1, 0, 0x11) | ONE | STORE, P(1, 0, 0x28) | ONE, P(1, 0, 0x29) | ONE | STORE, P(1, 1, 0x10) | ONE, P(1, 1, 0x11) | ONE | STORE,
        P(1, 1, 0x28) | ONE, P(1, 1, 0x29) | ONE | STORE, P(1, 1, 0x6f) | ONE, P(1, 1, 0x7f) | ONE | STORE, P(1, 2, 0x6f) | ONE, P(1, 2, 0x7f) | ONE | STORE,
        P(1, 1, 0x6f) | ONE, P(1, 1, 0x7f) | ONE | STORE, P(1, 2, 0x6f) | ONE, P(1, 2, 0x7f) | ONE | STORE,
        P(1, 2, 0x10) | ONE | MEM | L0, P(1, 2, 0x11) | ONE | STORE | MEM | L0, P(1, 3, 0x10) | ONE | MEM | L0, P(1, 3, 0x11) | ONE | STORE | MEM | L0,
        P(1, 2, 0x10) | REG | L0, P(1, 2, 0x11) | REG | L0, P(1, 3, 0x10) | REG | L0, P(1, 3, 0x11) | REG | L0,
        P(1, 3, 0xf0) | ONE | MEM, P(1, 1, 0xe7) | ONE | STORE | MEM, P(1, 0, 0x2b) | ONE | STORE | MEM, P(1, 1, 0x2b) | ONE | STORE | MEM, P(2, 1, 0x2a) | ONE | MEM,
        P(1, 0, 0x13) | ONE | STORE | MEM | L0, P(1, 1, 0x13) | ONE | STORE | MEM | L0, P(1, 2, 0x7e) | ONE | L0, P(1, 1, 0xd6) | ONE | STORE | L0,
        P(1, 1, 0x6e) | ONE | GP | WANY | L0, P(1, 1, 0x7e) | ONE | STORE | GP | WANY | L0, P(1, 1, 0x6e) | ONE | GP | WANY | L0, P(1, 1, 0x7e) | ONE | STORE | GP | WANY | L0};
    unsigned a = pick(16), b = pick(16), kind = pick(16), other = pick(16), vex = pick(2), l, w = 0, memory = 0, what;
    if (kind == 0 && pick(3) == 0) { put(0x77f8c5, 3); return; }              // vzeroupper
    if (kind == 1 || kind == 2) {                                            // shift by a number
        static const uint8_t shifts[] = {0x71, 2, 0x71, 4, 0x71, 6, 0x72, 2, 0x72, 4, 0x72, 6, 0x73, 2, 0x73, 3, 0x73, 6, 0x73, 7};
        what = pick(10); l = vex && pick(2);
        if (vex) { seq_vex = 1 + a; seq_vex_bits = 1 | l << 2; } else put(0x66, 1);
        modrm(0, 0x100 | shifts[2 * what], shifts[2 * what + 1], b, 0, 0, 0); seq_vex = 0; seq_vex_bits = 3;
        put(pick(4) ? pick(66) : rnd(), 1); return;
    }
    what = kind < 6 ? P(1, 1, pairs[pick(sizeof pairs)]) : kind < 8 ? P(2, 1, pairs38[pick(sizeof pairs38)])
        : kind < 11 ? others[pick(sizeof others / sizeof *others)] : moves[pick(sizeof moves / sizeof *moves)];
    if (what & SSE) vex = 0;
    if (what & VEX) vex = 1;
    l = vex && (what & L1 || (! (what & L0) && pick(2)));
    if (what & W1 || (what & WANY && pick(2))) w = 1;
    if (what & MEM || (! (what & REG) && pick(3) == 0)) memory = what & STORE ? 2 : 1;
    if (what & GP) { if (what & (REG | STORE)) { if ((what & 0xff) == 0x7e) b = pick_reg(); else a = pick_reg(); } else b = pick_reg(); }
    int prefix = what >> 10 & 3, map = what >> 8 & 3;
    static const uint8_t prefixes[] = {0, 0x66, 0xf3, 0xf2};
    if (vex) { seq_vex = 1 + (what & ONE ? 0 : other); seq_vex_bits = prefix | l << 2; } else if (prefix) put(prefixes[prefix], 1);
    seq_align = l ? 32 : 16;
    // Misaligned operands of the SHA instructions fault on Intel CPUs, but not on AMD's.
    seq_align_all = (what & (3 << 8 | 0xf8)) == (2 << 8 | 0xc8) || (what & (3 << 8 | 0xff)) == (3 << 8 | 0xcc);
    modrm(w, (map == 1 ? 0x100 : map == 2 ? 0x3800 : 0x3a00) | (what & 0xff), a, b, memory, what & IB ? 1 : 0, 0);
    seq_vex = 0; seq_vex_bits = 3; seq_align = seq_align_all = 0;
    if (what & IB) put(rnd(), 1);
}
// Integer instructions that went to the interpreter: rotate, count and test bits, swap bytes.
static void bits(void) {
    unsigned a = pick_reg(), b = pick_reg(), wide = pick(2), memory = pick(3) == 0, op = pick(9);
    switch (op) {
    case 0: case 1: { int once = pick(3) == 0, how = pick(2);
        modrm(wide, once ? 0xd1 : 0xc1, how, b, memory ? 2 : 0, ! once, 0); if (! once) put(rnd(), 1);
        seq_defined &= 0xc5; break; }                                        // OF only for one place
    case 2: seq_vex = 1; seq_vex_bits = 3; modrm(wide, 0x3af0, a, b, memory, 1, 0); seq_vex = 0; put(rnd(), 1); return; // rorx
    case 3: seq_vex = 1 + pick_reg(); seq_vex_bits = 1 + pick(3); modrm(wide, 0x38f7, a, b, memory, 0, 0); seq_vex = 0; seq_vex_bits = 3; return; // shlx, sarx, shrx
    case 4: seq_vex = 1 + pick_reg(); seq_vex_bits = 0; modrm(wide, 0x38f2, a, b, memory, 0, 0); seq_vex = 0; seq_vex_bits = 3; seq_defined &= 0x8c1; break; // andn
    case 5: put((wide ? 0x48 : 0x40) | b >> 3, 1); put(0x0f, 1); put(0xc8 | (b & 7), 1); return;
    case 6: memory = pick(2); modrm(wide, 0x38f0 | memory, a, 0, 1 + memory, 0, 0); return;                 // movbe
    case 7: { static const uint8_t by[] = {0xa3, 0xab, 0xb3, 0xbb};
        if (pick(2)) modrm(wide, 0x100 | by[pick(4)], a, b, 0, 0, 0); else { modrm(wide, 0x1ba, 4 + pick(4), b, 0, 1, 0); put(rnd(), 1); }
        seq_defined &= 0x41; break; }
    default: { static const int count[] = {0x1b8, 0x1bc, 0x1bd, 0xbc, 0xbd}; op = pick(5);
        if (op < 3) put(0xf3, 1);
        modrm(wide, 0x100 | count[op], a, b, memory, 0, 0); seq_defined &= op == 0 ? 0x8c5 : op < 3 ? 0x41 : 0x40; }
    }
    if (op < 2 || op == 7 || (op < 3 && op)) modrm(1, 0x142 + pick(2), a, b, 0, 0, 0);
    else if (pick(2)) modrm(1, 0x144 + pick(2), a, b, 0, 0, 0);
    any_flags(a);
}

// What the emulator runs in pairs: the most common instructions, each as likely as
// any other, so that all neighbours occur. CLD ends the group before it.
static void common(void) {
    static const uint8_t jumps[] = {2, 3, 4, 5, 6, 7, 8, 9, 12, 13, 14, 15}, by[] = {0, 1, 4, 5, 6};
    unsigned a = pick_reg(), b = pick_reg(), wide = pick(2), op = pick(68);
    switch (op) {
    case 0: case 1: modrm(wide, 0x85, a, a, 0, 0, 0); break;                 // test with itself
    case 2: modrm(0, 0x84, pick(8), pick(8), 0, 0, 1); break;
    case 3: modrm(0, 0xf6, 0, pick(8), 0, 1, 1); put(rnd(), 1); break;       // test with a number
    case 4: modrm(0, 0xf6, 0, 0, 1, 1, 0); put(rnd(), 1); break;
    case 5: modrm(0, 0x84, pick(8), 0, 1, 0, 1); break;
    case 6: modrm(0, 0xf7, 0, b, 0, 4, 0); put(rnd(), 4); break;
    case 7: case 8: modrm(wide, 0x39, a, pick(4) ? b : a, 0, 0, 0); break;   // compare
    case 9: case 10: modrm(wide, 0x83, 7, b, 0, 1, 0); put(rnd(), 1); break;
    case 11: modrm(wide, 0x3b, a, 0, 1, 0, 0); break;
    case 12: modrm(wide, 0x39, a, 0, 1, 0, 0); break;
    case 13: case 14: modrm(wide, 0x83, 7, 0, 1, 1, 0); put(rnd(), 1); break;
    case 15: modrm(0, 0x80, 7, 0, 1, 1, 0); put(rnd(), 1); break;
    case 16: modrm(0, 0x38, pick(8), pick(8), 0, 0, 1); break;
    case 17: modrm(0, 0x80, 7, pick(8), 0, 1, 1); put(rnd(), 1); break;
    case 18: modrm(0, 0x38, pick(8), 0, 1, 0, 1); break;
    case 19: case 20: case 21: case 22: case 23: put(0x70 | jumps[pick(sizeof jumps)], 1); later(1); break;
    case 24: case 25: put(0x74 | pick(2), 1); later(1); break;
    case 26: put(0xeb, 1); later(1); break;
    case 27: case 28: case 29: modrm(pick(3) != 0, 0x8b, a, 0, 1, 0, 0); break;   // moves
    case 30: case 31: case 32: modrm(pick(3) != 0, 0x89, a, 0, 2, 0, 0); break;
    case 33: case 34: modrm(wide, 0x89, a, b, 0, 0, 0); break;
    case 35: case 36: modrm(wide, 0x8d, a, 0, 1, 0, 0); break;
    case 37: modrm(0, 0x8a, pick(8), 0, 1, 0, 1); break;
    case 38: modrm(0, 0x88, pick(8), 0, 2, 0, 1); break;
    case 39: put(0x66, 1); modrm(0, pick(2) ? 0x8b : 0x89, a, 0, 1, 0, 0); break;
    case 40: put(0x66, 1); modrm(0, 0x81, 5, b, 0, 2, 0); put(rnd(), 2); break;
    case 41: modrm(0, 0x142, a, b, 0, 0, 0); break;
    case 42: modrm(0, 0x1b6 | pick(2), a, 0, 1, 0, 0); break;
    case 43: modrm(0, 0x1b6, a, pick(8), 0, 0, 1); break;
    case 44: modrm(1, 0x63, a, b, pick(2), 0, 0); break;
    case 45: case 46: case 47: if (b > 7) put(0x41, 1); put(0x50 | (b & 7), 1); break;
    case 48: case 49: case 50: if (b > 7) put(0x41, 1); put(0x58 | (b & 7), 1); break;
    case 51: case 52: modrm(wide, 0x83, by[pick(sizeof by)], b, 0, 1, 0); put(rnd(), 1); break;
    case 53: { static const uint8_t alu[] = {0x01, 0x29, 0x09, 0x31}; modrm(wide, alu[pick(4)], a, b, 0, 0, 0); break; }
    case 54: modrm(0, 0x31, a, a, 0, 0, 0); break;
    case 55: modrm(wide, 0xff, pick(4) == 0, b, 0, 0, 0); break;
    case 56: modrm(wide, 0xd1, 4 + pick(2), b, 0, 0, 0); break;              // shift by one
    case 57: if (pick(2)) put(0x90, 1); else modrm(0, 0x11f, 0, 0, 1, 0, 0); break;
    case 58: put((wide ? 0x48 : 0x40) | b >> 3, 1); put(0x90 | (b & 7), 1); break;
    case 59: modrm(0, 0x194, 0, pick(8), 0, 0, 1); break;
    case 60: if (wide) modrm(0, 0x33, a, 0, 1, 0, 0); else modrm(0, 0x0a, pick(8), 0, 1, 0, 1); break;
    case 61: if (seq_patch) wide = seq_patch_wide;                           // maybe changed by the store below
        if (wide) put(0x48 | b >> 3, 1); else if (b > 7) put(0x41, 1); put(0xb8 | (b & 7), 1);
        if (seq_patch) { int32_t delta = seq_at - (seq_patch + 4); memcpy(seq_patch, &delta, 4); seq_patch = NULL; }
        put(rnd(), wide ? 8 : 4); break;
    case 63: case 64: case 65:                                               // a store to code still to come, and that code
        if (seq_patch) break;
        put((wide ? 0x48 : 0x40) | (a >> 3) << 2, 1); put(0x89, 1); put((a & 7) << 3 | 5, 1);
        seq_patch = seq_at; seq_patch_wide = wide; put(0, 4); break;
    case 66: put(0x54, 1); if (pick(2)) put(0x5a50, 2); put(0x5c, 1); break; // push and pop rsp
    case 62: if (pick(3) == 0) { put(0xe8, 1); later(4); break; }            // call, or call and jump to a register, or return
        put(0x48 | (a >> 3) << 2, 1); put(0x8d, 1); put((a & 7) << 3 | 5, 1); later(4);
        if (pick(2)) {
            if (a == b) b = a ? 0 : 1;
            if (pick(2)) { modrm(0, 0x31, b, b, 0, 0, 0); modrm(1, 0x01, b, a, 0, 0, 0); } else { modrm(1, 0x89, a, b, 0, 0, 0); a = b; }
            modrm(0, 0xff, pick(2) ? 4 : 2, a, 0, 0, 0);
        }
        else { if (a > 7) put(0x41, 1); put(0x50 | (a & 7), 1); if (pick(2)) { if (b > 7) put(0x41, 1); put(0x50 | (b & 7), 1); put(pick(2) ? 0x59 : 0x5a, 1); } put(0xc3, 1); }
        break;
    default: put(0xfc, 1);
    }
}

static void instruction(void) {
    if (seq_more == 4) { if (pick(8)) common(); else put(0xfc, 1); return; }
    if (seq_more == 3 && pick(4)) { if (pick(6)) vector(); else bits(); return; }
    if (seq_more == 2 && pick(3)) { large(); return; }
    if (seq_more && pick(2)) { more(); return; }
    static const uint8_t alu[] = {0x01, 0x29, 0x39, 0x21, 0x09, 0x31, 0x89, 0x03, 0x2b, 0x3b, 0x23, 0x0b, 0x33, 0x8b, 0x85, 0x11};
    static const uint8_t loads[] = {0x8b, 0x8b, 0x8b, 0x3b, 0x39, 0x03, 0x2b, 0x85};
    unsigned a = pick_reg(), b = pick_reg(), wide = pick(3) != 0, op;
    switch (pick(24)) {
    case 0: case 1: case 2: case 3: modrm(wide, alu[pick(sizeof alu)], a, b, 0, 0, 0); break;
    case 4: modrm(wide, alu[pick(6)], a, a, 0, 0, 0); break;                 // xor and sub clear, test compares
    case 5: modrm(wide, 0x81, pick(8), b, 0, 0, 0); put(rnd(), 4); break;
    case 6: modrm(wide, 0x83, pick(8), b, 0, 0, 0); put(rnd(), 1); break;
    case 7: modrm(wide, 0xff, pick(2), b, 0, 0, 0); break;                   // inc, dec
    case 8: if (pick(2)) { modrm(wide, 0xf7, 0, b, 0, 0, 0); put(rnd(), 4); } else modrm(wide, 0xf7, 2 + pick(2), b, 0, 0, 0); break;
    case 9:                                                                  // mov immediate, maybe changed by a store before it
        if (pick(3) == 0) { modrm(1, 0xc7, 0, b, 0, 0, 0); put(rnd(), 4); break; }
        wide = pick(2);
        put(0x40 | (wide ? 8 : 0) | b >> 3, 1); put(0xb8 | (b & 7), 1);
        if (seq_patch) { int32_t delta = seq_at - (seq_patch + 8); memcpy(seq_patch, &delta, 4); seq_patch = NULL; }
        put(rnd(), wide ? 8 : 4); break;
    case 10:                                                                 // shift; OF is undefined unless by one
        op = 4 + pick(3); if (op == 6) op = 7;
        if (pick(3) == 0) { modrm(wide, 0xd1, op, b, 0, 0, 0); break; }
        if (pick(2)) modrm(wide, 0xd3, op, b, 0, 0, 0);
        else { modrm(wide, 0xc1, op, b, 0, 0, 0); put(rnd(), 1); }
        if (pick(2)) modrm(1, 0x142 + pick(2), a, b, 0, 0, 0);
        modrm(1, 0x39, pick_reg(), a, 0, 0, 0); break;
    case 11: { static const unsigned x[] = {0x1b6, 0x1b7, 0x1be, 0x1bf, 0x63}; op = x[pick(5)];
        modrm(op == 0x63 || wide, op, a, op == 0x63 || a > 7 ? b : pick(8), 0, 0, 1); break; }
    case 12: modrm(0, 0x84, pick(8), pick(8), 0, 0, 1); break;               // with ah..bh or spl..dil
    case 13: modrm(wide, 0x140 + pick(16), a, b, 0, 0, 0); break;
    case 14: put(0x40 | (wide ? 8 : 0) | (a >> 3) << 2 | (b >> 3) << 1, 1);  // lea with any index, or RIP
        put(0x8d, 1);
        if (pick(4) == 0) put((a & 7) << 3 | 5, 1); else { put(0x80 | (a & 7) << 3 | 4, 1); put(pick(4) << 6 | (b & 7) << 3 | pick(8), 1); }
        put(rnd(), 4); break;
    case 15: case 16: modrm(wide, loads[pick(sizeof loads)], a, 0, 1, 0, 0); break;
    case 17: op = pick(4);
        if (op == 0) modrm(pick(2), 0x1b6, a, 0, 1, 0, 0);
        else if (op == 1) modrm(1, 0x63, a, 0, 1, 0, 0);
        else if (op == 2) { modrm(wide, 0x81, 7, 0, 1, 4, 0); put(rnd(), 4); }
        else { if (pick(2)) modrm(0, 0x80, 7, 0, 1, 1, 0); else modrm(0, 0xf6, 0, 0, 1, 1, 0); put(rnd(), 1); }
        break;
    case 18: case 19: op = pick(5);
        if (op < 2) modrm(wide, 0x89, a, 0, 2, 0, 0);
        else if (op == 2) { modrm(wide, 0xc7, 0, 0, 2, 4, 0); put(rnd(), 4); }
        else if (op == 3) modrm(0, 0x88, pick(8), 0, 2, 0, 1);
        else { modrm(0, 0xc6, 0, 0, 2, 1, 0); put(rnd(), 1); }
        break;
    case 20: if (pick(9) == 0) { put(0x54, 1); break; }                      // push rsp
        if (b > 7) put(0x41, 1);
        put((pick(2) ? 0x50 : 0x58) | (b & 7), 1); break;
    case 21: case 22: op = pick(16);
        if (pick(2)) { put(0x70 | op, 1); later(1); } else { put(0x0f, 1); put(0x80 | op, 1); later(4); }
        break;
    default: op = pick(5);
        if (op == 0) { put(0xeb, 1); later(1); }
        else if (op == 1) { put(0xe8, 1); later(4); }
        else if (op == 2) {                                                  // lea, push and return to it
            put(0x40 | 8 | (a >> 3) << 2, 1); put(0x8d, 1); put((a & 7) << 3 | 5, 1); later(4);
            if (a > 7) put(0x41, 1);
            put(0x50 | (a & 7), 1);
            if (pick(2)) put(0xc3, 1); else { put(0xc2, 1); put(8 * pick(4), 2); }
        } else if (! seq_patch) { put(0xc7, 1); put(0x05, 1); seq_patch = seq_at; put(0, 4); put(rnd(), 4); }
    }
}

static uint8_t seq_list[1 << 17];                // sequences to show, for "show"
static void random_sequences(int from, int count, int only) {
    static uint8_t stack[65536];
    stack_t alternate = {.ss_sp = stack, .ss_size = sizeof stack}, old_stack;
    struct sigaction action = {.sa_sigaction = on_sequence, .sa_flags = SA_SIGINFO | SA_ONSTACK}, old[3];
    seq_code = mmap((void *)0x200000000ull, SEQ_CODE + SEQ_AREA, PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (seq_code == MAP_FAILED) { perror("mmap"); exit(2); }
    seq_area = seq_code + SEQ_CODE;
    for (int i = 0; i < SEQ_AREA; i++) seq_area[i] = (uint8_t)rnd();
    mprotect(seq_area, SEQ_PAGE, PROT_NONE);
    mprotect(seq_area + 3 * SEQ_PAGE, SEQ_PAGE, PROT_READ);
    mprotect(seq_area + 4 * SEQ_PAGE, SEQ_PAGE, PROT_NONE);
    sigaltstack(&alternate, &old_stack);
    sigaction(SIGSEGV, &action, &old[0]); sigaction(SIGILL, &action, &old[1]); sigaction(SIGTRAP, &action, &old[2]);
    for (int n = from; n < from + count; n++) {
        // Anywhere in the first page, and into the second.
        seq_start = seq_at = seq_code + pick(SEQ_PAGE);
        seq_base = (uint64_t)seq_area + pick(3 * SEQ_PAGE); seq_index = pick(200);
        seq_pending = 0; seq_patch = NULL; seq_defined = 0x8c5;
        for (int k = 4 + pick(50); k > 0; k--) { resolve(0); instruction(); }
        if (seq_patch) { int32_t delta = seq_area + SEQ_PAGE - (seq_patch + 8); memcpy(seq_patch, &delta, 4); }
        resolve(1);
        put(0x0b0f, 2);                                                      // ud2
        seq_trace = n == only || (only == -3 && seq_list[n / 8] >> n % 8 & 1);
        if (seq_trace) { printf("sequence %d:", n); for (uint8_t *c = seq_start; c < seq_at; c++) printf(" %02x", *c); printf("\n"); }
        // Again with other values, for links between decoded traces, and some step by step.
        for (int run = 0; run < (n % 8 ? 3 : 4); run++) {
            for (int r = 0; r < 16; r++) seq_regs[r] = operand();
            seq_regs[4] = (uint64_t)seq_area + (pick(8) ? 2 : 1) * SEQ_PAGE + (pick(3) ? 8 * pick(200) : pick(64));
            seq_regs[14] = seq_base; seq_regs[15] = seq_index;
            seq_flags = 0x202 | (rnd() & 0x8d5) | (run == 3 ? 0x100 : 0);
            if (seq_vectors) {
                static uint64_t values[64];
                for (int r = 0; r < 64; r++) values[r] = rnd() & 7 ? rnd() : operand();
                __asm__ volatile(
                    "vmovdqu (%0), %%ymm0\n\tvmovdqu 32(%0), %%ymm1\n\tvmovdqu 64(%0), %%ymm2\n\tvmovdqu 96(%0), %%ymm3\n\t"
                    "vmovdqu 128(%0), %%ymm4\n\tvmovdqu 160(%0), %%ymm5\n\tvmovdqu 192(%0), %%ymm6\n\tvmovdqu 224(%0), %%ymm7\n\t"
                    "vmovdqu 256(%0), %%ymm8\n\tvmovdqu 288(%0), %%ymm9\n\tvmovdqu 320(%0), %%ymm10\n\tvmovdqu 352(%0), %%ymm11\n\t"
                    "vmovdqu 384(%0), %%ymm12\n\tvmovdqu 416(%0), %%ymm13\n\tvmovdqu 448(%0), %%ymm14\n\tvmovdqu 480(%0), %%ymm15" : : "r"(values) : "memory");
            }
            seq_enter();
        }
        if (n % 16 == 0) for (uint64_t *m = (uint64_t *)(seq_area + SEQ_PAGE); m < (uint64_t *)(seq_area + 3 * SEQ_PAGE); m++) mix(5, *m);
        if (only == -2) { printf("sequence %d %016llx\n", n, (unsigned long long)digests[5]); digests[5] = 0; }
    }
    sigaction(SIGSEGV, &old[0], NULL); sigaction(SIGILL, &old[1], NULL); sigaction(SIGTRAP, &old[2], NULL);
    sigaltstack(&old_stack, NULL);
    munmap(seq_code, SEQ_CODE + SEQ_AREA);
}

static void all_sequences(int only) {
    random_sequences(0, 20000, only);
    seq_more = 1;
    random_sequences(20000, 20000, only);
    seq_more = 2;   // needs a host with ADX
    random_sequences(40000, 20000, only);
    seq_more = 3; seq_vectors = 1;
    random_sequences(60000, 40000, only);
    seq_more = 4; seq_vectors = 0;
    random_sequences(100000, 28000, only);
}

// ADCX and ADOX add with the carry in CF or OF and change no other flag; MULX
// changes none. With ADX, OpenSSL does RSA with them.
#define ADX(bits, insn, suffix, bit, form, constraint) do {                       \
        uint##bits##_t r_ = (uint##bits##_t)a, m_ = (uint##bits##_t)b; uint64_t f_ = in;  \
        __asm__("pushq %1\n\tpopfq\n\t" insn suffix " %2, %0\n\tpushfq\n\tpopq %1" : "+&r"(r_), "+&r"(f_) : constraint(m_) : "cc"); \
        unsigned __int128 sum_ = (unsigned __int128)(uint##bits##_t)a + m_ + ((in >> bit) & 1);  \
        expect(insn suffix " " form, in, r_, (uint##bits##_t)sum_);               \
        expect(insn suffix " " form " flags", in, f_ & 0x8d5, (in & 0x8d5 & ~(1ull << bit)) | (uint64_t)((sum_ >> bits) & 1) << bit); \
    } while (0)
static void adx_round(void) {
    static const uint16_t bits[] = {1, 4, 0x10, 0x40, 0x80, 0x800};
    uint64_t a = operand(), b = operand(), pick = rnd(), in = 0x202;
    for (int n = 0; n < 6; n++) if (pick >> n & 1) in |= bits[n];
    ADX(64, "adcx", "q", 0, "reg", "r"); ADX(64, "adcx", "q", 0, "mem", "m");
    ADX(64, "adox", "q", 11, "reg", "r"); ADX(64, "adox", "q", 11, "mem", "m");
    ADX(32, "adcx", "l", 0, "reg", "r"); ADX(32, "adcx", "l", 0, "mem", "m");
    ADX(32, "adox", "l", 11, "reg", "r"); ADX(32, "adox", "l", 11, "mem", "m");
    uint64_t lo, hi, f = in; unsigned __int128 p = (unsigned __int128)a * b;
    __asm__("pushq %2\n\tpopfq\n\tmulxq %4, %0, %1\n\tpushfq\n\tpopq %2" : "=&r"(lo), "=&r"(hi), "+&r"(f) : "d"(a), "rm"(b) : "cc");
    expect("mulxq low", in, lo, (uint64_t)p); expect("mulxq high", in, hi, (uint64_t)(p >> 64)); expect("mulxq flags", in, f & 0x8d5, in & 0x8d5);
    uint32_t l, h; uint64_t q = (uint64_t)(uint32_t)a * (uint32_t)b;
    __asm__("mulxl %3, %0, %1" : "=&r"(l), "=&r"(h) : "d"((uint32_t)a), "rm"((uint32_t)b));
    expect("mulxl low", in, l, (uint32_t)q); expect("mulxl high", in, h, q >> 32);
    __asm__("mulxq %2, %0, %0" : "=&r"(hi) : "d"(a), "r"(b)); // one destination: the high half
    expect("mulxq same", in, hi, (uint64_t)(p >> 64));
    // A row of a product as OpenSSL adds it: two carry chains at a time.
    uint64_t x[4], y[5], w[5]; for (int n = 0; n < 4; n++) x[n] = operand();
    for (int n = 0; n < 5; n++) w[n] = y[n] = operand();
    unsigned __int128 c = 0;
    for (int n = 0; n < 4; n++) { c += (unsigned __int128)x[n] * a + w[n]; w[n] = (uint64_t)c; c >>= 64; }
    w[4] += (uint64_t)c;
    __asm__("xorl %%eax, %%eax\n\t"
            "mulxq (%0), %%r8, %%r9\n\tadcxq (%1), %%r8\n\tmovq %%r8, (%1)\n\tadoxq 8(%1), %%r9\n\t"
            "mulxq 8(%0), %%r8, %%r10\n\tadcxq %%r9, %%r8\n\tmovq %%r8, 8(%1)\n\tadoxq 16(%1), %%r10\n\t"
            "mulxq 16(%0), %%r8, %%r9\n\tadcxq %%r10, %%r8\n\tmovq %%r8, 16(%1)\n\tadoxq 24(%1), %%r9\n\t"
            "mulxq 24(%0), %%r8, %%r10\n\tadcxq %%r9, %%r8\n\tmovq %%r8, 24(%1)\n\tadoxq 32(%1), %%r10\n\t"
            "adcxq %%rax, %%r10\n\tmovq %%r10, 32(%1)"
            : : "r"(x), "r"(y), "d"(a) : "rax", "r8", "r9", "r10", "cc", "memory");
    for (int n = 0; n < 5; n++) expect("mulx/adcx/adox chain", (uint64_t)n, y[n], w[n]);
}
// A product of large numbers with loops: the carry has to survive DEC and LEA.
static void row_round(void) {
    uint64_t x[8], y[9], w[9], m = operand(), q; long n = 1 + rnd() % 8, k = n; unsigned __int128 c = 0;
    for (int i = 0; i < 8; i++) x[i] = operand();
    for (int i = 0; i < 9; i++) w[i] = y[i] = operand();
    uint64_t *to = y, *from = x, high = 0;
    for (int i = 0; i < n; i++) { c += (unsigned __int128)x[i] * m + w[i]; w[i] = (uint64_t)c; c >>= 64; }
    __asm__("1:\n\tmovq (%0), %%rax\n\tmulq %4\n\taddq %3, %%rax\n\tadcq $0, %%rdx\n\taddq %%rax, (%1)\n\tadcq $0, %%rdx\n\t"
            "movq %%rdx, %3\n\tleaq 8(%0), %0\n\tleaq 8(%1), %1\n\tdecq %2\n\tjnz 1b"
            : "+r"(from), "+r"(to), "+r"(k), "+&r"(high) : "r"(m) : "rax", "rdx", "cc", "memory");
    for (int i = 0; i < n; i++) expect("mul/adc row", (uint64_t)i, y[i], w[i]);
    expect("mul/adc row high", (uint64_t)n, high, (uint64_t)c);
    for (int sub = 0; sub < 2; sub++) {
        uint64_t carry = 0;
        for (int i = 0; i < n; i++) {
            c = sub ? (unsigned __int128)w[i] - x[i] - carry : (unsigned __int128)w[i] + x[i] + carry;
            w[i] = (uint64_t)c; carry = (uint64_t)(c >> 64) & 1;
        }
        to = y; from = x; k = n;
#define ROW(insn) __asm__("clc\n1:\n\tmovq (%0), %%rax\n\t" insn " %%rax, (%1)\n\tleaq 8(%0), %0\n\tleaq 8(%1), %1\n\tdecq %2\n\tjnz 1b\n\tsbbq %3, %3" \
            : "+r"(from), "+r"(to), "+r"(k), "=&r"(q) : : "rax", "cc", "memory")
        if (sub) ROW("sbbq"); else ROW("adcq");
        for (int i = 0; i < n; i++) expect(sub ? "sbb row" : "adc row", (uint64_t)i, y[i], w[i]);
        expect("carry of the row", (uint64_t)n, q, 0 - carry);
    }
}
// Is ADX reported? OpenSSL looks here too.
static void adx_checks(void) {
    uint32_t a = 7, b = 0, c = 0, d = 0;
    __asm__("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (!(b >> 19 & 1)) { printf("no ADX\n"); return; }
    for (int n = 0; n < 2000; n++) adx_round();
}

int main(int argc, char **argv) {
    // To find a difference: "all" prints a digest after each sequence, a number shows that one.
    if (argc > 1 && ! strcmp(argv[1], "vectors")) {   // that many vector sequences, a digest for each
        seq_more = 3; seq_vectors = 1; random_sequences(60000, atoi(argv[2]), -2); return 0;
    }
    if (argc > 1 && ! strcmp(argv[1], "more")) {      // the same with 8 and 16 bits and memory
        seq_more = 1; random_sequences(60000, atoi(argv[2]), -2); return 0;
    }
    if (argc > 1 && ! strcmp(argv[1], "show")) {   // these sequences
        for (int i = 2; i < argc; i++) seq_list[atoi(argv[i]) / 8] |= 1 << atoi(argv[i]) % 8;
        all_sequences(-3); return 0;
    }
    if (argc > 1) { all_sequences(strcmp(argv[1], "all") ? atoi(argv[1]) : -2); return 0; }
    static const uint64_t values[] = {0x8000000000000001ull, 0xfedcba9876543210ull, 0x7fffffffffffffffull};
    static const uint64_t counts[] = {0, 1, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 255, 1ull << 32, ~0ull};
    for (unsigned v = 0; v < 3; v++) {
        for (unsigned c = 0; c < sizeof counts / sizeof *counts; c++) {
            t_psrlq(values[v], counts[c]); t_psllq(values[v], counts[c]);
            t_psrld(values[v], counts[c]); t_pslld(values[v], counts[c]);
            t_psrad(values[v], counts[c]); t_psrlw(values[v], counts[c]);
            t_psraw(values[v], counts[c]);
            avx2_shifts(values[v], counts[c]);
        }
        imm_shifts(values[v]);
    }
    movs_checks();
    page_split_check();
    fetch_faults();
    single_steps();
    self_modifying();
    push_over_code();
    for (int n = 0; n < 5000; n++) row_round();
    adx_checks();
    for (int i = 0; i < 200000; i++) integer_round();
    for (int i = 0; i < 100000; i++) bit_round();
    uint8_t *area = mmap(NULL, 6 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) { perror("mmap"); exit(2); }
    for (int i = 0; i < 6 * 4096; i++) area[i] = (uint8_t)rnd();
    for (int i = 0; i < 50000; i++) memory_round(area);
    for (int i = 0; i < 20000; i++) vector_round();
    state = 88172645463325252ull;
    all_sequences(-1);
    // tools/cpu-correctness.mjs compares this line with the host's.
    printf("digest mul/div %016llx crc32 %016llx vector %016llx bits %016llx memory %016llx sequences %016llx\n", (unsigned long long)digests[0],
           (unsigned long long)digests[1], (unsigned long long)digests[2], (unsigned long long)digests[3], (unsigned long long)digests[4],
           (unsigned long long)digests[5]);
    printf("%u of %u checks failed\n", failures, checks);
    return failures != 0;
}
