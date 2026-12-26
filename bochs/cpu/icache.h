/////////////////////////////////////////////////////////////////////////
// $Id$
/////////////////////////////////////////////////////////////////////////
//
//   Copyright (c) 2007-2015 Stanislav Shwartsman
//          Written by Stanislav Shwartsman [sshwarts at sourceforge net]
//
//  This library is free software; you can redistribute it and/or
//  modify it under the terms of the GNU Lesser General Public
//  License as published by the Free Software Foundation; either
//  version 2 of the License, or (at your option) any later version.
//
//  This library is distributed in the hope that it will be useful,
//  but WITHOUT ANY WARRANTY; without even the implied warranty of
//  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
//  Lesser General Public License for more details.
//
//  You should have received a copy of the GNU Lesser General Public
//  License along with this library; if not, write to the Free Software
//  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA B 02110-1301 USA
//
/////////////////////////////////////////////////////////////////////////

#ifndef BX_ICACHE_H
#define BX_ICACHE_H

extern void handleSMC(bx_phy_address pAddr, Bit32u mask);

class bxPageWriteStampTable
{
  const Bit32u PHY_MEM_PAGES = 1024*1024;
  Bit32u *fineGranularityMapping;

public:
  bxPageWriteStampTable() {
    fineGranularityMapping = new Bit32u[PHY_MEM_PAGES];
    resetWriteStamps();
  }
 ~bxPageWriteStampTable() { delete [] fineGranularityMapping; }

  const Bit32u *mapping() const { return fineGranularityMapping; }

  BX_CPP_INLINE static Bit32u hash(bx_phy_address pAddr) {
    // can share writeStamps between multiple pages if >32 bit phy address
    return ((Bit32u) pAddr) >> 12;
  }

  BX_CPP_INLINE Bit32u getFineGranularityMapping(bx_phy_address pAddr) const
  {
    return fineGranularityMapping[hash(pAddr)];
  }

  BX_CPP_INLINE void markICache(bx_phy_address pAddr, unsigned len)
  {
    Bit32u mask  = 1 << (PAGE_OFFSET((Bit32u) pAddr) >> 7);
           mask |= 1 << (PAGE_OFFSET((Bit32u) pAddr + len - 1) >> 7);

    fineGranularityMapping[hash(pAddr)] |= mask;
  }

  BX_CPP_INLINE void markICacheMask(bx_phy_address pAddr, Bit32u mask)
  {
    fineGranularityMapping[hash(pAddr)] |= mask;
  }

  // whole page is being altered
  BX_CPP_INLINE void decWriteStamp(bx_phy_address pAddr)
  {
    Bit32u index = hash(pAddr);

    if (fineGranularityMapping[index]) {
      handleSMC(pAddr, 0xffffffff); // one of the CPUs might be running trace from this page
      fineGranularityMapping[index] = 0;
    }
  }

  // assumption: write does not split 4K page
  BX_CPP_INLINE void decWriteStamp(bx_phy_address pAddr, unsigned len)
  {
    Bit32u index = hash(pAddr);

    if (fineGranularityMapping[index]) {
       Bit32u mask  = 1 << (PAGE_OFFSET((Bit32u) pAddr) >> 7);
              mask |= 1 << (PAGE_OFFSET((Bit32u) pAddr + len - 1) >> 7);

       if (fineGranularityMapping[index] & mask) {
          // one of the CPUs might be running trace from this page
          handleSMC(pAddr, mask);
          fineGranularityMapping[index] &= ~mask;
       }
    }
  }

  BX_CPP_INLINE void resetWriteStamps(void);
};

BX_CPP_INLINE void bxPageWriteStampTable::resetWriteStamps(void)
{
  for (Bit32u i=0; i<PHY_MEM_PAGES; i++) {
    fineGranularityMapping[i] = 0;
  }
}

extern bxPageWriteStampTable pageWriteStampTable;

#if BX_SUPPORT_SMP == 0
// A link belongs to the decoded code of a page, so with the page at two
// addresses it could lead on from one to what follows the other. This finds
// such pages when the ITLB learns an address: where each physical page was put
// last, without the low 12 bits in 36 bits, and a count of ITLB flushes, or
// TD_CODE_GLOBAL for an entry that a flush can leave. From then on, until the
// ITLB has none of these entries any more, prefetch() looks at each page that
// it enters, and all links break when one changes its address.
extern Bit64u td_code_at[1 << 20];
extern Bit32u td_code_flushes;
extern Bit32u td_code_twice; // 1: until the next flush, 2: until one of all entries
#define TD_CODE_GLOBAL 0xfffffff
void td_code_learned(bx_address laddr, bx_phy_address ppf, const bx_TLB_entry *entry);
void td_code_entered(bx_address laddr, bx_phy_address ppf);
// Can code have run at this address since the last ITLB flush? Most of the
// pages that INVLPG is for have data, and then the links can stay.
bool td_code_seen(bx_address laddr);
void td_code_flushed(bool all);
#endif

