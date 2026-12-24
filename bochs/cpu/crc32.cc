/////////////////////////////////////////////////////////////////////////
// $Id$
/////////////////////////////////////////////////////////////////////////
//
//   Copyright (c) 2008-2018 Stanislav Shwartsman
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

#define NEED_CPU_REG_SHORTCUTS 1
#include "bochs.h"
#include "cpu.h"
#define LOG_THIS BX_CPU_THIS_PTR

#if BX_CPU_LEVEL >= 6

// 3-byte opcodes

// CRC-32C (Castagnoli) over the reflected polynomial. table[n][b] is the CRC
// of byte b followed by n zero bytes, so 8 bytes take 8 lookups.
static struct CRC32C_Table {
  Bit32u table[8][256];

  CRC32C_Table()
  {
    for (unsigned b=0; b<256; b++) {
      Bit32u crc = b;
      for (int bit=0; bit<8; bit++)
        crc = (crc >> 1) ^ ((crc & 1) ? 0x82f63b78 : 0);
      table[0][b] = crc;
    }
    for (unsigned n=1; n<8; n++) {
      for (unsigned b=0; b<256; b++)
        table[n][b] = (table[n-1][b] >> 8) ^ table[0][table[n-1][b] & 0xff];
    }
  }
} crc32c;

// For the JIT, which does the same lookups.
const void *td_crc32c_tables(void) { return crc32c.table; }

BX_CPP_INLINE Bit32u crc32c_byte(Bit32u crc, Bit8u value)
{
  return (crc >> 8) ^ crc32c.table[0][(crc ^ value) & 0xff];
}

BX_CPP_INLINE Bit32u crc32c_dword(Bit32u crc, Bit32u value)
{
  value ^= crc;
  return crc32c.table[3][value & 0xff] ^ crc32c.table[2][(value >> 8) & 0xff] ^
         crc32c.table[1][(value >> 16) & 0xff] ^ crc32c.table[0][value >> 24];
}

BX_CPP_INLINE Bit32u crc32c_qword(Bit32u crc, Bit64u value)
{
  Bit32u lo = crc ^ (Bit32u) value, hi = (Bit32u)(value >> 32);
  return crc32c.table[7][lo & 0xff] ^ crc32c.table[6][(lo >> 8) & 0xff] ^
         crc32c.table[5][(lo >> 16) & 0xff] ^ crc32c.table[4][lo >> 24] ^
         crc32c.table[3][hi & 0xff] ^ crc32c.table[2][(hi >> 8) & 0xff] ^
         crc32c.table[1][(hi >> 16) & 0xff] ^ crc32c.table[0][hi >> 24];
}

void BX_CPP_AttrRegparmN(1) BX_CPU_C::CRC32_GdEbR(bxInstruction_c *i)
{
  Bit32u crc = BX_READ_32BIT_REG(i->dst());

  BX_WRITE_32BIT_REGZ(i->dst(), crc32c_byte(crc, BX_READ_8BIT_REGx(i->src(), i->extend8bitL())));

  BX_NEXT_INSTR(i);
}

void BX_CPP_AttrRegparmN(1) BX_CPU_C::CRC32_GdEwR(bxInstruction_c *i)
{
  Bit32u crc = BX_READ_32BIT_REG(i->dst());

  Bit16u value = BX_READ_16BIT_REG(i->src());
  BX_WRITE_32BIT_REGZ(i->dst(), crc32c_byte(crc32c_byte(crc, value & 0xff), value >> 8));

  BX_NEXT_INSTR(i);
}

void BX_CPP_AttrRegparmN(1) BX_CPU_C::CRC32_GdEdR(bxInstruction_c *i)
{
  Bit32u crc = BX_READ_32BIT_REG(i->dst());

  BX_WRITE_32BIT_REGZ(i->dst(), crc32c_dword(crc, BX_READ_32BIT_REG(i->src())));

  BX_NEXT_INSTR(i);
}

#if BX_SUPPORT_X86_64

void BX_CPP_AttrRegparmN(1) BX_CPU_C::CRC32_GdEqR(bxInstruction_c *i)
{
  Bit32u crc = BX_READ_32BIT_REG(i->dst());

  BX_WRITE_32BIT_REGZ(i->dst(), crc32c_qword(crc, BX_READ_64BIT_REG(i->src())));

  BX_NEXT_INSTR(i);
}

#endif // BX_SUPPORT_X86_64

#endif // BX_CPU_LEVEL >= 6
