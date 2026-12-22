/////////////////////////////////////////////////////////////////////////
// $Id$
/////////////////////////////////////////////////////////////////////////
//
//   Copyright (c) 2020 Stanislav Shwartsman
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

#include "wide_int.h"

void long_mul(Bit128u *product, Bit64u op1, Bit64u op2)
{
  Bit64u a0 = (Bit32u) op1, a1 = op1 >> 32;
  Bit64u b0 = (Bit32u) op2, b1 = op2 >> 32;

  // None of these sums can overflow 64 bits.
  Bit64u low = a0 * b0;
  Bit64u mid = a1 * b0 + (low >> 32);
  Bit64u mid2 = a0 * b1 + (Bit32u) mid;

  product->lo = (mid2 << 32) | (Bit32u) low;
  product->hi = a1 * b1 + (mid >> 32) + (mid2 >> 32);
}

void long_neg(Bit128s *n)
{
  Bit64u t = n->lo;
  n->lo = - (Bit64s)(n->lo);
  if (t - 1 > t) --n->hi;
  n->hi = ~n->hi;
}

void long_imul(Bit128s *product, Bit64s op1, Bit64s op2)
{
  Bit128u result;
  long_mul(&result, (Bit64u) op1, (Bit64u) op2);

  // A negative operand was read as 2^64 too much.
  if (op1 < 0) result.hi -= (Bit64u) op2;
  if (op2 < 0) result.hi -= (Bit64u) op1;

  product->lo = result.lo;
  product->hi = result.hi;
}

// Divide hi:lo by divisor, with hi < divisor, so that the quotient fits in
// 64 bits. Knuth's algorithm D with two 32-bit quotient digits.
static Bit64u div_128_by_64(Bit64u hi, Bit64u lo, Bit64u divisor, Bit64u *remainder)
{
  const Bit64u base = BX_CONST64(1) << 32;
  int shift = 0;
  while (!(divisor >> 63)) {
    divisor <<= 1;
    shift++;
  }
  if (shift) {
    hi = (hi << shift) | (lo >> (64 - shift));
    lo <<= shift;
  }

  Bit64u d1 = divisor >> 32, d0 = (Bit32u) divisor;
  Bit64u n1 = lo >> 32, n0 = (Bit32u) lo;

  Bit64u q1 = hi / d1, r = hi - q1 * d1;
  while (q1 >= base || q1 * d0 > ((r << 32) | n1)) {
    q1--;
    r += d1;
    if (r >= base) break;
  }
  Bit64u n = ((hi << 32) | n1) - q1 * divisor;

  Bit64u q0 = n / d1;
  r = n - q0 * d1;
  while (q0 >= base || q0 * d0 > ((r << 32) | n0)) {
    q0--;
    r += d1;
    if (r >= base) break;
  }

  *remainder = (((n << 32) | n0) - q0 * divisor) >> shift;
  return (q1 << 32) + q0;
}

// The caller has checked that the divisor is not zero.
void long_div(Bit128u *quotient,Bit64u *remainder,const Bit128u *dividend,Bit64u divisor)
{
  Bit64u hi = dividend->hi, lo = dividend->lo;

  // Nearly all divisions have a dividend of 64 bits.
  if (hi == 0) {
    quotient->hi = 0;
    quotient->lo = lo / divisor;
    *remainder = lo % divisor;
    return;
  }

  quotient->hi = hi / divisor;
  quotient->lo = div_128_by_64(hi % divisor, lo, divisor, remainder);
}

void long_idiv(Bit128s *quotient,Bit64s *remainder,Bit128s *dividend,Bit64s divisor)
{
  // Bit128s and Bit128u are different types, so copy instead of casting.
  bool s1 = dividend->hi < 0, s2 = divisor < 0;
  Bit128s temp = *dividend;
  if (s1) long_neg(&temp);

  Bit128u n, q;
  Bit64u r;
  n.lo = temp.lo;
  n.hi = (Bit64u) temp.hi;
  long_div(&q, &r, &n, s2 ? 0 - (Bit64u) divisor : (Bit64u) divisor);

  quotient->lo = q.lo;
  quotient->hi = (Bit64s) q.hi;
  if (s1 != s2) long_neg(quotient);
  *remainder = (Bit64s)(s1 ? 0 - r : r);
}