// The WASM build can trade a larger direct-mapped index for fewer
// collisions. handleSMC scans an aligned 4 KiB page of entries.
#ifdef TD_ICACHE_ENTRIES
#if TD_ICACHE_ENTRIES < 4096 || (TD_ICACHE_ENTRIES & (TD_ICACHE_ENTRIES - 1))
#error "TD_ICACHE_ENTRIES must be a power of two and at least 4096"
#endif
#define BxICacheEntries TD_ICACHE_ENTRIES
#else
#define BxICacheEntries (64 * 1024)
#endif
// Decoded instructions of all traces. Everything is dropped when it is full.
#ifdef TD_ICACHE_POOL
#define BxICacheMemPool TD_ICACHE_POOL
#else
#define BxICacheMemPool (576 * 1024)
#endif

#if defined(__EMSCRIPTEN__) && TD_TRACE_STATS
extern Bit64u td_pool_flushes;
#endif

struct bxICacheEntry_c
{
  bx_phy_address pAddr; // Physical address of the instruction
  Bit32u traceMask;

  Bit32u tlen;          // Trace length in instructions
  bxInstruction_c *i;
};

#define BX_MAX_TRACE_LENGTH 32

#if TD_JIT
extern Bit8u td_jit_pages[];
extern Bit32u td_jit_flushes; // of all decoded code
Bit32u td_jit_restart_links(void);
#endif

static const bx_phy_address BX_ICACHE_INVALID_PHY_ADDRESS = bx_phy_address(-1);

BX_CPP_INLINE void flushSMC(bxICacheEntry_c *e)
{
  if (e->pAddr != BX_ICACHE_INVALID_PHY_ADDRESS) {
    e->pAddr = BX_ICACHE_INVALID_PHY_ADDRESS;
#if BX_SUPPORT_HANDLERS_CHAINING_SPEEDUPS
    extern void genDummyICacheEntry(bxInstruction_c *i);
//  for (unsigned instr=0;instr < e->tlen; instr++)
//    genDummyICacheEntry(e->i + instr);
    genDummyICacheEntry(e->i);
#endif
  }
}

// The traces found last, close together. The entries are spread over the whole
// index, one place per byte of guest code, so that nearly each one that is not
// in use all the time has to come from memory.
#define BX_ICACHE_RECENT (64 * 1024) /* not fewer: see recent */

class BOCHSAPI bxICache_c {
public:
  bxICacheEntry_c entry[BxICacheEntries];
  bxInstruction_c mpool[BxICacheMemPool];
  unsigned mpindex;

  // The place holds the rest of the address: bits 2 to 15.
  struct Recent {
    Bit32u tag; // address bits 16 to 39, fetchModeMask in 6 bits, address bits 0 and 1
    bxInstruction_c *i; // or NULL
  } recent[BX_ICACHE_RECENT];

  // One bit for each address, set when a trace starts there. While code is
  // decoded, each instruction asks for a trace at the next one, and nearly
  // always there is none.
  Bit32u starts[BxICacheEntries / 32];

  Bit32u traceLinkTimeStamp;

#define BX_ICACHE_PAGE_SPLIT_ENTRIES 8 /* must be power of two */
  struct pageSplitEntryIndex {
    bx_phy_address ppf; // Physical address of 2nd page of the trace
    bxICacheEntry_c *e; // Pointer to icache entry
  } pageSplitIndex[BX_ICACHE_PAGE_SPLIT_ENTRIES];
  int nextPageSplitIndex;

public:
  bxICache_c() { traceLinkTimeStamp = 0; flushICacheEntries(); }

  BX_CPP_INLINE static unsigned hash(bx_phy_address pAddr, unsigned fetchModeMask)
  {
//  return ((pAddr + (pAddr << 2) + (pAddr>>6)) & (BxICacheEntries-1)) ^ fetchModeMask;
    return ((pAddr) & (BxICacheEntries-1)) ^ fetchModeMask;
  }

  BX_CPP_INLINE void alloc_trace(bxICacheEntry_c *e)
  {
    // took +1 garbend for instruction chaining speedup (end-of-trace opcode)
    if ((mpindex + BX_MAX_TRACE_LENGTH + 1) > BxICacheMemPool) {
#if defined(__EMSCRIPTEN__) && TD_TRACE_STATS
      td_pool_flushes++;
#endif
      flushICacheEntries();
    }
    e->i = &mpool[mpindex];
    e->tlen = 0;
  }

