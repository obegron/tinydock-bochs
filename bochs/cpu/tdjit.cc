// Compiled regions, see tdjit.h.
#define NEED_CPU_REG_SHORTCUTS 1
#include "bochs.h"
#include "cpu.h"
#include "pc_system.h"
#include "memory/memory-bochs.h"
#include "decoder/ia_opcodes.h"
#include "tdjit.h"

#if TD_JIT
#include <emscripten/emscripten.h>
#include <stddef.h>

extern void genDummyICacheEntry(bxInstruction_c *i);
extern void ungroupInstruction(bxInstruction_c *i);

Bit8u td_jit_pages[TD_JIT_PAGES];
Bit32u td_jit_first_function = 0xffffffff;
Bit32u td_jit_flushes;
static bool td_jit_enabled = true;
bool td_jit_running;
extern void flushICaches(void);

struct TdRegion {
  Bit64u pAddr;
  Bit32u mode;          // fetchModeMask
  Bit32u mask;          // 128-byte lines of the page
  BxExecutePtr_tR function;
  Bit8u *code;          // ranges: Bit16u offset, Bit16u length, bytes; length 0 ends
  TdRegion *next;
  Bit32u attached;
};
static const Bit32u HEADS = 1 << 14;
static TdRegion *heads[HEADS];
static Bit32u headOf(Bit64u pAddr) { return (Bit32u) (pAddr ^ (pAddr >> 13)) & (HEADS - 1); }

static bool sameCode(const TdRegion *r, const Bit8u *page)
{
  for (const Bit8u *p = r->code; ; ) {
    unsigned at = p[0] | p[1] << 8, n = p[2] | p[3] << 8;
    if (! n) return true;
    if (memcmp(page + at, p + 4, n)) return false;
    p += 4 + n;
  }
}

static bool attach(TdRegion *r, bxICacheEntry_c *entry)
{
  // Not in place of a handler that raises an exception for the current mode:
  // ungroupInstruction() would not know that later.
  BxExecutePtr_tR first = entry->i->execute1;
  if (first == &BX_CPU_C::BxNoSSE || first == &BX_CPU_C::BxNoAVX) return false;
  // Outside of its group: how far that reaches differs each time it is decoded.
  ungroupInstruction(entry->i);
  entry->i->execute1 = r->function;
  entry->traceMask |= r->mask;
  pageWriteStampTable.markICacheMask(entry->pAddr, entry->traceMask);
#if BX_SUPPORT_SMP == 0
  if (PPFOf(entry->pAddr) == BX_CPU_THIS_PTR pAddrStackPage) BX_CPU_THIS_PTR invalidate_stack_cache();
#endif
  r->attached++;
  return true;
}

// Calls that compiled code made as real calls and that still wait: where each
// goes on. A RET to that place returns to it. cpu_loop() starts at 0 again.
Bit32u td_jit_depth;
static Bit64u waiting[32];

// For tests: translate every trace when it is decoded. 1: user code, 2: all.
static int td_jit_eager = 0;
// A place in the code: an address below 1 TB in 40 bits, then the mode.
#define TD_JIT_HIGH(pAddr) ((Bit32u) ((pAddr) >> 32) | BX_CPU_THIS_PTR fetchModeMask << 8)
EM_JS(void, td_jit_translate, (Bit32u low, Bit32u high), { Module.tdJitTranslate(low >>> 0, high >>> 0); });
extern "C" EMSCRIPTEN_KEEPALIVE void td_jit_set_eager(int level) { td_jit_eager = level; }
extern "C" EMSCRIPTEN_KEEPALIVE void td_jit_set_running(int on) { td_jit_running = on; }

static void decoded(bxICacheEntry_c *entry, const Bit8u *page);
// A trace was decoded. page is the host address of its page.
void td_jit_decoded(bxICacheEntry_c *entry, const Bit8u *page)
{
  if (TD_JIT_PAGE(entry->pAddr)) decoded(entry, page);
  if (td_jit_eager && td_jit_enabled && (Bit32u) entry->i->execute1 < td_jit_first_function &&
      BX_CPU_THIS_PTR long64_mode() && (td_jit_eager == 2 || CPL == 3) && ! BX_CPU_THIS_PTR async_event)
    td_jit_translate((Bit32u) entry->pAddr, TD_JIT_HIGH(entry->pAddr));
}

