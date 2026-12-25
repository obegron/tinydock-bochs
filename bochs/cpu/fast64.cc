/////////////////////////////////////////////////////////////////////////
// $Id$
/////////////////////////////////////////////////////////////////////////
//
//  Copyright (C) 2026  The Bochs Project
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
/////////////////////////////////////////////////////////////////////////

#define NEED_CPU_REG_SHORTCUTS 1
#include "bochs.h"
#include "cpu.h"
#include "decoder/ia_opcodes.h"
#include "decoder/fetchdecode.h"
#define LOG_THIS BX_CPU_THIS_PTR
#include "tdjit.h"

#if BX_SUPPORT_X86_64 && BX_SUPPORT_HANDLERS_CHAINING_SPEEDUPS

// Groups of common 64-bit instructions that share one update of RIP, prev_rip
// and icount. Those updates cost more than most of the instructions do.
//
// groupInstructions() goes over a new trace and gives neighbours that are
// listed here the handlers below. Within a group:
//
//   RIP       is the end of the group from the start, as ilen of its first
//             instruction says. A RIP-relative displacement is adjusted.
//   icount    is that of the first instruction, until the last one updates it
//             (last = true), or a branch is taken.
//   prev_rip  is updated together with icount, and is not to be used before.
//
// A fast handler does nothing that can fault or raise an event. If it cannot
// finish that way (TLB miss, page crossing, store to decoded code, ...), it has
// changed nothing yet and continues in a slow handler. That sets prev_rip and
// icount as if there was no group, and leaves the group if an event is due.
// It is separate so that the fast handler calls nothing and needs no frame.

#define BX_FAST BX_CPP_INLINE __attribute__((always_inline))
#define BX_SLOW __attribute__((noinline))
// Handlers with this also become the second half of a pair.
#define BX_HALF __attribute__((always_inline))

extern bxIAOpcodeTable BxOpcodesTable[];

#define GROUP_COMMIT(i) {                                                     \
  BX_CPU_THIS_PTR prev_rip = RIP;                                             \
  BX_CPU_THIS_PTR icount += (i)->groupIndex + 1;                              \
}

#define GROUP_NEXT(i, last) {                                                 \
  if (last) {                                                                 \
    GROUP_COMMIT(i);                                                          \
    ++i;                                                                      \
    BX_EXECUTE_INSTRUCTION(i);                                                \
  }                                                                           \
  ++i;                                                                        \
  BX_HANDLER_TAIL return BX_CPU_CALL_METHOD(i->execute1, (i));                \
}

// around everything that can fault or raise an event
#define GROUP_ENTER_SLOW(i) {                                                 \
  BX_CPU_THIS_PTR prev_rip = RIP - (i)->ilen();                               \
  BX_CPU_THIS_PTR icount += (i)->groupIndex;                                  \
}

#define GROUP_LEAVE_SLOW(i) {                                                 \
  if (BX_CPU_THIS_PTR async_event) {                                          \
    RIP = BX_CPU_THIS_PTR prev_rip + (i)->groupOwnLen;                        \
    BX_CPU_THIS_PTR prev_rip = RIP;                                           \
    BX_CPU_THIS_PTR icount++;                                                 \
    return;                                                                   \
  }                                                                           \
  BX_CPU_THIS_PTR icount -= (i)->groupIndex;                                  \
}

// ---- memory access

template <bool indexed> BX_FAST Bit64u group_address(const bxInstruction_c *i)
{
  Bit64u laddr = BX_READ_64BIT_REG(i->sibBase()) + (Bit64s) i->displ32s();
  if (indexed) laddr += BX_READ_64BIT_REG(i->sibIndex()) << i->sibScale();
  return laddr;
}

// An access that crosses a page looks up the entry of the second page and
// compares it with the first, so it never hits.
template <class T> BX_FAST bx_TLB_entry *group_lookup(Bit64u laddr)
{
  bx_TLB_entry *entry = BX_DTLB_ENTRY_OF(laddr, sizeof(T) - 1);
#if BX_SUPPORT_ALIGNMENT_CHECK
  bx_address lpf = AlignedAccessLPFOf(laddr, (sizeof(T) - 1) & BX_CPU_THIS_PTR alignment_check_mask);
#else
  bx_address lpf = LPFOf(laddr);
#endif
  return entry->lpf == lpf ? entry : NULL;
}

BX_FAST Bit64u host_read(const Bit64u *host) { return ReadHostQWordFromLittleEndian((Bit64u *) host); }
BX_FAST Bit32u host_read(const Bit32u *host) { return ReadHostDWordFromLittleEndian((Bit32u *) host); }
BX_FAST Bit8u host_read(const Bit8u *host) { return *host; }
BX_FAST void host_write(Bit64u *host, Bit64u value) { WriteHostQWordToLittleEndian(host, value); }
BX_FAST void host_write(Bit32u *host, Bit32u value) { WriteHostDWordToLittleEndian(host, value); }
BX_FAST void host_write(Bit8u *host, Bit8u value) { *host = value; }

BX_FAST void slow_read(unsigned seg, Bit64u laddr, Bit64u *value) { *value = BX_CPU_THIS_PTR read_linear_qword(seg, laddr); }
BX_FAST void slow_read(unsigned seg, Bit64u laddr, Bit32u *value) { *value = BX_CPU_THIS_PTR read_linear_dword(seg, laddr); }
BX_FAST void slow_read(unsigned seg, Bit64u laddr, Bit8u *value) { *value = BX_CPU_THIS_PTR read_linear_byte(seg, laddr); }
BX_FAST void slow_write(unsigned seg, Bit64u laddr, Bit64u value) { BX_CPU_THIS_PTR write_linear_qword(seg, laddr, value); }
BX_FAST void slow_write(unsigned seg, Bit64u laddr, Bit32u value) { BX_CPU_THIS_PTR write_linear_dword(seg, laddr, value); }
BX_FAST void slow_write(unsigned seg, Bit64u laddr, Bit8u value) { BX_CPU_THIS_PTR write_linear_byte(seg, laddr, value); }

// ---- the handlers. Op supplies what the instruction does.

template <class Op, bool last> BX_HALF void group_reg(bxInstruction_c *i)
{
  Op::run(i);
  GROUP_NEXT(i, last);
}

template <class Op, bool indexed, bool last> BX_HALF void group_lea(bxInstruction_c *i)
{
  Op::run(i, group_address<indexed>(i));
  GROUP_NEXT(i, last);
}

