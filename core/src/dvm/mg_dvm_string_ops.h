#ifndef MG_DVM_STRING_OPS_H
#define MG_DVM_STRING_OPS_H
#include <stdint.h>
#include <string.h>
#if defined(__ARM_NEON) || defined(_M_ARM)
#include <arm_neon.h>
#endif

/* Java indices count UTF-16 units. A BMP value can be a surrogate itself,
 * whereas a supplementary code point matches only a complete pair. */
static inline int32_t dvm_index_of(const uint16_t *s, int32_t length, int32_t ch, int32_t from)
{
    int32_t i = from < 0 ? 0 : from;
    if ((uint32_t)ch < 0x10000u) {
#if defined(__ARM_NEON) || defined(_M_ARM)
        // Only scan complete vectors within the UTF-16 buffer. Resolve
        // the first matching lane and the tail in the scalar loop.
        for (; i <= length-8; i+=8) {
            uint16x8_t eq = vceqq_u16(vld1q_u16(s+i), vdupq_n_u16((uint16_t)ch));
            if (vget_lane_u64(vreinterpret_u64_u16(vorr_u16(vget_low_u16(eq), vget_high_u16(eq))), 0)) break;
        }
#endif
        for (; i < length; ++i)
            if (s[i] == ch) return i;
    } else if ((uint32_t)ch <= 0x10ffffu) {
        uint16_t high = (uint16_t)(0xd800 + ((ch - 0x10000) >> 10));
        uint16_t low = (uint16_t)(0xdc00 + (ch & 1023));
        for (; i < length - 1; ++i)
            if (s[i] == high && s[i+1] == low) return i;
    }
    return -1;
}

// String.indexOf(String, int) operates on code units, including unpaired
// surrogates. Bound the search for the first unit to viable start points.
static inline int32_t dvm_find_text(const uint16_t *s, int32_t length, const uint16_t *part, int32_t n, int32_t from)
{
    int32_t i = from < 0 ? 0 : from;
    if (!n) return i < length ? i : length;
    int32_t last = length - n;
    while (i <= last) {
        i = dvm_index_of(s, last + 1, part[0], i);
        if (i < 0) return -1;
        if (n == 1 || (s[i+n-1] == part[n-1] && !memcmp(s+i, part, (size_t)n * sizeof(*part)))) return i;
        ++i;
    }
    return -1;
}

static inline int dvm_matches_at(const uint16_t *s, int32_t length, const uint16_t *part, int32_t n, int32_t start)
{
    return start >= 0 && start <= length - n && (!n || memcmp(s + start, part, (size_t)n * sizeof(*part)) == 0);
}
#endif
