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
#define LOG_THIS BX_CPU_THIS_PTR

#if BX_SUPPORT_X86_64

// The most frequent memory instructions of 64-bit code. assignHandler() picks
// these when the address size is 64 bits and the segment has no base, so that
// nothing about the address form is left to test here. A DTLB hit is handled
// inline, and everything else goes to the usual access functions.

#define BX_FAST BX_CPP_INLINE __attribute__((always_inline))

template <bool indexed> BX_FAST Bit64u fast_address(const bxInstruction_c *i)
{
  Bit64u laddr = BX_READ_64BIT_REG(i->sibBase()) + (Bit64s) i->displ32s();
  if (indexed) laddr += BX_READ_64BIT_REG(i->sibIndex()) << i->sibScale();
  return laddr;
}

// An access that crosses a page looks up the entry of the second page and
// compares it with the first, so it never hits.
template <class T> BX_FAST bx_TLB_entry *fast_lookup(Bit64u laddr)
{
  bx_TLB_entry *entry = BX_DTLB_ENTRY_OF(laddr, sizeof(T) - 1);
#if BX_SUPPORT_ALIGNMENT_CHECK
  bx_address lpf = AlignedAccessLPFOf(laddr, (sizeof(T) - 1) & BX_CPU_THIS_PTR alignment_check_mask);
#else
  bx_address lpf = LPFOf(laddr);
#endif
  return entry->lpf == lpf ? entry : NULL;
}

template <class T> BX_FAST bool fast_read(Bit64u laddr, T *value)
{
  bx_TLB_entry *entry = fast_lookup<T>(laddr);
  if (entry == NULL || ! isReadOK(entry, USER_PL)) return false;
  Bit32u offset = PAGE_OFFSET(laddr);
  const T *host = (const T *) (entry->hostPageAddr | offset);
  if (sizeof(T) == 8) *value = (T) ReadHostQWordFromLittleEndian((Bit64u *) host);
  else if (sizeof(T) == 4) *value = (T) ReadHostDWordFromLittleEndian((Bit32u *) host);
  else *value = *host;
  BX_NOTIFY_LIN_MEMORY_ACCESS(laddr, (entry->ppf | offset), sizeof(T), entry->get_memtype(), BX_READ, (Bit8u *) value);
  return true;
}

template <class T> BX_FAST bool fast_write(Bit64u laddr, T value)
{
  bx_TLB_entry *entry = fast_lookup<T>(laddr);
  if (entry == NULL || ! isWriteOK(entry, USER_PL)) return false;
  Bit32u offset = PAGE_OFFSET(laddr);
  bx_phy_address pAddr = entry->ppf | offset;
  BX_NOTIFY_LIN_MEMORY_ACCESS(laddr, pAddr, sizeof(T), entry->get_memtype(), BX_WRITE, (Bit8u *) &value);
  bx_hostpageaddr_t host = entry->hostPageAddr | offset;
  pageWriteStampTable.decWriteStamp(pAddr, sizeof(T));
  if (sizeof(T) == 8) WriteHostQWordToLittleEndian((Bit64u *) host, (Bit64u) value);
  else WriteHostDWordToLittleEndian((Bit32u *) host, (Bit32u) value);
  return true;
}

#define BX_FAST_LOAD(name, type, slow, use)                                   \
template <bool indexed> BX_FAST bool name##_body(bxInstruction_c *i)          \
{                                                                             \
  Bit64u laddr = fast_address<indexed>(i);                                    \
  type value;                                                                 \
  bool hit = fast_read<type>(laddr, &value);                                  \
  if (! hit) value = BX_CPU_THIS_PTR slow(i->seg(), laddr);                   \
  use;                                                                        \
  return hit;                                                                 \
}                                                                             \
void BX_CPP_AttrRegparmN(1) BX_CPU_C::name##_FAST_B(bxInstruction_c *i)       \
{                                                                             \
  if (name##_body<false>(i)) { BX_NEXT_INSTR_QUIET(i); }                      \
  BX_NEXT_INSTR(i);                                                           \
}                                                                             \
void BX_CPP_AttrRegparmN(1) BX_CPU_C::name##_FAST_BI(bxInstruction_c *i)      \
{                                                                             \
  if (name##_body<true>(i)) { BX_NEXT_INSTR_QUIET(i); }                       \
  BX_NEXT_INSTR(i);                                                           \
}

BX_FAST void fast_compare(bxInstruction_c *i, Bit64u op2_64)
{
  Bit64u op1_64 = BX_READ_64BIT_REG(i->dst());
  Bit64u diff_64 = op1_64 - op2_64;
  SET_FLAGS_OSZAPC_SUB_64(op1_64, op2_64, diff_64);
}

BX_FAST_LOAD(MOV_GqEq, Bit64u, read_linear_qword, BX_WRITE_64BIT_REG(i->dst(), value))
BX_FAST_LOAD(MOV_GdEd, Bit32u, read_linear_dword, BX_WRITE_32BIT_REGZ(i->dst(), value))
BX_FAST_LOAD(MOVZX_GdEb, Bit8u, read_linear_byte, BX_WRITE_32BIT_REGZ(i->dst(), (Bit32u) value))
BX_FAST_LOAD(CMP_GqEq, Bit64u, read_linear_qword, fast_compare(i, value))

// A store can hit decoded code, so it always checks for events.
#define BX_FAST_STORE(name, type, slow, value)                                \
void BX_CPP_AttrRegparmN(1) BX_CPU_C::name##_FAST_B(bxInstruction_c *i)       \
{                                                                             \
  Bit64u laddr = fast_address<false>(i);                                      \
  if (! fast_write<type>(laddr, value)) slow(i->seg(), laddr, value);         \
  BX_NEXT_INSTR(i);                                                           \
}                                                                             \
void BX_CPP_AttrRegparmN(1) BX_CPU_C::name##_FAST_BI(bxInstruction_c *i)      \
{                                                                             \
  Bit64u laddr = fast_address<true>(i);                                       \
  if (! fast_write<type>(laddr, value)) slow(i->seg(), laddr, value);         \
  BX_NEXT_INSTR(i);                                                           \
}

BX_FAST_STORE(MOV_EqGq, Bit64u, write_linear_qword, BX_READ_64BIT_REG(i->src()))
BX_FAST_STORE(MOV_EdGd, Bit32u, write_linear_dword, BX_READ_32BIT_REG(i->src()))

void BX_CPP_AttrRegparmN(1) BX_CPU_C::LEA_Gq_FAST_B(bxInstruction_c *i)
{
  BX_WRITE_64BIT_REG(i->dst(), fast_address<false>(i));
  BX_NEXT_INSTR_QUIET(i);
}

void BX_CPP_AttrRegparmN(1) BX_CPU_C::LEA_Gq_FAST_BI(bxInstruction_c *i)
{
  BX_WRITE_64BIT_REG(i->dst(), fast_address<true>(i));
  BX_NEXT_INSTR_QUIET(i);
}

#endif