template <class Op, bool indexed, bool last> BX_SLOW void group_load_slow(bxInstruction_c *i)
{
  typename Op::type value;
  GROUP_ENTER_SLOW(i);
  slow_read(i->seg(), group_address<indexed>(i), &value);
  Op::use(i, value);
  GROUP_LEAVE_SLOW(i);
  GROUP_NEXT(i, last);
}

template <class Op, bool indexed, bool last> BX_HALF void group_load(bxInstruction_c *i)
{
  Bit64u laddr = group_address<indexed>(i);
  bx_TLB_entry *entry = group_lookup<typename Op::type>(laddr);
  if (entry == NULL || ! isReadOK(entry, USER_PL)) {
    BX_HANDLER_TAIL return group_load_slow<Op, indexed, last>(i);
  }
  Op::use(i, host_read((const typename Op::type *) (entry->hostPageAddr | PAGE_OFFSET(laddr))));
  GROUP_NEXT(i, last);
}

template <class Op, bool indexed, bool last> BX_SLOW void group_store_slow(bxInstruction_c *i)
{
  GROUP_ENTER_SLOW(i);
  slow_write(i->seg(), group_address<indexed>(i), (typename Op::type) Op::value(i));
  GROUP_LEAVE_SLOW(i);
  GROUP_NEXT(i, last);
}

template <class Op, bool indexed, bool last> BX_HALF void group_store(bxInstruction_c *i)
{
  Bit64u laddr = group_address<indexed>(i);
  bx_TLB_entry *entry = group_lookup<typename Op::type>(laddr);
  // a page with decoded code needs the checks of the slow path
  if (entry == NULL || ! isWriteOK(entry, USER_PL) || pageWriteStampTable.getFineGranularityMapping(entry->ppf)) {
    BX_HANDLER_TAIL return group_store_slow<Op, indexed, last>(i);
  }
  host_write((typename Op::type *) (entry->hostPageAddr | PAGE_OFFSET(laddr)), (typename Op::type) Op::value(i));
  GROUP_NEXT(i, last);
}

// Host address of a stack slot, or NULL when the slow path has to look.
BX_FAST Bit64u *group_stack(Bit64u offset)
{
  bx_address biased = offset + BX_CPU_THIS_PTR espPageBias;
  if (biased >= BX_CPU_THIS_PTR espPageWindowSize || BX_CPU_THIS_PTR espHostPtr == NULL) return NULL;
#if BX_SUPPORT_ALIGNMENT_CHECK
  if (BX_CPU_THIS_PTR alignment_check()) return NULL;
#endif
  return (Bit64u *) (BX_CPU_THIS_PTR espHostPtr + biased);
}

BX_FAST bool group_stack_has_code(void)
{
#if BX_SUPPORT_SMP == 0
  return BX_CPU_THIS_PTR espPageFineGranularityMapping != 0;
#else
  return true;
#endif
}

template <bool last> BX_SLOW void group_push_slow(bxInstruction_c *i)
{
  GROUP_ENTER_SLOW(i);
  BX_CPU_THIS_PTR push_64(BX_READ_64BIT_REG(i->dst()));
  GROUP_LEAVE_SLOW(i);
  GROUP_NEXT(i, last);
}

template <bool last> BX_HALF void group_push(bxInstruction_c *i)
{
  Bit64u *host = group_stack(RSP - 8);
  if (host == NULL || group_stack_has_code()) {
    BX_HANDLER_TAIL return group_push_slow<last>(i);
  }
  host_write(host, BX_READ_64BIT_REG(i->dst()));
  RSP -= 8;
  GROUP_NEXT(i, last);
}

template <bool last> BX_SLOW void group_pop_slow(bxInstruction_c *i)
{
  GROUP_ENTER_SLOW(i);
  BX_WRITE_64BIT_REG(i->dst(), BX_CPU_THIS_PTR pop_64());
  GROUP_LEAVE_SLOW(i);
  GROUP_NEXT(i, last);
}

template <bool last> BX_HALF void group_pop(bxInstruction_c *i)
{
  Bit64u *host = group_stack(RSP);
  if (host == NULL) {
    BX_HANDLER_TAIL return group_pop_slow<last>(i);
  }
  Bit64u value = host_read(host);
  RSP += 8;
  BX_WRITE_64BIT_REG(i->dst(), value); // after RSP, for POP RSP
  GROUP_NEXT(i, last);
}

// ---- branches

BX_SLOW void group_branch_fault(bxInstruction_c *i)
{
  GROUP_ENTER_SLOW(i);
  BX_ERROR(("%s: canonical RIP violation", i->getIaOpcodeNameShort()));
  BX_CPU_THIS_PTR exception(BX_GP_EXCEPTION, 0);
}

template <class Op, bool last> BX_HALF void group_branch(bxInstruction_c *i)
{
  if (Op::taken()) {
    Bit64u target = RIP + (Bit64s)(Bit32s) i->Id();
    if (! IsCanonical(target)) {
      BX_HANDLER_TAIL return group_branch_fault(i);
    }
    RIP = target;
    GROUP_COMMIT(i);
#if BX_ENABLE_TRACE_LINKING
    BX_HANDLER_TAIL return BX_CPU_C::linkTrace(i);
#else
    return;
#endif
  }
  GROUP_NEXT(i, last);
}

// CALL and RET end a trace, so they are last and RIP is their own end. What
// is not simple goes to the usual handler.
#define GROUP_USUAL(i, handler) {                                             \
  GROUP_ENTER_SLOW(i);                                                        \
  BX_HANDLER_TAIL return BX_CPU_C::handler(i);                                \
}

BX_FAST bool group_shadow_stack(void)
{
#if BX_SUPPORT_CET
  return BX_CPU_THIS_PTR ShadowStackEnabled(CPL);
#else
  return false;
#endif
}

BX_HALF void group_call(bxInstruction_c *i)
{
  Bit64u *host = group_stack(RSP - 8);
  Bit64u target = RIP + (Bit64s)(Bit32s) i->Id();
  if (host == NULL || group_stack_has_code() || ! IsCanonical(target) || group_shadow_stack())
    GROUP_USUAL(i, CALL_Jq);
  host_write(host, RIP);
  RSP -= 8;
  RIP = target;
  GROUP_COMMIT(i);
#if BX_ENABLE_TRACE_LINKING
  BX_HANDLER_TAIL return BX_CPU_C::linkTrace(i);
#endif
}

BX_HALF void group_ret(bxInstruction_c *i)
{
  Bit64u *host = group_stack(RSP);
  if (host == NULL || group_shadow_stack()) GROUP_USUAL(i, RETnear64_Iw);
  Bit64u target = host_read(host);
  if (! IsCanonical(target)) GROUP_USUAL(i, RETnear64_Iw);
  RSP += 8 + i->Iw();
  RIP = target;
  GROUP_COMMIT(i);
}

