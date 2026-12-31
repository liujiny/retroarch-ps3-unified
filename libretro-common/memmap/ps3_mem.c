/* Copyright  (C) 2010-2026 The RetroArch team
 *
 * ---------------------------------------------------------------------------------------
 * The following license statement only applies to this file (ps3_mem.c).
 * ---------------------------------------------------------------------------------------
 *
 * Permission is hereby granted, free of charge,
 * to any person obtaining a copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software,
 * and to permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
 * INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/* Cell PPU (PS3 PSL1GHT) AltiVec-accelerated memcpy / memmove / memset.
 *
 * PSL1GHT newlib's libc falls back to byte-by-byte copies whenever either the
 * source or destination pointer is not 8-byte aligned, and only uses scalar
 * 8-byte loads/stores without prefetching when aligned.
 *
 * Notes for RSX VRAM safety:
 * - Never uses dcbz (causes DSI alignment exceptions on uncached/WC RSX VRAM).
 * - Destination vector stores are always 16-byte aligned (stvx).
 * - Unaligned source reads via lvsl/vperm only touch aligned 16-byte blocks
 *   that contain at least one byte within [src, src + n), never crossing a
 *   page boundary past the source buffer.
 */

#if (defined(__PSL1GHT__) && defined(__ALTIVEC__)) || defined(PS3_MEM_HOST_TEST)

#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) && !defined(__clang__)
#define PS3_MEM_NO_DIST __attribute__((optimize("no-tree-loop-distribute-patterns")))
#else
#define PS3_MEM_NO_DIST
#endif

typedef unsigned char ps3_v16u8 __attribute__((vector_size(16), may_alias));
typedef uint32_t      ps3_u32a  __attribute__((may_alias));
typedef uint64_t      ps3_u64a  __attribute__((may_alias));

#if defined(__ALTIVEC__)
static inline ps3_v16u8 ps3_vshift_left(const uint8_t *s)
{
   return (ps3_v16u8)__builtin_altivec_lvsl(0, (const void *)s);
}

static inline ps3_v16u8 ps3_vperm(ps3_v16u8 a, ps3_v16u8 b, ps3_v16u8 perm)
{
   return (ps3_v16u8)__builtin_altivec_vperm_4si(
         (__vector int)a, (__vector int)b, (__vector unsigned char)perm);
}
#else
static inline ps3_v16u8 ps3_vshift_left(const uint8_t *s)
{
   const uint8_t o      = (uint8_t)((uintptr_t)s & 15u);
   const ps3_v16u8 base = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
   const ps3_v16u8 off  = { o,o,o,o,o,o,o,o,o,o,o,o,o,o,o,o };
   return base + off;
}

static inline ps3_v16u8 ps3_vperm(ps3_v16u8 a, ps3_v16u8 b, ps3_v16u8 perm)
{
   return __builtin_shuffle(a, b, perm);
}
#endif

static inline PS3_MEM_NO_DIST void ps3_copy_small_fwd(
      uint8_t *d, const uint8_t *s, size_t n)
{
   if (!(((uintptr_t)d | (uintptr_t)s) & 7u) && n >= 8u)
   {
      *(ps3_u64a *)d = *(const ps3_u64a *)s;
      d += 8u;
      s += 8u;
      n -= 8u;
   }
   if (!(((uintptr_t)d | (uintptr_t)s) & 3u))
   {
      while (n >= 4u)
      {
         *(ps3_u32a *)d = *(const ps3_u32a *)s;
         d += 4u;
         s += 4u;
         n -= 4u;
      }
   }
   while (n--)
      *d++ = *s++;
}

/* Forward copy; safe for memmove overlap where d < s because each unrolled
 * iteration loads all source vectors into registers before storing any. */
