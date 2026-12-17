/* Which cartridges the core runs: the Sachen MMC1 detector (a scrambled logo in place of Nintendo's) and the
 * header types its loader accepts. cartridge.cpp loads with these functions and the launcher (systems/gb) lists
 * with them, so the two cannot disagree. Plain C, no dependencies. GPL-2.0-only. */
#ifndef GAMBATTE_CART_SUPPORT_H
#define GAMBATTE_CART_SUPPORT_H

#include <stdint.h>

/* Apply the Sachen MMC1 address bit permutation to a 16-bit
 * address. Bits 0,1,4,6 are swapped pairwise (A0<->A6, A1<->A4);
 * all other bits pass through unchanged. The transform is its
 * own inverse. */
static inline unsigned sachenScramble(unsigned addr) {
   return (addr & ~0x53u)
        | ((addr >> 6) & 0x01u)
        | ((addr >> 3) & 0x02u)
        | ((addr << 3) & 0x10u)
        | ((addr << 6) & 0x40u);
}

/* Sum the bytes that the bootstrap logo check would actually
 * fetch from a locked Sachen MMC1 cartridge across logical
 * addresses 0x0104..0x0133. While locked, the mapper forces A7
 * high, so reads of logical 0x104..0x133 are routed to
 * logical 0x184..0x1B3; the address scrambler then permutes
 * bits 0,1,4,6 of each address before indexing the ROM. The
 * resulting byte stream from a genuine Sachen MMC1 dump always
 * sums to one of two magic constants (SACHEN_LOGO_SUM_A/B),
 * which is what detectSachenMmc1() compares against.
 *
 * Implementation note: the address bit permutation is its own
 * inverse, so applying sachenScramble to 0x184+i yields the
 * physical ROM offset that the mapper would supply when the
 * CPU reads logical 0x104+i in the locked state. */
static inline unsigned sachenScrambledLogoSum(const uint8_t *rom) {
   unsigned sum = 0;
   for (unsigned i = 0; i < 0x30; ++i)
      sum += rom[sachenScramble(0x184 + i)];
   return sum;
}

/* Magic checksums of the two Sachen logo variants that NewRisingSun
 * identified by scanning known dumps. The 5446 value is the
 * unscrambled Nintendo-logo byte sum, used here only as a negative
 * filter -- if the cart already contains a plain Nintendo logo at
 * 0x0104 it is not a Sachen cart no matter what else looks odd. */
enum {
   NINTENDO_LOGO_SUM      = 5446,
   SACHEN_LOGO_SUM_A      = 5542,
   SACHEN_LOGO_SUM_B      = 7484
};

static inline int detectSachenMmc1(const uint8_t *rom, unsigned romsize) {
   if (romsize < 0x200)
      return 0;

   unsigned plainSum = 0;
   for (unsigned i = 0; i < 0x30; ++i)
      plainSum += rom[0x104 + i];
   if (plainSum == NINTENDO_LOGO_SUM)
      return 0; /* legitimate Nintendo logo present -> not Sachen */

   /* Only the variant whose scrambled logo lives at offset 0x184
    * corresponds to a Sachen *MMC1* dump (the 0x104 variant is
    * MMC2, which this implementation does not handle). */
   if (romsize < 0x1B4)
      return 0;
   const unsigned sum184 = sachenScrambledLogoSum(rom);
   return sum184 == SACHEN_LOGO_SUM_A || sum184 == SACHEN_LOGO_SUM_B;
}


/* Header type bytes (0x147) the loader runs; everything else it refuses (MM01, MBC4, MBC6, MBC7, Pocket Camera,
 * TAMA5 and unknown values). 0xEA is Sonic 3D Blast 5's mislabeled MBC1. */
static inline int cartSupportedType(unsigned char type) {
   switch (type) {
      case 0x00: case 0x01: case 0x02: case 0x03: case 0x05: case 0x06: case 0x08: case 0x09:
      case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13:
      case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E:
      case 0xEA: case 0xFE: case 0xFF:
         return 1;
      default:
         return 0;
   }
}

#endif