// ---- what the instructions do

#define GROUP_REG(name, ...) \
  struct group_##name { static BX_FAST void run(bxInstruction_c *i) { __VA_ARGS__ } };
#define GROUP_LEA(name, ...) \
  struct group_##name { static BX_FAST void run(bxInstruction_c *i, Bit64u laddr) { __VA_ARGS__ } };
#define GROUP_LOAD(name, T, ...) \
  struct group_##name { typedef T type; static BX_FAST void use(bxInstruction_c *i, T value) { __VA_ARGS__ } };
#define GROUP_STORE(name, T, expr) \
  struct group_##name { typedef T type; static BX_FAST T value(bxInstruction_c *i) { return expr; } };
#define GROUP_BRANCH(name, condition) \
  struct group_##name { static BX_FAST bool taken(void) { return condition; } };

GROUP_REG(MOV_GqEqR, BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(MOV_GdEdR, BX_WRITE_32BIT_REGZ(i->dst(), BX_READ_32BIT_REG(i->src()));)
GROUP_REG(MOV_EqIdR, BX_WRITE_64BIT_REG(i->dst(), (Bit64u)(Bit64s)(Bit32s) i->Id());)
GROUP_REG(MOV_EdIdR, BX_WRITE_32BIT_REGZ(i->dst(), i->Id());)
GROUP_REG(MOV_RRXIq, BX_WRITE_64BIT_REG(i->dst(), i->Iq());)
GROUP_REG(ZERO_IDIOM_GdR, BX_WRITE_32BIT_REGZ(i->dst(), 0); SET_FLAGS_OSZAPC_LOGIC_32(0);)
GROUP_REG(TEST_GqR_ZERO_IDIOM, SET_FLAGS_OSZAPC_LOGIC_64(BX_READ_64BIT_REG(i->dst()));)
GROUP_REG(TEST_GdR_ZERO_IDIOM, SET_FLAGS_OSZAPC_LOGIC_32(BX_READ_32BIT_REG(i->dst()));)
GROUP_REG(ADD_GqEqR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = BX_READ_64BIT_REG(i->src()); Bit64u result = op1 + op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_ADD_64(op1, op2, result);)
GROUP_REG(SUB_GqEqR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = BX_READ_64BIT_REG(i->src()); Bit64u result = op1 - op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_SUB_64(op1, op2, result);)
GROUP_REG(CMP_GqEqR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = BX_READ_64BIT_REG(i->src()); Bit64u result = op1 - op2; SET_FLAGS_OSZAPC_SUB_64(op1, op2, result);)
GROUP_REG(AND_GqEqR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = BX_READ_64BIT_REG(i->src()); Bit64u result = op1 & op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_64(result);)
GROUP_REG(OR_GqEqR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = BX_READ_64BIT_REG(i->src()); Bit64u result = op1 | op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_64(result);)
GROUP_REG(XOR_GqEqR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = BX_READ_64BIT_REG(i->src()); Bit64u result = op1 ^ op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_64(result);)
GROUP_REG(ADD_EqIdR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = (Bit64u)(Bit64s)(Bit32s) i->Id(); Bit64u result = op1 + op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_ADD_64(op1, op2, result);)
GROUP_REG(SUB_EqIdR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = (Bit64u)(Bit64s)(Bit32s) i->Id(); Bit64u result = op1 - op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_SUB_64(op1, op2, result);)
GROUP_REG(CMP_EqIdR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = (Bit64u)(Bit64s)(Bit32s) i->Id(); Bit64u result = op1 - op2; SET_FLAGS_OSZAPC_SUB_64(op1, op2, result);)
GROUP_REG(AND_EqIdR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = (Bit64u)(Bit64s)(Bit32s) i->Id(); Bit64u result = op1 & op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_64(result);)
GROUP_REG(OR_EqIdR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = (Bit64u)(Bit64s)(Bit32s) i->Id(); Bit64u result = op1 | op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_64(result);)
GROUP_REG(XOR_EqIdR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = (Bit64u)(Bit64s)(Bit32s) i->Id(); Bit64u result = op1 ^ op2; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_64(result);)
GROUP_REG(TEST_EqGqR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = BX_READ_64BIT_REG(i->src()); op1 &= op2; SET_FLAGS_OSZAPC_LOGIC_64(op1);)
GROUP_REG(TEST_EqIdR, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), op2 = (Bit64u)(Bit64s)(Bit32s) i->Id(); op1 &= op2; SET_FLAGS_OSZAPC_LOGIC_64(op1);)
GROUP_REG(INC_EqR, Bit64u result = BX_READ_64BIT_REG(i->dst()) + 1; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAP_ADD_64(result - 1, 0, result);)
GROUP_REG(DEC_EqR, Bit64u result = BX_READ_64BIT_REG(i->dst()) - 1; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAP_SUB_64(result + 1, 0, result);)
GROUP_REG(SHL_EqR, unsigned count = (i->getIaOpcode() == BX_IA_SHL_Eq ? CL : i->Ib()) & 0x3f; if (count) { Bit64u op1 = BX_READ_64BIT_REG(i->dst()); Bit64u result = op1 << count; BX_WRITE_64BIT_REG(i->dst(), result); unsigned cf = (op1 >> (64 - count)) & 1, of = cf ^ (unsigned)(result >> 63); SET_FLAGS_OSZAPC_LOGIC_64(result); BX_CPU_THIS_PTR oszapc.set_flags_OxxxxC(of, cf); })
GROUP_REG(SHR_EqR, unsigned count = (i->getIaOpcode() == BX_IA_SHR_Eq ? CL : i->Ib()) & 0x3f; if (count) { Bit64u op1 = BX_READ_64BIT_REG(i->dst()); Bit64u result = op1 >> count; BX_WRITE_64BIT_REG(i->dst(), result); unsigned cf = (op1 >> (count - 1)) & 1, of = (unsigned)(((result << 1) ^ result) >> 63); SET_FLAGS_OSZAPC_LOGIC_64(result); BX_CPU_THIS_PTR oszapc.set_flags_OxxxxC(of, cf); })
GROUP_REG(SAR_EqR, unsigned count = (i->getIaOpcode() == BX_IA_SAR_Eq ? CL : i->Ib()) & 0x3f; if (count) { Bit64u op1 = BX_READ_64BIT_REG(i->dst()); Bit64u result = ((Bit64s) op1) >> count; BX_WRITE_64BIT_REG(i->dst(), result); unsigned cf = (op1 >> (count - 1)) & 1, of = 0; SET_FLAGS_OSZAPC_LOGIC_64(result); BX_CPU_THIS_PTR oszapc.set_flags_OxxxxC(of, cf); })
GROUP_REG(ADD_GdEdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = BX_READ_32BIT_REG(i->src()); Bit32u result = op1 + op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_ADD_32(op1, op2, result);)
GROUP_REG(SUB_GdEdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = BX_READ_32BIT_REG(i->src()); Bit32u result = op1 - op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_SUB_32(op1, op2, result);)
GROUP_REG(CMP_GdEdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = BX_READ_32BIT_REG(i->src()); Bit32u result = op1 - op2; SET_FLAGS_OSZAPC_SUB_32(op1, op2, result);)
GROUP_REG(AND_GdEdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = BX_READ_32BIT_REG(i->src()); Bit32u result = op1 & op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_32(result);)
GROUP_REG(OR_GdEdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = BX_READ_32BIT_REG(i->src()); Bit32u result = op1 | op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_32(result);)
GROUP_REG(XOR_GdEdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = BX_READ_32BIT_REG(i->src()); Bit32u result = op1 ^ op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_32(result);)
GROUP_REG(ADD_EdIdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = i->Id(); Bit32u result = op1 + op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_ADD_32(op1, op2, result);)
GROUP_REG(SUB_EdIdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = i->Id(); Bit32u result = op1 - op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_SUB_32(op1, op2, result);)
GROUP_REG(CMP_EdIdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = i->Id(); Bit32u result = op1 - op2; SET_FLAGS_OSZAPC_SUB_32(op1, op2, result);)
GROUP_REG(AND_EdIdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = i->Id(); Bit32u result = op1 & op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_32(result);)
GROUP_REG(OR_EdIdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = i->Id(); Bit32u result = op1 | op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_32(result);)
GROUP_REG(XOR_EdIdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = i->Id(); Bit32u result = op1 ^ op2; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAPC_LOGIC_32(result);)
GROUP_REG(TEST_EdGdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = BX_READ_32BIT_REG(i->src()); op1 &= op2; SET_FLAGS_OSZAPC_LOGIC_32(op1);)
GROUP_REG(TEST_EdIdR, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), op2 = i->Id(); op1 &= op2; SET_FLAGS_OSZAPC_LOGIC_32(op1);)
GROUP_REG(INC_EdR, Bit32u result = BX_READ_32BIT_REG(i->dst()) + 1; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAP_ADD_32(result - 1, 0, result);)
GROUP_REG(DEC_EdR, Bit32u result = BX_READ_32BIT_REG(i->dst()) - 1; BX_WRITE_32BIT_REGZ(i->dst(), result); SET_FLAGS_OSZAP_SUB_32(result + 1, 0, result);)
GROUP_REG(SHL_EdR, unsigned count = (i->getIaOpcode() == BX_IA_SHL_Ed ? CL : i->Ib()) & 0x1f; if (count) { Bit32u op1 = BX_READ_32BIT_REG(i->dst()); Bit32u result = op1 << count; BX_WRITE_32BIT_REGZ(i->dst(), result); unsigned cf = (op1 >> (32 - count)) & 1, of = cf ^ (unsigned)(result >> 31); SET_FLAGS_OSZAPC_LOGIC_32(result); BX_CPU_THIS_PTR oszapc.set_flags_OxxxxC(of, cf); } else BX_CLEAR_64BIT_HIGH(i->dst());)
GROUP_REG(SHR_EdR, unsigned count = (i->getIaOpcode() == BX_IA_SHR_Ed ? CL : i->Ib()) & 0x1f; if (count) { Bit32u op1 = BX_READ_32BIT_REG(i->dst()); Bit32u result = op1 >> count; BX_WRITE_32BIT_REGZ(i->dst(), result); unsigned cf = (op1 >> (count - 1)) & 1, of = (unsigned)(((result << 1) ^ result) >> 31); SET_FLAGS_OSZAPC_LOGIC_32(result); BX_CPU_THIS_PTR oszapc.set_flags_OxxxxC(of, cf); } else BX_CLEAR_64BIT_HIGH(i->dst());)
GROUP_REG(SAR_EdR, unsigned count = (i->getIaOpcode() == BX_IA_SAR_Ed ? CL : i->Ib()) & 0x1f; if (count) { Bit32u op1 = BX_READ_32BIT_REG(i->dst()); Bit32u result = ((Bit32s) op1) >> count; BX_WRITE_32BIT_REGZ(i->dst(), result); unsigned cf = (op1 >> (count - 1)) & 1, of = 0; SET_FLAGS_OSZAPC_LOGIC_32(result); BX_CPU_THIS_PTR oszapc.set_flags_OxxxxC(of, cf); } else BX_CLEAR_64BIT_HIGH(i->dst());)
GROUP_REG(MOVZX_GdEbR, BX_WRITE_32BIT_REGZ(i->dst(), (Bit32u) BX_READ_8BIT_REGx(i->src(), i->extend8bitL()));)
GROUP_REG(MOVZX_GdEwR, BX_WRITE_32BIT_REGZ(i->dst(), (Bit32u) BX_READ_16BIT_REG(i->src()));)
GROUP_REG(MOVSX_GqEdR, BX_WRITE_64BIT_REG(i->dst(), (Bit64u)(Bit64s)(Bit32s) BX_READ_32BIT_REG(i->src()));)
GROUP_REG(TEST_EbGbR, Bit8u op1 = BX_READ_8BIT_REGx(i->dst(), i->extend8bitL()); op1 &= BX_READ_8BIT_REGx(i->src(), i->extend8bitL()); SET_FLAGS_OSZAPC_LOGIC_8(op1);)
GROUP_REG(CMOVB_GqEqR, if (BX_CPU_THIS_PTR get_CF()) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVNB_GqEqR, if (! BX_CPU_THIS_PTR get_CF()) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVZ_GqEqR, if (BX_CPU_THIS_PTR get_ZF()) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVNZ_GqEqR, if (! BX_CPU_THIS_PTR get_ZF()) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVBE_GqEqR, if ((BX_CPU_THIS_PTR get_CF() || BX_CPU_THIS_PTR get_ZF())) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVNBE_GqEqR, if (! (BX_CPU_THIS_PTR get_CF() || BX_CPU_THIS_PTR get_ZF())) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVS_GqEqR, if (BX_CPU_THIS_PTR get_SF()) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVNS_GqEqR, if (! BX_CPU_THIS_PTR get_SF()) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVL_GqEqR, if ((BX_CPU_THIS_PTR getB_SF() != BX_CPU_THIS_PTR getB_OF())) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVNL_GqEqR, if ((BX_CPU_THIS_PTR getB_SF() == BX_CPU_THIS_PTR getB_OF())) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVLE_GqEqR, if ((BX_CPU_THIS_PTR get_ZF() || (BX_CPU_THIS_PTR getB_SF() != BX_CPU_THIS_PTR getB_OF()))) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)
GROUP_REG(CMOVNLE_GqEqR, if ((! BX_CPU_THIS_PTR get_ZF() && (BX_CPU_THIS_PTR getB_SF() == BX_CPU_THIS_PTR getB_OF()))) BX_WRITE_64BIT_REG(i->dst(), BX_READ_64BIT_REG(i->src()));)

