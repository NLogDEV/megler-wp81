#ifndef MG_WP81_SCAN_H
#define MG_WP81_SCAN_H

#include "../mg_base.h"
#if defined(__ARM_NEON) || defined(_M_ARM)
#include <arm_neon.h>
#endif

/* Reject 32 bytes at a time if neither halfword occurs. This is only
 * a prefilter. Existing scalar decoders still check the exact instruction,
 * alignment, bounds and ELF metadata. Loads need no vector alignment. */
static inline bool wp_absent32(const u8 *p, u16 a, u16 b)
{
#if defined(__ARM_NEON) || defined(_M_ARM)
    uint16x8_t x = vreinterpretq_u16_u8(vld1q_u8(p));
    uint16x8_t y = vreinterpretq_u16_u8(vld1q_u8(p + 16));
    uint16x8_t hit = vorrq_u16(vceqq_u16(x, vdupq_n_u16(a)), vceqq_u16(y, vdupq_n_u16(a)));
    if (a != b)
        hit = vorrq_u16(hit, vorrq_u16(vceqq_u16(x, vdupq_n_u16(b)), vceqq_u16(y, vdupq_n_u16(b))));
    return !vget_lane_u64(vreinterpret_u64_u16(vorr_u16(vget_low_u16(hit), vget_high_u16(hit))), 0);
#else
    for (unsigned i = 0; i < 32; i += 2)
        if (mg_rd16(p + i) == a || mg_rd16(p + i) == b) return false;
    return true;
#endif
}

static inline bool wp_no_island_sites(const u8 *p, size_t remaining)
{
    if (remaining < 34 || !wp_absent32(p, 0xee1d, 0xef00)) return false;
    u16 last = mg_rd16(p + 32);
    return last != 0xee1d && last != 0xef00;
}
#endif