static void decoded(bxICacheEntry_c *entry, const Bit8u *page)
{
  if (! td_jit_enabled) return;
  for (TdRegion *r = heads[headOf(entry->pAddr)]; r; r = r->next)
    if (r->pAddr == entry->pAddr && r->mode == BX_CPU_THIS_PTR fetchModeMask && sameCode(r, page)) {
      attach(r, entry);
      return;
    }
}

// The trace at a guest address, for td_jit_dispatch(). It is as valid as a link
// between traces: until the next TLB flush or flush of the decoded code, and
// SMC ends the trace in its place.
extern const void *td_crc32c_tables(void); // crc32.cc
static struct { Bit64u tag; Bit32u stamp; bxInstruction_c *next; } jumps[4096];
// The stamps start at 0 again. Nothing may still have one from before.
Bit32u td_jit_restart_links(void) { memset(jumps, 0, sizeof(jumps)); return 0; }

// Every 1000 links and every 256 dispatches of cpu_loop: where the guest is.
// The host reads these between slices.
static const unsigned SAMPLES = 16384;
static struct { Bit32u low, high; } samples[SAMPLES];
static Bit32u sampleCount;
Bit8u td_jit_dispatches;
void td_jit_sample(void)
{
  bx_address biased = RIP + BX_CPU_THIS_PTR eipPageBias;
  if (sampleCount >= SAMPLES || biased >= BX_CPU_THIS_PTR eipPageWindowSize || ! BX_CPU_THIS_PTR long64_mode()) return;
  bx_phy_address pAddr = BX_CPU_THIS_PTR pAddrFetchPage + biased;
  if (pAddr >> 40) return;
  samples[sampleCount].low = (Bit32u) pAddr;
  samples[sampleCount++].high = TD_JIT_HIGH(pAddr);
}