GROUP_LEA(LEA_GqM, BX_WRITE_64BIT_REG(i->dst(), laddr);)
GROUP_LEA(LEA_GdM, BX_WRITE_32BIT_REGZ(i->dst(), (Bit32u) laddr);)

GROUP_LOAD(MOV_GqEqM, Bit64u, BX_WRITE_64BIT_REG(i->dst(), value);)
GROUP_LOAD(MOV64_GdEdM, Bit32u, BX_WRITE_32BIT_REGZ(i->dst(), value);)
GROUP_LOAD(MOVZX_GdEbM, Bit8u, BX_WRITE_32BIT_REGZ(i->dst(), (Bit32u) value);)
GROUP_LOAD(MOVSX_GqEdM, Bit32u, BX_WRITE_64BIT_REG(i->dst(), (Bit64u)(Bit64s)(Bit32s) value);)
GROUP_LOAD(CMP_GqEqM, Bit64u, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), result = op1 - value; SET_FLAGS_OSZAPC_SUB_64(op1, value, result);)
GROUP_LOAD(CMP_EqGqM, Bit64u, Bit64u op2 = BX_READ_64BIT_REG(i->src()), result = value - op2; SET_FLAGS_OSZAPC_SUB_64(value, op2, result);)
GROUP_LOAD(CMP_EqIdM, Bit64u, Bit64u op2 = (Bit64u)(Bit64s)(Bit32s) i->Id(), result = value - op2; SET_FLAGS_OSZAPC_SUB_64(value, op2, result);)
GROUP_LOAD(CMP_GdEdM, Bit32u, Bit32u op1 = BX_READ_32BIT_REG(i->dst()), result = op1 - value; SET_FLAGS_OSZAPC_SUB_32(op1, value, result);)
GROUP_LOAD(CMP_EdGdM, Bit32u, Bit32u op2 = BX_READ_32BIT_REG(i->src()), result = value - op2; SET_FLAGS_OSZAPC_SUB_32(value, op2, result);)
GROUP_LOAD(CMP_EdIdM, Bit32u, Bit32u op2 = i->Id(), result = value - op2; SET_FLAGS_OSZAPC_SUB_32(value, op2, result);)
GROUP_LOAD(CMP_EbIbM, Bit8u, Bit32u op1 = value, op2 = i->Ib(), result = op1 - op2; SET_FLAGS_OSZAPC_SUB_8(op1, op2, result);)
GROUP_LOAD(TEST_EbIbM, Bit8u, Bit8u result = value & i->Ib(); SET_FLAGS_OSZAPC_LOGIC_8(result);)
GROUP_LOAD(ADD_GqEqM, Bit64u, Bit64u op1 = BX_READ_64BIT_REG(i->dst()), result = op1 + value; BX_WRITE_64BIT_REG(i->dst(), result); SET_FLAGS_OSZAPC_ADD_64(op1, value, result);)

