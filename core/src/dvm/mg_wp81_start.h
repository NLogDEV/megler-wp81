#ifndef MG_WP81_START_H
#define MG_WP81_START_H

#include "../mg_base.h"

/* Java's bytecode frames use a separate stack. Reserve Android-sized
 * host stacks only for workers running an embedded native runtime. */
static inline size_t wp_java_stack(size_t requested, const char *name)
{
    // Windows rounds reservations up to 64 KiB. Two units still leave
    // 80 KiB above the VM's stack guard. Honor explicit larger requests.
    size_t minimum = 128u << 10;
    if (name && (!strcmp(name, "wasm-guest") || !strncmp(name, "wasm-guest-", 11)))
        minimum = 1024u << 10;
    return requested > minimum ? requested : minimum;
}

/* One cold diagnostic launch. If it also died, the cached app code was
 * never executed. Restore the independently validated framework while
 * keeping the suspect app file out of service until rebuilt. */
enum wp_cache_mode { WP_NORMAL, WP_COLD, WP_FRAMEWORK_ONLY };
static inline enum wp_cache_mode wp_cache_mode_for(int starts)
{
    return starts <= 0 ? WP_NORMAL : starts == 1 ? WP_COLD : WP_FRAMEWORK_ONLY;
}

static inline bool wp_start_progress(u32 frames, u64 elapsed_ns, u64 last_draw_ns)
{
    /* A placeholder followed by a crash does not qualify. */
    return frames >= 3 && elapsed_ns >= 2000000000ull && last_draw_ns >= 1000000000ull;
}
#endif