  BX_CPP_INLINE void commit_trace(unsigned len) { mpindex += len; }

  BX_CPP_INLINE void commit_page_split_trace(bx_phy_address paddr, bxICacheEntry_c *e)
  {
    mpindex += e->tlen;

    // register page split entry
    if (pageSplitIndex[nextPageSplitIndex].ppf != BX_ICACHE_INVALID_PHY_ADDRESS) {
      forget(pageSplitIndex[nextPageSplitIndex].e);
      pageSplitIndex[nextPageSplitIndex].e->pAddr = BX_ICACHE_INVALID_PHY_ADDRESS;
    }

    pageSplitIndex[nextPageSplitIndex].ppf = paddr;
    pageSplitIndex[nextPageSplitIndex].e = e;

    nextPageSplitIndex = (nextPageSplitIndex+1) & (BX_ICACHE_PAGE_SPLIT_ENTRIES-1);
  }

  BX_CPP_INLINE void handleSMC(bx_phy_address pAddr, Bit32u mask);

  BX_CPP_INLINE void flushICacheEntries(void);
  BX_CPP_INLINE void invalidatePageSplitICacheEntries(void);

  BX_CPP_INLINE bxICacheEntry_c* get_entry(bx_phy_address pAddr, unsigned fetchModeMask)
  {
    return &(entry[hash(pAddr, fetchModeMask)]);
  }

  // A trace whose place is taken by another one goes to a second place. With
  // about 100,000 traces in 2^20 places, 5% would push each other out all the time
  // otherwise. It is in the same 128 entries, where handleSMC looks, and never
  // the place of the same address with another fetchModeMask, which has 6 bits.
  // It is odd for the many traces at multiples of 16. driver.cjs knows it too.
  BX_CPP_INLINE bxICacheEntry_c* second(bxICacheEntry_c *e) { return &entry[(e - entry) ^ 65]; }

  // The place for a new trace. find_entry() has not found one for this address.
  BX_CPP_INLINE bxICacheEntry_c* new_entry(bx_phy_address pAddr, unsigned fetchModeMask)
  {
    bxICacheEntry_c* e = get_entry(pAddr, fetchModeMask);
    if (e->pAddr == BX_ICACHE_INVALID_PHY_ADDRESS || e->pAddr == pAddr) return e;
    return second(e);
  }

  BX_CPP_INLINE bxICacheEntry_c* find_entry(bx_phy_address pAddr, unsigned fetchModeMask)
  {
    bxICacheEntry_c* e = get_entry(pAddr, fetchModeMask);
    if (e->pAddr == pAddr) return e;
    e = second(e);
    return e->pAddr == pAddr ? e : NULL;
  }

  BX_CPP_INLINE void started(bx_phy_address pAddr)
  {
    starts[(pAddr & (BxICacheEntries-1)) >> 5] |= 1 << (pAddr & 31);
  }
  BX_CPP_INLINE bool canStart(bx_phy_address pAddr) const
  {
    return (starts[(pAddr & (BxICacheEntries-1)) >> 5] >> (pAddr & 31)) & 1;
  }

  BX_CPP_INLINE Recent& recentOf(bx_phy_address pAddr)
  {
    return recent[((Bit32u) (pAddr >> 2) + (Bit32u) (pAddr >> 16) * 0x9e35) & (BX_ICACHE_RECENT-1)];
  }
  BX_CPP_INLINE static Bit32u recentTag(bx_phy_address pAddr, unsigned fetchModeMask)
  {
    return (Bit32u) (pAddr >> 16) << 8 | fetchModeMask << 2 | ((Bit32u) pAddr & 3);
  }

  // The start of the trace at this address, or NULL.
  BX_CPP_INLINE bxInstruction_c* find_trace(bx_phy_address pAddr, unsigned fetchModeMask)
  {
    Recent &r = recentOf(pAddr);
    Bit32u tag = recentTag(pAddr, fetchModeMask);
    if (r.tag == tag && r.i != NULL) return r.i;
    if (! canStart(pAddr)) return NULL;
    bxICacheEntry_c* e = find_entry(pAddr, fetchModeMask);
    if (e == NULL) return NULL;
    // two places in the index can have the same tag only above 1 TB
    if (pAddr >> 40 == 0) { r.tag = tag; r.i = e->i; }
    return e->i;
  }

  // Before an entry becomes invalid or gets another trace.
  BX_CPP_INLINE void forget(const bxICacheEntry_c *e)
  {
    Recent &r = recentOf(e->pAddr);
    if (((r.tag ^ recentTag(e->pAddr, 0)) & ~(63 << 2)) == 0) r.i = NULL;
  }