GROUP_STORE(MOV_EqGqM, Bit64u, BX_READ_64BIT_REG(i->src()))
GROUP_STORE(MOV64_EdGdM, Bit32u, BX_READ_32BIT_REG(i->src()))
GROUP_STORE(MOV_EqIdM, Bit64u, (Bit64u)(Bit64s)(Bit32s) i->Id())
GROUP_STORE(MOV_EdIdM, Bit32u, i->Id())
GROUP_STORE(MOV_EbGbM, Bit8u, BX_READ_8BIT_REGx(i->src(), i->extend8bitL()))
GROUP_STORE(MOV_EbIbM, Bit8u, i->Ib())

GROUP_BRANCH(JO_Jq, BX_CPU_THIS_PTR get_OF())
GROUP_BRANCH(JNO_Jq, ! BX_CPU_THIS_PTR get_OF())
GROUP_BRANCH(JB_Jq, BX_CPU_THIS_PTR get_CF())
GROUP_BRANCH(JNB_Jq, ! BX_CPU_THIS_PTR get_CF())
GROUP_BRANCH(JZ_Jq, BX_CPU_THIS_PTR get_ZF())
GROUP_BRANCH(JNZ_Jq, ! BX_CPU_THIS_PTR get_ZF())
GROUP_BRANCH(JBE_Jq, (BX_CPU_THIS_PTR get_CF() || BX_CPU_THIS_PTR get_ZF()))
GROUP_BRANCH(JNBE_Jq, ! (BX_CPU_THIS_PTR get_CF() || BX_CPU_THIS_PTR get_ZF()))
GROUP_BRANCH(JS_Jq, BX_CPU_THIS_PTR get_SF())
GROUP_BRANCH(JNS_Jq, ! BX_CPU_THIS_PTR get_SF())
GROUP_BRANCH(JP_Jq, BX_CPU_THIS_PTR get_PF())
GROUP_BRANCH(JNP_Jq, ! BX_CPU_THIS_PTR get_PF())
GROUP_BRANCH(JL_Jq, (BX_CPU_THIS_PTR getB_SF() != BX_CPU_THIS_PTR getB_OF()))
GROUP_BRANCH(JNL_Jq, (BX_CPU_THIS_PTR getB_SF() == BX_CPU_THIS_PTR getB_OF()))
GROUP_BRANCH(JLE_Jq, (BX_CPU_THIS_PTR get_ZF() || (BX_CPU_THIS_PTR getB_SF() != BX_CPU_THIS_PTR getB_OF())))
GROUP_BRANCH(JNLE_Jq, (! BX_CPU_THIS_PTR get_ZF() && (BX_CPU_THIS_PTR getB_SF() == BX_CPU_THIS_PTR getB_OF())))
GROUP_BRANCH(JMP_Jq, true)

// ---- pairs
//
// Finding the handler of the next instruction costs more than most of them do,
// above all in code that hardly repeats, where the processor cannot predict the
// jump. So common neighbours share a handler: it does the first, and goes on
// with the handler of the second, inlined. Only the first has the handler of
// the pair. If it cannot finish, nothing has changed, and both run alone.

// The first half: does the instruction, or returns false.
template <class Op> BX_FAST bool half_reg(bxInstruction_c *i) { Op::run(i); return true; }
template <class Op> BX_FAST bool half_lea(bxInstruction_c *i) { Op::run(i, group_address<false>(i)); return true; }