static inline PS3_MEM_NO_DIST void ps3_copy_fwd(
      uint8_t *d, const uint8_t *s, size_t n)
{
   if (n >= 16u)
   {
      const size_t head = (size_t)(-(uintptr_t)d) & 15u;
      if (head)
      {
         ps3_copy_small_fwd(d, s, head);
         d += head;
         s += head;
         n -= head;
      }

      if (n >= 16u)
      {
         ps3_v16u8 *q       = (ps3_v16u8 *)d;
         const ps3_v16u8 *p = (const ps3_v16u8 *)((uintptr_t)s & ~(uintptr_t)15u);
         const size_t soff  = (size_t)((uintptr_t)s & 15u);
         const size_t vlen  = n & ~(size_t)15u;

         d += vlen;
         s += vlen;
         n &= 15u;

         if (soff == 0u)
         {
            size_t rem = vlen;
            while (rem >= 128u)
            {
               const ps3_v16u8 v0 = p[0], v1 = p[1], v2 = p[2], v3 = p[3];
               const ps3_v16u8 v4 = p[4], v5 = p[5], v6 = p[6], v7 = p[7];
               __builtin_prefetch((const uint8_t *)p + 512, 0, 0);
               q[0] = v0; q[1] = v1; q[2] = v2; q[3] = v3;
               q[4] = v4; q[5] = v5; q[6] = v6; q[7] = v7;
               p   += 8u;
               q   += 8u;
               rem -= 128u;
            }
            while (rem >= 16u)
            {
               *q++ = *p++;
               rem -= 16u;
            }
         }
         else
         {
            const ps3_v16u8 perm = ps3_vshift_left(s - vlen);
            ps3_v16u8 prev       = *p++;
            size_t rem           = vlen;

            while (rem >= 128u)
            {
               const ps3_v16u8 v0 = p[0], v1 = p[1], v2 = p[2], v3 = p[3];
               const ps3_v16u8 v4 = p[4], v5 = p[5], v6 = p[6], v7 = p[7];
               __builtin_prefetch((const uint8_t *)p + 512, 0, 0);
               q[0] = ps3_vperm(prev, v0, perm);
               q[1] = ps3_vperm(v0,   v1, perm);
               q[2] = ps3_vperm(v1,   v2, perm);
               q[3] = ps3_vperm(v2,   v3, perm);
               q[4] = ps3_vperm(v3,   v4, perm);
               q[5] = ps3_vperm(v4,   v5, perm);
               q[6] = ps3_vperm(v5,   v6, perm);
               q[7] = ps3_vperm(v6,   v7, perm);
               prev = v7;
               p   += 8u;
               q   += 8u;
               rem -= 128u;
            }
            while (rem >= 16u)
            {
               const ps3_v16u8 cur = *p++;
               *q++ = ps3_vperm(prev, cur, perm);
               prev = cur;
               rem -= 16u;
            }
         }
      }
   }

   if (n)
      ps3_copy_small_fwd(d, s, n);
}

#ifdef PS3_MEM_HOST_TEST
#define PS3_MEMCPY_SYM  ps3_test_memcpy
#define PS3_MEMMOVE_SYM ps3_test_memmove
#define PS3_MEMSET_SYM  ps3_test_memset
#else
#define PS3_MEMCPY_SYM  memcpy
#define PS3_MEMMOVE_SYM memmove
#define PS3_MEMSET_SYM  memset
#endif

PS3_MEM_NO_DIST void *PS3_MEMCPY_SYM(void *__restrict dst, const void *__restrict src, size_t n)
{
   if (n && dst != src)
      ps3_copy_fwd((uint8_t *)dst, (const uint8_t *)src, n);
   return dst;
}

PS3_MEM_NO_DIST void *PS3_MEMMOVE_SYM(void *dst, const void *src, size_t n)
{
   uint8_t *d       = (uint8_t *)dst;
   const uint8_t *s = (const uint8_t *)src;

   if (!n || d == s)
      return dst;

   if ((uintptr_t)d - (uintptr_t)s >= n)
   {
      ps3_copy_fwd(d, s, n);
      return dst;
   }

   /* Backward overlapping copy: s < d < s + n */
   d += n;
   s += n;
   if (!(((uintptr_t)d | (uintptr_t)s) & 7u))
   {
      while (n >= 8u)
      {
         d -= 8u;
         s -= 8u;
         *(ps3_u64a *)d = *(const ps3_u64a *)s;
         n -= 8u;
      }
   }
   else if (!(((uintptr_t)d | (uintptr_t)s) & 3u))
   {
      while (n >= 4u)
      {
         d -= 4u;
         s -= 4u;
         *(ps3_u32a *)d = *(const ps3_u32a *)s;
         n -= 4u;
      }
   }
   while (n--)
      *--d = *--s;

   return dst;
}

PS3_MEM_NO_DIST void *PS3_MEMSET_SYM(void *dst, int value, size_t n)
{
   const uint8_t v = (uint8_t)value;
   uint8_t *d      = (uint8_t *)dst;

   if (n >= 32u)
   {
      const uint32_t word = (uint32_t)v * 0x01010101u;
      const ps3_v16u8 vec = v
         ? (ps3_v16u8){ v,v,v,v, v,v,v,v, v,v,v,v, v,v,v,v }
         : (ps3_v16u8){ 0 };
      ps3_v16u8 *q;

      while ((uintptr_t)d & 3u)
      {
         *d++ = v;
         n--;
      }
      while ((uintptr_t)d & 15u)
      {
         *(ps3_u32a *)d = word;
         d += 4u;
         n -= 4u;
      }

      q = (ps3_v16u8 *)d;
      while (n >= 128u)
      {
         q[0] = vec; q[1] = vec; q[2] = vec; q[3] = vec;
         q[4] = vec; q[5] = vec; q[6] = vec; q[7] = vec;
         q += 8u;
         n -= 128u;
      }
      while (n >= 16u)
      {
         *q++ = vec;
         n -= 16u;
      }
      d = (uint8_t *)q;
   }

   if (n >= 4u && !((uintptr_t)d & 3u))
   {
      const uint32_t word = (uint32_t)v * 0x01010101u;
      while (n >= 4u)
      {
         *(ps3_u32a *)d = word;
         d += 4u;
         n -= 4u;
      }
   }
   while (n--)
      *d++ = v;

   return dst;
}

#endif
