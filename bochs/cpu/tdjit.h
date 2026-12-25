/////////////////////////////////////////////////////////////////////////
// Compiled regions (tinydock), built with TD_JIT=1. Without a host that
// translates, nothing here does more than take samples.
//
// The host (tinydock/jit/) reads decoded traces from memory, writes a
// WebAssembly function for a region of one code page, and puts it in the
// function table. attach() makes it the handler of the first instruction of
// the trace that starts the region. Links, merging and invalidation of traces
// then work as before. The trace's mask covers all code of the region, so a
// store to any of it drops the trace.
//
// A region is known by the physical address and the bytes of its code, and is
// attached again when that code is decoded again.
/////////////////////////////////////////////////////////////////////////
#ifndef BX_TDJIT_H
#define BX_TDJIT_H

#if TD_JIT
extern Bit8u td_jit_pages[];  // physical pages that have a region, hashed
#define TD_JIT_PAGES (1 << 16)
#define TD_JIT_PAGE(pAddr) td_jit_pages[((Bit32u) ((pAddr) >> 12)) & (TD_JIT_PAGES - 1)]
extern Bit32u td_jit_first_function;
void td_jit_decoded(bxICacheEntry_c *entry, const Bit8u *page);
void td_jit_sample(void);
extern Bit8u td_jit_dispatches;
struct TdFault {};
extern bool td_jit_trying;
extern bool td_jit_running;  // there is a host that translates
extern Bit32u td_jit_depth; // calls of compiled code that wait
// A sample at the next dispatch of cpu_loop. After a jump to another page only
// cpu_loop knows the physical address: a sample taken right there is lost.
#define TD_JIT_SAMPLE_NEXT() (td_jit_dispatches = 0xff)
#endif

#endif