template <class Op> BX_FAST bool half_load(bxInstruction_c *i)
{
  Bit64u laddr = group_address<false>(i);
  bx_TLB_entry *entry = group_lookup<typename Op::type>(laddr);
  if (entry == NULL || ! isReadOK(entry, USER_PL)) return false;
  Op::use(i, host_read((const typename Op::type *) (entry->hostPageAddr | PAGE_OFFSET(laddr))));
  return true;
}

template <class Op> BX_FAST bool half_store(bxInstruction_c *i)
{
  Bit64u laddr = group_address<false>(i);
  bx_TLB_entry *entry = group_lookup<typename Op::type>(laddr);
  if (entry == NULL || ! isWriteOK(entry, USER_PL) || pageWriteStampTable.getFineGranularityMapping(entry->ppf)) return false;
  host_write((typename Op::type *) (entry->hostPageAddr | PAGE_OFFSET(laddr)), (typename Op::type) Op::value(i));
  return true;
}

BX_FAST bool half_push(bxInstruction_c *i)
{
  Bit64u *host = group_stack(RSP - 8);
  if (host == NULL || group_stack_has_code()) return false;
  host_write(host, BX_READ_64BIT_REG(i->dst()));
  RSP -= 8;
  return true;
}

BX_FAST bool half_pop(bxInstruction_c *i)
{
  Bit64u *host = group_stack(RSP);
  if (host == NULL) return false;
  Bit64u value = host_read(host);
  RSP += 8;
  BX_WRITE_64BIT_REG(i->dst(), value);
  return true;
}

template <bool (*half)(bxInstruction_c *), BxExecutePtr_tR alone, BxExecutePtr_tR second>
void group_pair(bxInstruction_c *i)
{
  if (! half(i)) {
    BX_HANDLER_TAIL return alone(i);
  }
  ++i;
  BX_HANDLER_TAIL return second(i);
}

// ---- choosing the handlers

struct GroupOp {
  BxExecutePtr_tR usual;
  Bit8u memory;             // has an address: needs 64 bits and no segment base
  Bit8u branch;             // Id is relative to RIP
  BxExecutePtr_tR fast[4];  // [indexed * 2 + last]
};

#define OP_REG(name) { &BX_CPU_C::name, 0, 0, { \
  &group_reg<group_##name, false>, &group_reg<group_##name, true>, NULL, NULL } }
#define OP_MEMORY(kind, name) { &BX_CPU_C::name, 1, 0, { \
  &kind<group_##name, false, false>, &kind<group_##name, false, true>, \
  &kind<group_##name, true, false>, &kind<group_##name, true, true> } }
#define OP_BRANCH(name) { &BX_CPU_C::name, 0, 1, { \
  &group_branch<group_##name, false>, &group_branch<group_##name, true>, NULL, NULL } }
#define OP_OTHER(name, first, last, branch) { &BX_CPU_C::name, 0, branch, { first, last, NULL, NULL } }

static const GroupOp groupOps[] = {
  OP_REG(MOV_GqEqR),
  OP_REG(MOV_GdEdR),
  OP_REG(MOV_EqIdR),
  OP_REG(MOV_EdIdR),
  OP_REG(MOV_RRXIq),
  OP_REG(ZERO_IDIOM_GdR),
  OP_REG(TEST_GqR_ZERO_IDIOM),
  OP_REG(TEST_GdR_ZERO_IDIOM),
  OP_REG(ADD_GqEqR),
  OP_REG(SUB_GqEqR),
  OP_REG(CMP_GqEqR),
  OP_REG(AND_GqEqR),
  OP_REG(OR_GqEqR),
  OP_REG(XOR_GqEqR),
  OP_REG(ADD_EqIdR),
  OP_REG(SUB_EqIdR),
  OP_REG(CMP_EqIdR),
  OP_REG(AND_EqIdR),
  OP_REG(OR_EqIdR),
  OP_REG(XOR_EqIdR),
  OP_REG(TEST_EqGqR),
  OP_REG(TEST_EqIdR),
  OP_REG(INC_EqR),
  OP_REG(DEC_EqR),
  OP_REG(SHL_EqR),
  OP_REG(SHR_EqR),
  OP_REG(SAR_EqR),
  OP_REG(ADD_GdEdR),
  OP_REG(SUB_GdEdR),
  OP_REG(CMP_GdEdR),
  OP_REG(AND_GdEdR),
  OP_REG(OR_GdEdR),
  OP_REG(XOR_GdEdR),
  OP_REG(ADD_EdIdR),
  OP_REG(SUB_EdIdR),
  OP_REG(CMP_EdIdR),
  OP_REG(AND_EdIdR),
  OP_REG(OR_EdIdR),
  OP_REG(XOR_EdIdR),
  OP_REG(TEST_EdGdR),
  OP_REG(TEST_EdIdR),
  OP_REG(INC_EdR),
  OP_REG(DEC_EdR),
  OP_REG(SHL_EdR),
  OP_REG(SHR_EdR),
  OP_REG(SAR_EdR),
  OP_REG(MOVZX_GdEbR),
  OP_REG(MOVZX_GdEwR),
  OP_REG(MOVSX_GqEdR),
  OP_REG(TEST_EbGbR),
  OP_REG(CMOVB_GqEqR),
  OP_REG(CMOVNB_GqEqR),
  OP_REG(CMOVZ_GqEqR),
  OP_REG(CMOVNZ_GqEqR),
  OP_REG(CMOVBE_GqEqR),
  OP_REG(CMOVNBE_GqEqR),
  OP_REG(CMOVS_GqEqR),
  OP_REG(CMOVNS_GqEqR),
  OP_REG(CMOVL_GqEqR),
  OP_REG(CMOVNL_GqEqR),
  OP_REG(CMOVLE_GqEqR),
  OP_REG(CMOVNLE_GqEqR),
  OP_MEMORY(group_lea, LEA_GqM),
  OP_MEMORY(group_lea, LEA_GdM),
  OP_MEMORY(group_load, MOV_GqEqM),
  OP_MEMORY(group_load, MOV64_GdEdM),
  OP_MEMORY(group_load, MOVZX_GdEbM),
  OP_MEMORY(group_load, MOVSX_GqEdM),
  OP_MEMORY(group_load, CMP_GqEqM),
  OP_MEMORY(group_load, CMP_EqGqM),
  OP_MEMORY(group_load, CMP_EqIdM),
  OP_MEMORY(group_load, CMP_GdEdM),
  OP_MEMORY(group_load, CMP_EdGdM),
  OP_MEMORY(group_load, CMP_EdIdM),
  OP_MEMORY(group_load, CMP_EbIbM),
  OP_MEMORY(group_load, TEST_EbIbM),
  OP_MEMORY(group_load, ADD_GqEqM),
  OP_MEMORY(group_store, MOV_EqGqM),
  OP_MEMORY(group_store, MOV64_EdGdM),
  OP_MEMORY(group_store, MOV_EqIdM),
  OP_MEMORY(group_store, MOV_EdIdM),
  OP_MEMORY(group_store, MOV_EbGbM),
  OP_MEMORY(group_store, MOV_EbIbM),
  OP_BRANCH(JO_Jq),
  OP_BRANCH(JNO_Jq),
  OP_BRANCH(JB_Jq),
  OP_BRANCH(JNB_Jq),
  OP_BRANCH(JZ_Jq),
  OP_BRANCH(JNZ_Jq),
  OP_BRANCH(JBE_Jq),
  OP_BRANCH(JNBE_Jq),
  OP_BRANCH(JS_Jq),
  OP_BRANCH(JNS_Jq),
  OP_BRANCH(JP_Jq),
  OP_BRANCH(JNP_Jq),
  OP_BRANCH(JL_Jq),
  OP_BRANCH(JNL_Jq),
  OP_BRANCH(JLE_Jq),
  OP_BRANCH(JNLE_Jq),
  OP_BRANCH(JMP_Jq),
  OP_OTHER(PUSH_EqR, &group_push<false>, &group_push<true>, 0),
  OP_OTHER(POP_EqR, &group_pop<false>, &group_pop<true>, 0),
  OP_OTHER(CALL_Jq, NULL, &group_call, 1),
  OP_OTHER(RETnear64_Iw, NULL, &group_ret, 0),
};

