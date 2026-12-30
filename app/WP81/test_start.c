#include <assert.h>
#include <stdio.h>
#include "../../core/src/dvm/mg_wp81_start.h"
#include "../../core/src/arm/mg_wp81_barrier.h"

int main(void)
{
    assert(wp_java_stack(0, NULL) == (128u << 10));
    assert(wp_java_stack(0, "pool-1-thread-1") == (128u << 10));
    assert(wp_java_stack(192u << 10, NULL) == (192u << 10));
    assert(wp_java_stack(0, "wasm-guest") == (1u << 20));
    assert(wp_java_stack(0, "wasm-guest-1") == (1u << 20));
    assert(wp_java_stack(2u << 20, "wasm-guest") == (2u << 20));
    assert(wp_cache_mode_for(0) == WP_NORMAL);
    assert(wp_cache_mode_for(1) == WP_COLD);
    assert(wp_cache_mode_for(2) == WP_FRAMEWORK_ONLY);
    assert(!wp_start_progress(1, 5000000000ull, 0));
    assert(!wp_start_progress(10, 2000000000ull, 50000000ull));
    assert(!wp_start_progress(4, 1500000000ull, 1500000000ull));
    assert(wp_start_progress(4, 2000000000ull, 1000000000ull));

    /* Check both candidate lanes and the last possible 12-byte helper
       across block and tail boundaries with unaligned segment starts. */
    for (size_t i = 0; i < 32; i += 2) {
        u8 bytes[32] = {0};
        assert(wp_absent32(bytes, 0xe59f, 0xe28f));
        mg_wr16(bytes+i, 0xe28f);
        assert(!wp_absent32(bytes, 0xe59f, 0xe28f));
        mg_wr16(bytes+i, 0xe59f);
        assert(!wp_absent32(bytes, 0xe59f, 0xe59f));
    }
    for (size_t start = 0; start < 4; ++start) {
        for (size_t i = 4; i <= 96; i += 4) {
            u32 words[28] = {0};
            u8 *p = (u8 *)words;
            mg_wr32(p+i, 0xe59f3000);
            mg_wr32(p+i+4, 0xe12fff13);
            mg_wr32(p+i+8, 0xffff0fa0);
            assert(!mg_wp81_barrier(p+start, i+11-start));
            assert(mg_wp81_barrier(p+start, i+12-start));
            assert(mg_rd32(p+i) == 0xf57ff05f && mg_rd32(p+i+4) == 0xe12fff1e);
            assert(mg_rd32(p+i+8) == 0xffff0fa0);
        }
    }
    puts("Phone stack sizing, cache recovery, startup progress and ARM scan boundaries passed");
}