  // flushSMC() for an entry of this cache
  BX_CPP_INLINE void drop(bxICacheEntry_c *e)
  {
    forget(e);
    flushSMC(e);
  }

  BX_CPP_INLINE bool breakLinks()
  {
    // Entries are found by the physical address of their first page only, and
    // the second page might be mapped elsewhere now.
    invalidatePageSplitICacheEntries();

    // break all links bewteen traces
    if (++traceLinkTimeStamp == 0xffffffff) {
      flushICacheEntries();
      return true;
    }
    return false;
  }
};

BX_CPP_INLINE void bxICache_c::flushICacheEntries(void)
{
  bxICacheEntry_c* e = entry;
  unsigned i;

  for (i=0; i<BxICacheEntries; i++, e++) {
    e->pAddr = BX_ICACHE_INVALID_PHY_ADDRESS;
    e->traceMask = 0;
  }

  nextPageSplitIndex = 0;
  for (i=0;i<BX_ICACHE_PAGE_SPLIT_ENTRIES;i++)
    pageSplitIndex[i].ppf = BX_ICACHE_INVALID_PHY_ADDRESS;

  mpindex = 0;
  memset((void *) recent, 0, sizeof(recent));
  memset((void *) starts, 0, sizeof(starts));

#if TD_JIT
  // Branches of compiled regions stay, so their links have to expire. The host
  // frees all regions and starts over long before the stamps are used up.
  td_jit_flushes++;
  traceLinkTimeStamp = traceLinkTimeStamp < 0xfffffff0 ? traceLinkTimeStamp + 1 : td_jit_restart_links();
#else
  traceLinkTimeStamp = 0;
#endif
}

BX_CPP_INLINE void bxICache_c::handleSMC(bx_phy_address pAddr, Bit32u mask)
{
  Bit32u pAddrIndex = bxPageWriteStampTable::hash(pAddr);

  // break all links bewteen traces
  if (breakLinks()) return;

  // Need to invalidate all traces in the trace cache that might include an
  // instruction that was modified.  But this is not enough, it is possible
  // that some another trace is linked into  invalidated trace and it won't
  // be invalidated. In order to solve this issue  replace all instructions
  // from the invalidated trace with dummy EndOfTrace opcodes.

  // Another corner case that has to be handled - pageWriteStampTable wrap.
  // Multiple physical addresses could be mapped into single pageWriteStampTable
  // entry and all of them have to be invalidated here now.

  if (mask & 0x1) {
    // the store touched 1st cache line in the page, check for
    // page split traces to invalidate.
    for (unsigned i=0;i<BX_ICACHE_PAGE_SPLIT_ENTRIES;i++) {
      if (pageSplitIndex[i].ppf != BX_ICACHE_INVALID_PHY_ADDRESS) {
        if (pAddrIndex == bxPageWriteStampTable::hash(pageSplitIndex[i].ppf)) {
          pageSplitIndex[i].ppf = BX_ICACHE_INVALID_PHY_ADDRESS;
          drop(pageSplitIndex[i].e);
        }
      }
    }
  }

  bxICacheEntry_c *e = get_entry(LPFOf(pAddr), 0);

#if TD_JIT
  // A trace that starts a compiled region has the lines of all its code in
  // the mask, also lines before the start of the trace.
  if (td_jit_pages[pAddrIndex & 0xffff]) {
    for (unsigned index=0; index < 4096; index++, e++)
      if (pAddrIndex == bxPageWriteStampTable::hash(e->pAddr) && (e->traceMask & mask) != 0)
        drop(e);
    return;
  }
#endif

  // go over 32 "cache lines" of 128 byte each
  for (unsigned n=0; n < 32; n++) {
    Bit32u line_mask = (1 << n);
    if (line_mask > mask) break;
    for (unsigned index=0; index < 128; index++, e++) {
      if (pAddrIndex == bxPageWriteStampTable::hash(e->pAddr) && (e->traceMask & mask) != 0) {
        drop(e);
      }
    }
  }
}

BX_CPP_INLINE void bxICache_c::invalidatePageSplitICacheEntries(void)
{
  for (unsigned i=0;i<BX_ICACHE_PAGE_SPLIT_ENTRIES;i++) {
    if (pageSplitIndex[i].ppf != BX_ICACHE_INVALID_PHY_ADDRESS) {
      pageSplitIndex[i].ppf = BX_ICACHE_INVALID_PHY_ADDRESS;
      drop(pageSplitIndex[i].e);
    }
  }
  nextPageSplitIndex = 0;
}

extern void flushICaches(void);

#endif