struct GroupPair {
  BxExecutePtr_tR first, second; // handlers of each alone, the second with last = false
  BxExecutePtr_tR fast[2];       // [last]
};

#define REG(name) half_reg<group_##name>, &group_reg<group_##name, false>
#define LEA(name) half_lea<group_##name>, &group_lea<group_##name, false, false>
#define LOAD(name) half_load<group_##name>, &group_load<group_##name, false, false>
#define STORE(name) half_store<group_##name>, &group_store<group_##name, false, false>
#define PUSH half_push, &group_push<false>
#define POP half_pop, &group_pop<false>

template <bool (*half)(bxInstruction_c *), BxExecutePtr_tR alone, BxExecutePtr_tR second, BxExecutePtr_tR second_last>
constexpr GroupPair pairOf(void)
{
  return { alone, second, { &group_pair<half, alone, second>, &group_pair<half, alone, second_last> } };
}

// for what ends a trace
template <bool (*half)(bxInstruction_c *), BxExecutePtr_tR alone, BxExecutePtr_tR last>
constexpr GroupPair pairAtEnd(void)
{
  return { alone, last, { NULL, &group_pair<half, alone, last> } };
}

#define PAIR(...) pairOf<__VA_ARGS__>()
#define PAIR_LAST(...) pairAtEnd<__VA_ARGS__>()

#define TO_REG(name) &group_reg<group_##name, false>, &group_reg<group_##name, true>
#define TO_LEA(name) &group_lea<group_##name, false, false>, &group_lea<group_##name, false, true>
#define TO_LOAD(name) &group_load<group_##name, false, false>, &group_load<group_##name, false, true>
#define TO_STORE(name) &group_store<group_##name, false, false>, &group_store<group_##name, false, true>
#define TO_BRANCH(name) &group_branch<group_##name, false>, &group_branch<group_##name, true>
#define TO_PUSH &group_push<false>, &group_push<true>
#define TO_POP &group_pop<false>, &group_pop<true>

#define PAIR_MOVES(...) \
  PAIR(__VA_ARGS__, TO_LOAD(MOV_GqEqM)), PAIR(__VA_ARGS__, TO_STORE(MOV_EqGqM)), \
  PAIR(__VA_ARGS__, TO_REG(MOV_GqEqR)), PAIR(__VA_ARGS__, TO_LEA(LEA_GqM))
#define PAIR_EQUAL(...) PAIR(__VA_ARGS__, TO_BRANCH(JZ_Jq)), PAIR(__VA_ARGS__, TO_BRANCH(JNZ_Jq))
#define PAIR_COMPARE(...) PAIR_EQUAL(__VA_ARGS__), \
  PAIR(__VA_ARGS__, TO_BRANCH(JB_Jq)), PAIR(__VA_ARGS__, TO_BRANCH(JNB_Jq)), \
  PAIR(__VA_ARGS__, TO_BRANCH(JBE_Jq)), PAIR(__VA_ARGS__, TO_BRANCH(JNBE_Jq)), \
  PAIR(__VA_ARGS__, TO_BRANCH(JL_Jq)), PAIR(__VA_ARGS__, TO_BRANCH(JNL_Jq)), \
  PAIR(__VA_ARGS__, TO_BRANCH(JLE_Jq)), PAIR(__VA_ARGS__, TO_BRANCH(JNLE_Jq))

static const GroupPair groupPairs[] = {
  PAIR_EQUAL(REG(TEST_GqR_ZERO_IDIOM)),
  PAIR_EQUAL(REG(TEST_GdR_ZERO_IDIOM)),
  PAIR_EQUAL(REG(TEST_EbGbR)),
  PAIR_EQUAL(LOAD(TEST_EbIbM)),
  PAIR_COMPARE(REG(CMP_GqEqR)),
  PAIR_COMPARE(REG(CMP_EqIdR)),
  PAIR_COMPARE(REG(CMP_GdEdR)),
  PAIR_COMPARE(REG(CMP_EdIdR)),
  PAIR_COMPARE(LOAD(CMP_GqEqM)),
  PAIR_COMPARE(LOAD(CMP_EqGqM)),
  PAIR_COMPARE(LOAD(CMP_EqIdM)),
  PAIR_COMPARE(LOAD(CMP_EdIdM)),
  PAIR_COMPARE(LOAD(CMP_EbIbM)),
  PAIR_MOVES(LOAD(MOV_GqEqM)),
  PAIR_MOVES(STORE(MOV_EqGqM)),
  PAIR_MOVES(REG(MOV_GqEqR)),
  PAIR_MOVES(LEA(LEA_GqM)),
  PAIR_MOVES(REG(SUB_EqIdR)),
  PAIR(LOAD(MOV_GqEqM), TO_LOAD(MOV64_GdEdM)),
  PAIR(LOAD(MOV_GqEqM), TO_BRANCH(JMP_Jq)),
  PAIR_LAST(LOAD(MOV_GqEqM), &group_call),
  PAIR_LAST(STORE(MOV_EqGqM), &group_call),
  PAIR_LAST(REG(MOV_GqEqR), &group_call),
  PAIR_LAST(LEA(LEA_GqM), &group_call),
  PAIR(REG(MOV_GqEqR), TO_REG(SUB_EqIdR)),
  PAIR(REG(MOV_GqEqR), TO_REG(ADD_EqIdR)),
  PAIR(REG(MOV_GqEqR), TO_REG(SHR_EqR)),
  PAIR(REG(MOV_GqEqR), TO_PUSH),
  PAIR(PUSH, TO_REG(MOV_GqEqR)),
  PAIR(PUSH, TO_REG(MOV_GdEdR)),
  PAIR(PUSH, TO_PUSH),
  PAIR(POP, TO_POP),
  PAIR_LAST(POP, &group_ret),
  PAIR(REG(ADD_EqIdR), TO_POP),
  PAIR(REG(ZERO_IDIOM_GdR), TO_REG(ZERO_IDIOM_GdR)),
  PAIR(REG(ZERO_IDIOM_GdR), TO_BRANCH(JMP_Jq)),
};