extern "C" {
// Compiled code asks for the place of an operand when it is not a plain TLB hit.
// how: size, 256 write, 512 aligned. This fills the TLB. 0: the interpreter must
// run the instruction, as it can fault, crosses pages, is not in RAM or changes
// code. Nothing has happened then that the guest could see. With 1024 in how, right
// after such a 0: raises the page fault if that was the reason, and leaves 1.
EMSCRIPTEN_KEEPALIVE Bit32u td_jit_place(Bit64u laddr, Bit32u how)
{
  if (how & 1024) { // The region gave up. By a fault? Its registers are in memory now.
    if (! td_fault.pending || BX_CPU_THIS_PTR async_event) return 0;
    BX_CPU_THIS_PTR td_deliver();
    return 1;
  }
  td_fault.pending = false;
  Bit32u size = how & 255, offset = PAGE_OFFSET(laddr);
  bool write = how & 256;
  if (offset + size > 4096 || ! IsCanonical(laddr) || (how & 512 && laddr & (size - 1))) return 0;
  bx_TLB_entry *entry = BX_DTLB_ENTRY_OF(laddr, 0);
  if (BX_CPU_THIS_PTR td_try(entry, laddr, write ? BX_WRITE : BX_READ) == TD_FAULTED) return 0;
  if (entry->lpf != LPFOf(laddr) || BX_CPU_THIS_PTR async_event) return 0;
  if (write) {
    Bit32u lines = 1 << (offset >> 7) | 1 << ((offset + size - 1) >> 7);
    if (pageWriteStampTable.getFineGranularityMapping(entry->ppf) & lines) return 0;
  }
  return entry->hostPageAddr | offset;
}
EMSCRIPTEN_KEEPALIVE void td_jit_link(bxInstruction_c *i)
{
  BX_HANDLER_TAIL return BX_CPU_C::linkTrace(i);
}
// Go on at RIP, after a RET or an indirect jump.
EMSCRIPTEN_KEEPALIVE void td_jit_dispatch(bxInstruction_c *i)
{
  static Bit32u depth;
  if (BX_CPU_THIS_PTR async_event) return;
  if (! (++depth & 1023)) { TD_JIT_SAMPLE_NEXT(); return; }
  Bit32u delta = (Bit32u) (BX_CPU_THIS_PTR icount - BX_CPU_THIS_PTR icount_last_sync);
  if (delta >= bx_pc_system.getNumCpuTicksLeftNextEvent()) return;
  Bit32u stamp = BX_CPU_THIS_PTR iCache.traceLinkTimeStamp;
  // RIP is canonical. The mode can change without a flush: CR0.TS.
  Bit64u tag = RIP ^ ((Bit64u) USER_PL << 62) ^ ((Bit64u) BX_CPU_THIS_PTR fetchModeMask << 50);
  auto &jump = jumps[(RIP ^ (RIP >> 12)) & 4095];
  if (jump.tag == tag && jump.stamp == stamp && jump.next) {
    i = jump.next;
    BX_EXECUTE_INSTRUCTION(i);
  }
  bx_address biased = RIP + BX_CPU_THIS_PTR eipPageBias;
  if (biased >= BX_CPU_THIS_PTR eipPageWindowSize) {
    if (! BX_CPU_THIS_PTR prefetch(true)) return;
    if (BX_CPU_THIS_PTR async_event) return;
    biased = RIP + BX_CPU_THIS_PTR eipPageBias;
  }
  i = BX_CPU_THIS_PTR iCache.find_trace(BX_CPU_THIS_PTR pAddrFetchPage + biased, BX_CPU_THIS_PTR fetchModeMask);
  if (! i) return;
  jump.tag = tag; jump.stamp = BX_CPU_THIS_PTR iCache.traceLinkTimeStamp; jump.next = i;
  BX_EXECUTE_INSTRUCTION(i);
}
// All that the translator needs to know of the code reachable from pAddr in its
// page, copied, so that another thread can work on it while the guest runs on:
//   Bit32u bytes, traces, instructions, 0
//   traces       Bit16u offset, Bit16u length, Bit32u first instruction
//   instructions bxInstruction_c as decoded
//   handlers     Bit32u each: the usual handler outside of a group
//   page         4096 bytes of code
// flow: per opcode 1 conditional jump, 2 jump, 3 call, 4 leaves the page's flow,
// 5 indirect call. The code behind a call to another page belongs to the region.
static const unsigned COLLECT = 640;
static Bit8u flow[BX_IA_LAST + 1];
static struct {
  Bit32u bytes, traces, instructions, zero;
  Bit8u data[COLLECT * (8 + sizeof(bxInstruction_c) + 4) + 4096];
} collected;
EMSCRIPTEN_KEEPALIVE Bit8u *td_jit_flow(void) { return flow; }
EMSCRIPTEN_KEEPALIVE void *td_jit_collect(double address, Bit32u mode, Bit32u max)
{
  static struct { Bit16u offset, length; Bit32u first; } traces[COLLECT];
  static bxInstruction_c *starts[COLLECT];
  static Bit16u queue[4 * COLLECT];
  Bit8u seen[4096 / 8] = { 0 };
  Bit64u pAddr = (Bit64u) address, page = pAddr & ~(Bit64u) 0xfff;
  unsigned head = 0, tail = 0, count = 0, instructions = 0;
#define QUEUE(at) { unsigned q = (at); if (q < 4096 && tail < 4 * COLLECT && ! (seen[q >> 3] & 1 << (q & 7))) { seen[q >> 3] |= 1 << (q & 7); queue[tail++] = q; } }
  QUEUE((unsigned) (pAddr & 0xfff));
  while (head < tail && count < COLLECT && instructions < max) {
    unsigned offset = queue[head++];
    bxICacheEntry_c *entry = BX_CPU_THIS_PTR iCache.find_entry(page + offset, mode);
    if (! entry) { if (head == 1) return NULL; continue; }
    unsigned length = entry->tlen;
    if (instructions + length > COLLECT) break;
    traces[count].offset = offset; traces[count].length = length; traces[count].first = instructions;
    starts[count++] = entry->i; instructions += length;
    for (unsigned n = 0; n < length; n++) {
      const bxInstruction_c *i = entry->i + n;
      if (i->getIaOpcode() == BX_INSERTED_OPCODE) break;
      unsigned group = i->ilen(), own = ((const Bit8u *) i)[21], next = offset + (own ? own : group), kind = flow[i->getIaOpcode()];
      if (next > 4096) break;
      if (kind == 5 || (kind == 3 && (Bit32u) (offset + group + (Bit32s) i->Id()) >= 4096)) { QUEUE(next); break; }
      if (kind == 4) break;
      if (kind) QUEUE((Bit32u) (offset + group + (Bit32s) i->Id()));
      if (kind > 1) break;
      if (n + 1 == length || i[1].getIaOpcode() == BX_INSERTED_OPCODE) QUEUE(next);
      offset = next;
    }
  }
#undef QUEUE
  Bit8u *p = collected.data;
  memcpy(p, traces, 8 * count); p += 8 * count;
  for (unsigned t = 0; t < count; t++) { memcpy(p, starts[t], traces[t].length * sizeof(bxInstruction_c)); p += traces[t].length * sizeof(bxInstruction_c); }
  for (unsigned t = 0; t < count; t++)
    for (unsigned n = 0; n < traces[t].length; n++, p += 4) {
      bxInstruction_c one = starts[t][n];
      if (one.getIaOpcode() != BX_INSERTED_OPCODE) ungroupInstruction(&one);
      Bit32u handler = (Bit32u) one.execute1;
      memcpy(p, &handler, 4);
    }
  memcpy(p, BX_MEM(0)->getHostMemAddr(BX_CPU(0), (bx_phy_address) page, BX_READ), 4096); p += 4096;
  collected.traces = count; collected.instructions = instructions; collected.zero = 0;
  collected.bytes = p - (Bit8u *) &collected;
  return &collected;
}
// Copies of instructions that run alone: the handler returns after each.
// list: Bit32u place of the copy (64 bytes), then the instruction as collected.
EMSCRIPTEN_KEEPALIVE void td_jit_fill(const Bit8u *list, Bit32u count)
{
  while (count--) {
    bxInstruction_c *copy; memcpy(&copy, list, 4);
    memcpy((void *) copy, list + 4, sizeof(bxInstruction_c));
    ungroupInstruction(&copy[0]);
    genDummyICacheEntry(&copy[1]);
    list += 4 + sizeof(bxInstruction_c);
  }
}
// The region's function is in the table. code as in TdRegion, malloc'd. The
// guest may have changed the code since it was collected.
EMSCRIPTEN_KEEPALIVE int td_jit_add(double pAddr, Bit32u mode, Bit32u mask, Bit32u function, Bit8u *code)
{
  TdRegion *r = (TdRegion *) malloc(sizeof(TdRegion));
  r->pAddr = (Bit64u) pAddr; r->mode = mode; r->mask = mask; r->code = code; r->attached = 0;
  r->function = (BxExecutePtr_tR) function;
  if (function < td_jit_first_function) td_jit_first_function = function;
  Bit32u head = headOf(r->pAddr);
  r->next = heads[head]; heads[head] = r;
  TD_JIT_PAGE(r->pAddr) = 1;
  bxICacheEntry_c *entry = BX_CPU_THIS_PTR iCache.find_entry(r->pAddr, mode);
  if (! td_jit_enabled || ! entry) return 0;
  if (! sameCode(r, BX_MEM(0)->getHostMemAddr(BX_CPU(0), (bx_phy_address) (r->pAddr & ~(Bit64u) 0xfff), BX_READ))) return 0;
  return attach(r, entry);
}
// Stands in the table for a function that was freed. i started its region.
EMSCRIPTEN_KEEPALIVE void td_jit_pending(bxInstruction_c *i)
{
  bxInstruction_c one = *i;
  ungroupInstruction(&one);
  BxExecutePtr_tR usual = one.execute1;
  BX_HANDLER_TAIL return usual(i);
}
// Forget the region of this function. Its place in the table needs the stand-in,
// and can be used again after the next flush of all decoded code.
EMSCRIPTEN_KEEPALIVE void td_jit_remove(double pAddr, Bit32u function)
{
  for (TdRegion **at = &heads[headOf((Bit64u) pAddr)]; *at; at = &(*at)->next)
    if ((Bit32u) (*at)->function == function) {
      TdRegion *r = *at;
      *at = r->next;
      free(r->code); free(r);
      return;
    }
}
EMSCRIPTEN_KEEPALIVE void *td_jit_shrink(void *block, Bit32u size) { return realloc(block, size); }
EMSCRIPTEN_KEEPALIVE Bit32u td_jit_flush_count(void) { return td_jit_flushes; }
// For a snapshot, when all regions are removed: give the decoded code its usual
// handlers again, so that nothing in memory needs the added places of the table.
EMSCRIPTEN_KEEPALIVE void td_jit_clear(void)
{
  bxICache_c &cache = BX_CPU_THIS_PTR iCache;
  for (unsigned n = 0; n < cache.mpindex; n++)
    if ((Bit32u) cache.mpool[n].execute1 >= td_jit_first_function) ungroupInstruction(&cache.mpool[n]);
}
// When all regions are removed: count the stamps of links from 0 again.
EMSCRIPTEN_KEEPALIVE void td_jit_restart(void)
{
  BX_CPU_THIS_PTR iCache.traceLinkTimeStamp = 0xfffffff0;
  flushICaches();
}
// Attach the regions whose code is decoded and unchanged, or detach all.
EMSCRIPTEN_KEEPALIVE void td_jit_attach_all(int on)
{
  td_jit_enabled = on;
  // Everything is decoded again: with regions, or with the usual handlers.
  flushICaches();
}
EMSCRIPTEN_KEEPALIVE Bit32u *td_jit_samples(void) { return &samples[0].low; }
EMSCRIPTEN_KEEPALIVE Bit32u td_jit_take_samples(void) { Bit32u n = sampleCount; sampleCount = 0; return n; }
EMSCRIPTEN_KEEPALIVE const char *td_jit_opcode(int op)
{
  if (op < 0 || op >= BX_IA_LAST) return NULL;
  bxInstruction_c i; i.setIaOpcode(op);
  return i.getIaOpcodeNameShort();
}
// Where things are, in the order that jit.cjs names them.
EMSCRIPTEN_KEEPALIVE Bit32u *td_jit_layout(void)
{
  static Bit32u t[44];
  unsigned n = 0;
  BX_CPU_C *cpu = BX_CPU(0);
#define AT(field) t[n++] = (Bit32u) (void *) &cpu->field
  AT(gen_reg[0]); AT(gen_reg[BX_64BIT_REG_RIP]); AT(prev_rip); AT(icount); AT(icount_last_sync);
  AT(async_event); AT(oszapc.result); AT(oszapc.auxbits); AT(DTLB.entry[0]);
  AT(alignment_check_mask); AT(user_pl); AT(iCache.entry[0]); AT(iCache.mpool[0]);
  AT(fetchModeMask); AT(sregs[BX_SEG_REG_FS].cache.u.segment.base); AT(sregs[BX_SEG_REG_GS].cache.u.segment.base);
  t[n++] = (Bit32u) bx_pc_system_c::countdownAddress();
  t[n++] = (Bit32u) pageWriteStampTable.mapping();
  t[n++] = sizeof(bx_TLB_entry); t[n++] = BX_DTLB_SIZE;
  t[n++] = offsetof(bx_TLB_entry, ppf); t[n++] = offsetof(bx_TLB_entry, hostPageAddr); t[n++] = offsetof(bx_TLB_entry, accessBits);
  t[n++] = sizeof(bxInstruction_c); t[n++] = sizeof(bxICacheEntry_c); t[n++] = BxICacheEntries;
  t[n++] = BX_INSERTED_OPCODE; t[n++] = sizeof(Bit32u);
  t[n++] = BxICacheMemPool;
  AT(eipPageBias); AT(pAddrFetchPage); AT(vmm[0]); AT(iCache.traceLinkTimeStamp);
  t[n++] = (Bit32u) (void *) &jumps[0]; t[n++] = sizeof(jumps) / sizeof(jumps[0]);
  t[n++] = (Bit32u) td_crc32c_tables();
  // The CPU model decides how some bytes are decoded.
  Bit32u features = 0;
  for (Bit32u bits : cpu->ia_extensions_bitmask) features = (features ^ bits) * 0x01000193;
  t[n++] = features;
  t[n++] = (Bit32u) &td_jit_depth; t[n++] = (Bit32u) &waiting[0]; t[n++] = sizeof(waiting) / sizeof(waiting[0]);
  return t;
}
}
#endif
