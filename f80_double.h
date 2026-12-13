/*
   f80_double.h Portable x87 80-bit <-> double
   Works with MSVC, GCC, Clang. C99/C++11.
   coded by ChatGPT v5.2. vibe from David Lee
*/
#include <stdint.h>
#include <string.h>

#if defined(_MSC_VER)
  #include <intrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* 80-bit extended (x87) layout in memory (little-endian):
   Bytes 0..7  : 64-bit significand (bit63 = integer bit)
   Bytes 8..9  : 1 sign bit (bit15) + 15-bit exponent (bits 14..0), bias = 16383
*/
#define EXT80_EXP_BIAS  16383
#define DBL_EXP_BIAS     1023

/* Safe bit punning helpers */
static inline uint64_t u64_from_le(const unsigned char *p) {
    return (uint64_t)p[0]
         | ((uint64_t)p[1] << 8)
         | ((uint64_t)p[2] << 16)
         | ((uint64_t)p[3] << 24)
         | ((uint64_t)p[4] << 32)
         | ((uint64_t)p[5] << 40)
         | ((uint64_t)p[6] << 48)
         | ((uint64_t)p[7] << 56);
}
static inline uint16_t u16_from_le(const unsigned char *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static inline void u64_to_le(uint64_t v, unsigned char *p) {
    p[0] = (unsigned char)(v      );
    p[1] = (unsigned char)(v >>  8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
    p[4] = (unsigned char)(v >> 32);
    p[5] = (unsigned char)(v >> 40);
    p[6] = (unsigned char)(v >> 48);
    p[7] = (unsigned char)(v >> 56);
}
static inline void u16_to_le(uint16_t v, unsigned char *p) {
    p[0] = (unsigned char)(v);
    p[1] = (unsigned char)(v >> 8);
}

/* Count leading zeros for 64-bit (portable fallback included). */
static inline int clz64(uint64_t x) {
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long idx;
    if (x == 0) return 64;
    #if defined(_M_X64) || defined(_M_ARM64)
        _BitScanReverse64(&idx, x);
        return 63 - (int)idx;
    #else
        /* 32-bit MSVC: emulate with two 32-bit scans */
        uint32_t hi = (uint32_t)(x >> 32);
        if (hi) {
            _BitScanReverse(&idx, hi);
            return 31 - (int)idx;
        } else {
            uint32_t lo = (uint32_t)x;
            _BitScanReverse(&idx, lo);
            return 63 - 32 - (int)idx;
        }
    #endif
#elif defined(__clang__) || defined(__GNUC__)
    if (x == 0) return 64;
    return __builtin_clzll(x);
#else
    /* Portable fallback */
    int n = 0;
    if (x == 0) return 64;
    for (int i = 63; i >= 0; --i) {
        if ((x >> i) & 1) return n;
        ++n;
    }
    return n; /* not reached */
#endif
}

/* Bit-level access to double without aliasing UB */
static inline uint64_t double_to_bits(double d) {
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    return u;
}
static inline double bits_to_double(uint64_t u) {
    double d;
    memcpy(&d, &u, sizeof d);
    return d;
}

/* === ieee80 -> double ==================================================== */

inline double ieee80_to_double(const unsigned char in[10]) {
    uint64_t sig = u64_from_le(in + 0);   /* includes integer bit at bit63 */
    uint16_t se  = u16_from_le(in + 8);
    int sign     = (se >> 15) & 1;
    uint16_t e80 = se & 0x7FFF;

    /* Special cases per IEEE-754 */
    if (e80 == 0x7FFF) {
        /* Inf/NaN */
        uint64_t frac = sig & 0x7FFFFFFFFFFFFFFFULL; /* drop integer bit for testing */
        int integer_bit = (int)(sig >> 63);
        if (integer_bit && frac == 0) {
            /* Infinity */
            uint64_t out = ((uint64_t)sign << 63) | (0x7FFULL << 52);
            return bits_to_double(out);
        } else {
            /* NaN: make a quiet NaN, preserve payload best-effort */
            uint64_t payload = sig & 0x7FFFFFFFFFFFFFFFULL; /* lower 63 bits */
            /* Map top payload bits into double's 52-bit payload. Ensure quiet bit set. */
            uint64_t mant = (payload >> (63 - 52));
            mant |= (1ULL << 51); /* set quiet bit */
            if (mant == 0) mant = 1ULL << 51;
            uint64_t out = ((uint64_t)sign << 63) | (0x7FFULL << 52) | (mant & ((1ULL<<52)-1));
            return bits_to_double(out);
        }
    }

    if (e80 == 0) {
        if (sig == 0) {
            /* Zero */
            uint64_t out = ((uint64_t)sign << 63); /* +0/-0 */
            return bits_to_double(out);
        }
        /* Subnormal extended: exponent = 1 - bias, no integer bit */
        int32_t e_unb = 1 - EXT80_EXP_BIAS; /* -16382 */
        /* Normalize: shift left until MSB becomes 1 at bit63 */
        int lz = clz64(sig);
        if (lz == 64) { /* shouldn't happen because sig!=0 */
            uint64_t out = ((uint64_t)sign << 63);
            return bits_to_double(out);
        }
        int shift = lz; /* bring highest 1 to bit63 */
        sig <<= shift;
        e_unb -= shift;
        /* Now treat as normal with bit63 == 1 */
        /* Continue below with shared path */
        /* fallthrough using e_unb and sig */
        /* Convert to double with rounding. */
        /* Target unbiased exponent for double */
        int64_t e_d = e_unb; /* same real exponent */
        /* Rounding: need to go from 64 sig bits (1+63) to 53 (1+52) */
        const int drop = 63 - 52; /* 11 */
        uint64_t mant53 = sig >> drop;          /* keep top 53 bits (includes integer bit) */
        uint64_t lower  = sig & ((1ULL << drop) - 1); /* dropped bits */

        /* Round to nearest, ties to even */
        uint64_t halfway = 1ULL << (drop - 1); /* 0x400 */
        int increment = (lower > halfway) || (lower == halfway && (mant53 & 1));
        mant53 += increment;

        /* Handle carry */
        if (mant53 == (1ULL << 53)) { /* overflowed 53 bits -> renorm */
            mant53 >>= 1;
            e_d += 1;
        }

        /* Now pack to double, handling exponent range */
        int64_t e_d_biased = e_d + DBL_EXP_BIAS;
        if (e_d_biased >= 0x7FF) {
            /* overflow -> inf */
            uint64_t out = ((uint64_t)sign << 63) | (0x7FFULL << 52);
            return bits_to_double(out);
        } else if (e_d_biased <= 0) {
            /* subnormal double: shift right by (1 - e_d_biased) */
            int shift2 = (int)(1 - e_d_biased);
            if (shift2 >= 54) {
                /* Too small, may round to zero or min subnormal */
                /* Recompute rounding using the full bits we have */
                uint64_t sticky = (mant53 != 0) || (lower != 0);
                uint64_t out = ((uint64_t)sign << 63); /* zero */
                (void)sticky; /* no increment because less than half ULP of min subnormal */
                return bits_to_double(out);
            }
            /* Create a 53-bit significand (with implicit 1) then shift into 52-bit subnormal */
            uint64_t acc      = mant53; /* 53 bits including leading 1 */
            uint64_t shifted  = acc >> shift2;
//            uint64_t lostmask = (shift2 ? (acc & ((1ULL << shift2) - 1)) : 0) | lower;
            /* Round-to-nearest-even on the lowest bit of resulting subnormal payload */
            uint64_t halfway2 = (shift2 ? (1ULL << (shift2 - 1)) : 0);
            int incr = 0;
            if (shift2) {
                incr = ( (acc & ((1ULL << shift2) - 1)) > halfway2 )
                    || ( (acc & ((1ULL << shift2) - 1)) == halfway2 && (shifted & 1) )
                    || (lower != 0 && ( (acc & ((1ULL << shift2) - 1)) == 0) ); /* sticky beyond */
            }
            uint64_t frac52 = shifted & ((1ULL<<52)-1); /* drop implicit for subnormal (it gets lost anyway) */
            if (incr) {
                uint64_t t = frac52 + 1;
                frac52 = t & ((1ULL<<52)-1);
                /* If it carried here, it would make it a minimal normal, but that can only happen when shift2==1 and frac52 was all ones; handle it: */
                if (t == (1ULL<<52)) {
                    /* becomes min normal with exponent 1 and fraction 0 */
                    uint64_t out = ((uint64_t)sign << 63) | (1ULL << 52);
                    return bits_to_double(out);
                }
            }
            uint64_t out = ((uint64_t)sign << 63) | frac52;
            return bits_to_double(out);
        } else {
            /* Normal double */
            uint64_t frac52 = (mant53 & ((1ULL<<52)-1)); /* drop leading 1 */
            uint64_t out = ((uint64_t)sign << 63)
                         | ((uint64_t)e_d_biased << 52)
                         | frac52;
            return bits_to_double(out);
        }
    } /* end subnormal e80 */

    /* Normal extended */
    int32_t e_unb = (int32_t)e80 - EXT80_EXP_BIAS;
    /* If integer bit isn't set, input is non-canonical; normalize if possible */
    if ((sig >> 63) == 0) {
        if (sig == 0) {
            uint64_t out = ((uint64_t)sign << 63); /* treat as zero */
            return bits_to_double(out);
        }
        int lz = clz64(sig);
        int shift = lz;
        sig <<= shift;
        e_unb -= shift;
    }

    /* Convert to double with rounding */
    int64_t e_d = e_unb;

    const int drop = 63 - 52; /* 11 */
    uint64_t mant53 = sig >> drop;                 /* top 53 bits including integer bit */
    uint64_t lower  = sig & ((1ULL << drop) - 1);  /* dropped bits */
    uint64_t halfway = 1ULL << (drop - 1);

    int increment = (lower > halfway) || (lower == halfway && (mant53 & 1));
    mant53 += increment;

    if (mant53 == (1ULL << 53)) { /* carry */
        mant53 >>= 1;
        e_d += 1;
    }

    int64_t e_d_biased = e_d + DBL_EXP_BIAS;
    if (e_d_biased >= 0x7FF) {
        /* overflow -> inf */
        uint64_t out = ((uint64_t)sign << 63) | (0x7FFULL << 52);
        return bits_to_double(out);
    } else if (e_d_biased <= 0) {
        /* subnormal double */
        int shift2 = (int)(1 - e_d_biased);
        if (shift2 >= 54) {
            /* Too small -> zero (may round up to min subnormal, but conservatively zero) */
            uint64_t out = ((uint64_t)sign << 63);
            return bits_to_double(out);
        }
        uint64_t acc      = mant53;
        uint64_t shifted  = acc >> shift2;
//        uint64_t lostmask = (shift2 ? (acc & ((1ULL << shift2) - 1)) : 0);
        int incr = 0;
        if (shift2) {
            uint64_t half2 = 1ULL << (shift2 - 1);
            incr = ( (acc & ((1ULL << shift2) - 1)) > half2 )
                || ( (acc & ((1ULL << shift2) - 1)) == half2 && (shifted & 1) );
        }
        uint64_t frac52 = shifted & ((1ULL<<52)-1);
        if (incr) {
            uint64_t t = frac52 + 1;
            if (t == (1ULL<<52)) {
                /* bumps to min normal */
                uint64_t out = ((uint64_t)sign << 63) | (1ULL << 52);
                return bits_to_double(out);
            }
            frac52 = t;
        }
        uint64_t out = ((uint64_t)sign << 63) | frac52;
        return bits_to_double(out);
    } else {
        /* normal double */
        uint64_t frac52 = (mant53 & ((1ULL<<52)-1));
        uint64_t out = ((uint64_t)sign << 63)
                     | ((uint64_t)e_d_biased << 52)
                     | frac52;
        return bits_to_double(out);
    }
}

/* === double -> ieee80 ==================================================== */

inline void double_to_ieee80(double d, unsigned char out[10]) {
    uint64_t u = double_to_bits(d);
    int sign = (int)(u >> 63);
    uint16_t e64 = (uint16_t)((u >> 52) & 0x7FF);
    uint64_t frac = u & ((1ULL<<52)-1);

    uint16_t e80;
    uint64_t sig;

    if (e64 == 0x7FF) {
        /* Inf / NaN */
        if (frac == 0) {
            /* Infinity: set integer bit=1, rest zero */
            e80 = 0x7FFF;
            sig = 1ULL << 63;
        } else {
            /* NaN: map payload; set quiet bit in 80-bit payload (bit62) */
            e80 = 0x7FFF;
            uint64_t payload = frac;
            /* Spread 52-bit payload into lower 63 bits, keep MS quiet bit */
            uint64_t lower63 = (payload << (63 - 52));
            /* Set integer bit=1 and quiet bit (bit62) */
            sig = (1ULL << 63) | (1ULL << 62) | (lower63 & ((1ULL<<62)-1));
        }
        uint16_t se = (uint16_t)((sign << 15) | e80);
        u64_to_le(sig, out + 0);
        u16_to_le(se,  out + 8);
        return;
    }

    if (e64 == 0) {
        if (frac == 0) {
            /* Zero */
            e80 = 0;
            sig = 0;
            uint16_t se = (uint16_t)((sign << 15) | e80);
            u64_to_le(sig, out + 0);
            u16_to_le(se,  out + 8);
            return;
        }
        /* Subnormal double: E_unb = -1022, mantissa has no implicit 1 */
        int64_t e_unb = -1022;
        uint64_t mant53 = frac; /* 52-bit value; leading 1 not present */

        /* Normalize to 53 bits with leading 1 at bit52 */
        int lz = clz64(mant53) - (64 - 52); /* leading zeros within 52-bit field */
        /* clz64 returns 64 for 0; but mant53!=0 here. lz in [0..?] */
        int bitlen = 52 - lz; /* position of highest 1 is bitlen-1 (0..51) */
        int shift_up = 53 - bitlen; /* how many to shift left to get 53 bits with leading 1 */
        mant53 <<= shift_up;
        e_unb -= shift_up; /* shifting left increases magnitude -> decrease exponent */

        /* Build 80-bit: set integer bit and place 52 fraction bits at top of 63 */
        sig = ((mant53) << (63 - 52)) & 0xFFFFFFFFFFFFFFFFULL; /* mant53 already has leading 1 at bit52 */
        e80 = (uint16_t)(e_unb + EXT80_EXP_BIAS);

        uint16_t se = (uint16_t)((sign << 15) | e80);
        u64_to_le(sig, out + 0);
        u16_to_le(se,  out + 8);
        return;
    } else {
        /* Normal double */
        int64_t e_unb = (int64_t)e64 - DBL_EXP_BIAS;
        uint64_t mant53 = (1ULL << 52) | frac; /* implicit 1 restored */

        /* Map to 80-bit: place mant53 (53 bits) into [bit63 .. bit11] */
        sig = mant53 << (63 - 52);
        e80 = (uint16_t)(e_unb + EXT80_EXP_BIAS);

        uint16_t se = (uint16_t)((sign << 15) | e80);
        u64_to_le(sig, out + 0);
        u16_to_le(se,  out + 8);
        return;
    }
}

#define EXT80_EXP_BIAS 16383

inline void int64_to_ieee80(int64_t v, unsigned char out[10])
{
    if (v == 0) {
        memset(out, 0, 10);
        return;
    }

    int sign = (v < 0);
    uint64_t mag = (uint64_t)v;
    if (sign) {
        mag = ~mag + 1;   /* two's complement negate in unsigned domain */
    }

    /* Find position of highest 1 bit */
    int lz = clz64(mag);
    int msb_index = 63 - lz;          /* 0..63 */

    /* Exponent is position of MSB */
    int exp_unbiased = msb_index;
    uint16_t exp_biased = (uint16_t)(exp_unbiased + EXT80_EXP_BIAS);

    /* Shift so MSB lands in bit63 (explicit integer bit position) */
    uint64_t sig = mag << (63 - msb_index);

    /* Pack */
    u64_to_le(sig, out);              /* significand */
    uint16_t se = (uint16_t)((sign << 15) | exp_biased);
    u16_to_le(se, out + 8);
}

#define EXT80_EXP_BIAS 16383

typedef enum {     /* same values as x87's rounding mode in the fpu control word bits 10-11 RC field */
    I80_RNE = 0,   /* round to nearest, ties to even */
    I80_FLOOR = 1, /* floor */
    I80_CEIL = 2,   /* ceil */
    I80_RTZ = 3   /* round toward zero (C cast style) */
} i80_round_mode;

typedef enum {
    I80I64_OK = 0,
    I80I64_INEXACT = 1,   /* fractional bits were discarded or rounding changed value */
    I80I64_INVALID = 2,   /* NaN */
    I80I64_OVERFLOW = 3   /* does not fit in int64_t */
} i80_to_i64_status;

/* Convert x87 80-bit (10 bytes LE) -> int64_t with rounding.
   - out_status can be NULL.
   - Returns I80I64_OK/INEXACT/INVALID/OVERFLOW.
*/
inline i80_to_i64_status ieee80_to_int64_up(const unsigned char in[10],
                                     int64_t *out,
                                     i80_round_mode mode,
                                     int *mag_up);

inline i80_to_i64_status ieee80_to_int64(const unsigned char in[10],
                                  int64_t *out,
                                  i80_round_mode mode)
{
    return ieee80_to_int64_up(in, out, mode, NULL);
}

/* As ieee80_to_int64, and sets *mag_up (if not NULL) to 1 when rounding increased the magnitude, otherwise 0. */
inline i80_to_i64_status ieee80_to_int64_up(const unsigned char in[10],
                                     int64_t *out,
                                     i80_round_mode mode,
                                     int *mag_up)
{
    int up_dummy;
    if (!mag_up) mag_up = &up_dummy;
    *mag_up = 0;
    uint64_t sig = u64_from_le(in + 0);
    uint16_t se  = u16_from_le(in + 8);
    int sign     = (se >> 15) & 1;
    uint16_t e80 = se & 0x7FFF;

    /* NaN/Inf */
    if (e80 == 0x7FFF) {
        uint64_t frac = sig & 0x7FFFFFFFFFFFFFFFULL;
        int integer_bit = (int)(sig >> 63);
        if (integer_bit && frac == 0) return I80I64_OVERFLOW; /* +/-inf */
        return I80I64_INVALID; /* NaN */
    }

    /* Zero */
    if (e80 == 0 && sig == 0) {
        *out = 0;
        return I80I64_OK;
    }

    /* Unbiased exponent */
    int32_t e_unb = (e80 == 0) ? (1 - EXT80_EXP_BIAS) : ((int32_t)e80 - EXT80_EXP_BIAS);

    /* If nonzero exponent but integer bit is 0, normalize non-canonical input */
    if (e80 != 0 && (sig >> 63) == 0) {
        if (sig == 0) { *out = 0; return I80I64_OK; }
        int lz = clz64(sig);
        sig <<= lz;
        e_unb -= lz;
    }

    /* Magnitude: |value| = sig * 2^(e_unb - 63), with sig treated as fixed-point with binary point after bit63 */
    if (e_unb < 0) {
        /* |value| < 1 */
        int has_frac = (sig != 0);
        if (mode == I80_FLOOR && sign && has_frac) { /* floor(negative tiny) = -1 if not exactly -0 */
            *out = -1;
            *mag_up = 1;
            return I80I64_INEXACT;
        }
        if (mode == I80_CEIL && !sign && has_frac) { /* ceil(positive tiny) = +1 if not exactly +0 */
            *out = 1;
            *mag_up = 1;
            return I80I64_INEXACT;
        }
        if (mode == I80_RNE && e_unb == -1 && sig > 0x8000000000000000ULL) { /* 0.5 < |value| < 1 rounds to +/-1 */
            *out = sign ? -1 : 1;
            *mag_up = 1;
            return I80I64_INEXACT;
        }
        *out = 0;
        return has_frac ? I80I64_INEXACT : I80I64_OK;
    }

    /* If exponent too large, integer part is at least 2^e_unb, so e_unb > 63 always overflows int64 */
    if (e_unb > 63) return I80I64_OVERFLOW;

    /* Compute integer magnitude and remainder by shifting right as needed */
    uint64_t mag_int = 0;
    uint64_t rem = 0;
    int inexact = 0;

    if (e_unb >= 63) {
        /* shift left by (e_unb - 63) but e_unb <= 63 here, so only e_unb==63 */
        mag_int = sig;    /* integer bits are all of sig */
        rem = 0;
    } else {
        int rshift = 63 - e_unb;          /* 1..63 */
        mag_int = sig >> rshift;
        rem = sig & ((rshift == 64) ? ~0ULL : ((1ULL << rshift) - 1ULL));
        inexact = (rem != 0);
    }

    /* Apply rounding */
    if (mode == I80_RTZ) {
        /* nothing */
    } else if (mode == I80_RNE) {
        if (inexact) {
            int rshift = 63 - e_unb;
            if (rshift > 0) {
                uint64_t half = 1ULL << (rshift - 1);
                int inc = (rem > half) || (rem == half && (mag_int & 1ULL));
                if (inc) { mag_int += 1; *mag_up = 1; }
            }
        }
    } else if (mode == I80_FLOOR) {
        if (sign && inexact) { mag_int += 1; *mag_up = 1; }  /* more negative */
    } else if (mode == I80_CEIL) {
        if (!sign && inexact) { mag_int += 1; *mag_up = 1; } /* more positive */
    }

    /* Overflow checks after rounding */
    if (!sign) {
        if (mag_int > (uint64_t)INT64_MAX) return I80I64_OVERFLOW;
        *out = (int64_t)mag_int;
    } else {
        /* allow exactly 2^63 => INT64_MIN */
        if (mag_int > (1ULL << 63)) return I80I64_OVERFLOW;
        if (mag_int == (1ULL << 63)) *out = INT64_MIN;
        else *out = -(int64_t)mag_int;
    }

    return inexact ? I80I64_INEXACT : I80I64_OK;
}

/* Round x87 80-bit (10 bytes LE) to an IEEE binary format with p significand bits (counting the implicit bit) and
   ebits exponent bits, such as 53 and 11 for double or 24 and 8 for float, in the given rounding mode. The result
   is rounded once, including subnormal results and overflow. Returns 0 and leaves *out unchanged for NaN, infinity
   and zero, which convert without rounding. If flags isn't NULL, ORs into it the x87 status-word bits for the
   masked responses: precision (0x20), underflow (0x10, for an inexact result that's tiny after rounding) and
   overflow (0x08), plus C1 (0x200) when the magnitude was rounded up. */
inline int ieee80_round_to_ieee_flags(const unsigned char in[10], int p, int ebits, i80_round_mode mode, uint64_t *out,
                                      unsigned *flags);

inline int ieee80_round_to_ieee(const unsigned char in[10], int p, int ebits, i80_round_mode mode, uint64_t *out)
{
    return ieee80_round_to_ieee_flags(in, p, ebits, mode, out, NULL);
}

inline int ieee80_round_to_ieee_flags(const unsigned char in[10], int p, int ebits, i80_round_mode mode, uint64_t *out,
                                      unsigned *flags)
{
    unsigned flags_dummy = 0;
    if (!flags) flags = &flags_dummy;
    uint64_t sig = u64_from_le(in + 0);
    uint16_t se  = u16_from_le(in + 8);
    int sign     = (se >> 15) & 1;
    int e80      = se & 0x7FFF;
    if (e80 == 0x7FFF || sig == 0) return 0;

    /* value = sig * 2^(e - 63) with bit 63 of sig set */
    int32_t e = (e80 == 0) ? (1 - EXT80_EXP_BIAS) : (e80 - EXT80_EXP_BIAS);
    int lz = clz64(sig);
    sig <<= lz;
    e -= lz;

    const int bias = (1 << (ebits - 1)) - 1;
    const int emin = 1 - bias;
    const int emax = bias;

    /* Keep p bits for a normal result; fewer for a subnormal one */
    int32_t shift = 64 - p + ((e < emin) ? (emin - e) : 0);
    uint64_t main, guard, sticky;
    if (shift > 64) { main = 0; guard = 0; sticky = 1; }
    else if (shift == 64) { main = 0; guard = sig >> 63; sticky = (sig << 1) != 0; }
    else {
        main = sig >> shift;
        guard = (sig >> (shift - 1)) & 1;
        sticky = (shift > 1) && ((sig << (65 - shift)) != 0);
    }

    int up = 0;
    if (guard || sticky) {
        if (mode == I80_RNE) up = guard && (sticky || (main & 1));
        else if (mode == I80_FLOOR) up = sign;
        else if (mode == I80_CEIL) up = !sign;
    }
    if (up) main++;

    /* Tiny after rounding: below the smallest normal when rounded to p bits with an unbounded exponent */
    int tiny = 0;
    if (e < emin) {
        int ushift = 64 - p;
        uint64_t umain = sig >> ushift;
        int uguard = (int)((sig >> (ushift - 1)) & 1);
        int usticky = (ushift > 1) && ((sig << (65 - ushift)) != 0);
        int uup = 0;
        if (uguard || usticky) {
            if (mode == I80_RNE) uup = uguard && (usticky || (umain & 1));
            else if (mode == I80_FLOOR) uup = sign;
            else if (mode == I80_CEIL) uup = !sign;
        }
        tiny = !(uup && (umain + 1) >> p && e + 1 >= emin);
    }
    int inexact = guard || sticky;

    int32_t E = (e < emin) ? emin : e; /* exponent of bit (p - 1) of main */
    if (main >> p) { main >>= 1; E++; } /* rounding carried out of the significand */

    const uint64_t frac_mask = (1ULL << (p - 1)) - 1;
    const uint64_t sign_bit = (uint64_t)sign << (p - 1 + ebits);
    if (E > emax) {
        int to_inf = (mode == I80_RNE) || (mode == I80_CEIL && !sign) || (mode == I80_FLOOR && sign);
        *flags |= 0x08 | 0x20 | (to_inf ? 0x200 : 0);
        *out = sign_bit | (to_inf ? ((uint64_t)((1 << ebits) - 1) << (p - 1))
                                  : (((uint64_t)(2 * bias) << (p - 1)) | frac_mask));
        return 1;
    }

    if (inexact) *flags |= 0x20 | (tiny ? 0x10 : 0) | (up ? 0x200 : 0);

    /* Without bit (p - 1) the result is subnormal or zero */
    uint64_t biased = (main >> (p - 1)) ? (uint64_t)(E + bias) : 0;
    *out = sign_bit | (biased << (p - 1)) | (main & frac_mask);
    return 1;
}

#ifdef __cplusplus
} /* extern "C" */
#endif