#undef PUSH
#undef POP

// The pair of these two handlers, or NULL.
static BxExecutePtr_tR groupPairOf(const GroupOp *a, const GroupOp *b, bool last)
{
  const unsigned ops = sizeof(groupOps) / sizeof(groupOps[0]), pairs = sizeof(groupPairs) / sizeof(groupPairs[0]);
  static Bit8u known[ops][ops], ready; // number in groupPairs + 1
  BX_ASSERT(pairs < 256);
  if (! ready) {
    ready = 1;
    for (unsigned n = 0; n < pairs; n++) {
      unsigned x = 0, y = 0;
      while (x < ops && groupOps[x].fast[0] != groupPairs[n].first) x++;
      while (y < ops && groupOps[y].fast[0] != groupPairs[n].second && groupOps[y].fast[1] != groupPairs[n].second) y++;
      if (x < ops && y < ops) known[x][y] = n + 1;
      else BX_PANIC(("pair %u is not in groupOps", n));
    }
  }
  unsigned n = known[a - groupOps][b - groupOps];
  return n ? groupPairs[n - 1].fast[last] : NULL;
}

// What assignHandler() gives these instructions.
static BxExecutePtr_tR usualHandler(const bxInstruction_c *i)
{
  const bxIAOpcodeTable *entry = &BxOpcodesTable[i->getIaOpcode()];
  return i->modC0() ? entry->execute2 : entry->execute1;
}

static const GroupOp *groupOpOf(const bxInstruction_c *i)
{
  const unsigned count = sizeof(groupOps) / sizeof(groupOps[0]);
  // number in groupOps + 1, or NONE; 0 is not looked up yet
  static Bit8u known[BX_IA_LAST][2];
  const Bit8u NONE = 255;
  BX_ASSERT(count < NONE);

  Bit8u &slot = known[i->getIaOpcode()][i->modC0() ? 1 : 0];
  if (slot == 0) {
    slot = NONE;
    for (unsigned n = 0; n < count; n++)
      if (groupOps[n].usual == usualHandler(i)) { slot = n + 1; break; }
  }
  if (slot == NONE) return NULL;
  const GroupOp *op = &groupOps[slot - 1];
  if (op->usual != i->execute1) return NULL;
  if (op->memory && (! i->as64L() || i->seg() >= BX_SEG_REG_FS)) return NULL;
  return op;
}

// Move what the instruction reads relative to RIP by delta bytes.
static bool groupMoveRip(bxInstruction_c *i, const GroupOp *op, Bit32s delta, bool apply)
{
  Bit32u *field;
  if (op->branch) field = &i->modRMForm.Id;
  else if (op->memory && i->sibBase() == BX_64BIT_REG_RIP) field = &i->modRMForm.displ32u;
  else return true;
  Bit64s moved = (Bit64s)(Bit32s) *field + delta;
  if (moved != (Bit32s) moved) return false;
  if (apply) *field = (Bit32u) moved;
  return true;
}

void groupInstructions(bxInstruction_c *i, unsigned count)
{
  const GroupOp *ops[BX_MAX_TRACE_LENGTH];

  for (unsigned start = 0; start < count; ) {
    unsigned end = start, bytes = 0;
    while (end < count && bytes + i[end].ilen() < 256 && (ops[end - start] = groupOpOf(&i[end])) != NULL)
      bytes += i[end++].ilen();
    if (end == start) { start++; continue; }

    // Displacements near the limit of 32 bits: leave the group as it is.
    bool fits = true;
    unsigned rest = bytes;
    for (unsigned n = start; n < end; n++) {
      rest -= i[n].ilen();
      if (! groupMoveRip(&i[n], ops[n - start], - (Bit32s) rest, false)) fits = false;
    }

    rest = bytes;
    for (unsigned n = start; fits && n < end; n++) {
      const GroupOp *op = ops[n - start];
      unsigned own = i[n].ilen();
      bool indexed = op->memory && i[n].sibIndex() != 4;
      groupMoveRip(&i[n], op, - (Bit32s) (rest - own), true);
      i[n].execute1 = op->fast[indexed * 2 + (n + 1 == end)];
      i[n].groupIndex = n - start;
      i[n].groupOwnLen = own;
      i[n].setILen(rest);
      rest -= own;
    }
    for (unsigned n = start; fits && n + 1 < end; n++) {
      if (i[n].execute1 != ops[n - start]->fast[0] || i[n+1].execute1 != ops[n + 1 - start]->fast[n + 2 == end]) continue; // indexed
      BxExecutePtr_tR pair = groupPairOf(ops[n - start], ops[n + 1 - start], n + 2 == end);
      if (pair) i[n++].execute1 = pair;
    }
    start = end;
  }
}

// Turn a copy of an instruction back into what the decoder made.
void ungroupInstruction(bxInstruction_c *i)
{
  unsigned own = i->groupOwnLen;
  if (own == 0) {
#if TD_JIT
    // the start of a compiled region
    if ((Bit32u) i->execute1 >= td_jit_first_function) i->execute1 = usualHandler(i);
#endif
    return;
  }
  i->execute1 = usualHandler(i);
  groupMoveRip(i, groupOpOf(i), (Bit32s) (i->ilen() - own), true);
  i->setILen(own);
  i->groupOwnLen = 0;
}

#elif BX_SUPPORT_HANDLERS_CHAINING_SPEEDUPS

void ungroupInstruction(bxInstruction_c *i) {}

#endif
