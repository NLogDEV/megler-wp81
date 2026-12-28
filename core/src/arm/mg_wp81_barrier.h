#ifndef MG_WP81_BARRIER_H
#define MG_WP81_BARRIER_H

#include "mg_wp81_scan.h"

/* AndroidX's ARM compiler runtime implements __sync_synchronize by jumping
 * to Linux's __kuser_memory_barrier. WP8.1 returns from the resulting
 * exception in Thumb state even for an ARM caller. At sqlite3MutexInit
 * +0xe4 the low half of str r5,[r4,#72] then means str r0,[r1,r1].
 *
 * ARMv7 can issue the full fence directly. Require the complete A32
 * helper, including its literal, in an executable segment. Leave the
 * literal intact in case it is shared. Never skip a fence or mutex. */
static inline bool mg_wp81_barrier(u8 *seg, size_t size)
{
    bool changed = false;
    for (size_t i = (0u - (uintptr_t)seg) & 3u; i < size && size - i >= 12; i += 4) {
        u8 *p = seg + i;
        if (size - i >= 32 && wp_absent32(p, 0xe59f, 0xe59f)) {
            i += 28;
            continue;
        }
        if (mg_rd32(p) != 0xe59f3000u || mg_rd32(p + 4) != 0xe12fff13u ||
            mg_rd32(p + 8) != 0xffff0fa0u) continue;
        mg_wr32(p, 0xf57ff05fu);      /* dmb sy */
        mg_wr32(p + 4, 0xe12fff1eu);  /* bx lr */
        changed = true;
    }
    return changed;
}

#endif
