/* Exercise the actual WP81 GL queue with a delayed ES2 driver. Link with
 * section GC so the rest of the Android runtime is not required. */
#define MG_WP81
#include "../../core/src/drivers/mg_java_gl.c"
#include <assert.h>

static u32 bound, number, frames[4], deleted, deleted_fences;
static u64 usage, clock_ns;
static bool ready, fail_map;
u64 mg_mem_limit(void) { return 390ull << 20; }
u64 mg_mem_usage(void) { return usage; }
u64 mg_time_monotonic_ns(void) { return ++clock_ns; }
void mg_log(int level, const char *fmt, ...) {}
void mg_note_once(const char *fmt, ...) {}
void *mg_egl_host(const char *name) { return NULL; }

static void generate(i32 count, u32 *names) {
    for (int i = 0; i < count; ++i) names[i] = i + 1;
}
static void destroy(i32 count, u32 *names) { deleted += count; }
static void destroy_fences(i32 count, u32 *names) { deleted_fences += count; }
static void allocate(u32 target, intptr_t size, const void *data, u32 hint) { assert(size == 4); }
static void parameter(u32 target, u32 key, i32 *value) { *value = 4; }
static void bind_pack(u32 target, u32 id) { assert(id < 4); bound = id; }
static void read_pixel(i32 x, i32 y, i32 w, i32 h, u32 format, u32 type, void *dst) {
    assert(bound && !dst);
    frames[bound] = ++number;
}
static void *map_pack(u32 target, intptr_t offset, intptr_t size, u32 mode) {
    assert(bound && frames[bound] && size == 4);
    return fail_map ? NULL : frames + bound;
}
static u8 unmap_pack(u32 target) { return 1; }
static void flush_pack(void) {}
static void set_fence(u32 id, u32 condition) { assert(id == bound); }
static u8 test_fence(u32 id) { assert(id && id != bound); return ready; }

bool mg_flag(const char *name) { return false; }
void *mg_egl_turn_pause(void) { return NULL; }
void mg_egl_turn_resume(void *turn) {}
void mg_sleep_ns(u64 ns) { clock_ns += (ns + 999999) / 1000000 * 1000000; }

static void test_pacing(void) {
    gl_surf s = {0};
    pace(&s);
    const u64 start = clock_ns;
    for (int i = 1; i <= 120; ++i) {
        clock_ns += 11200000;
        pace(&s);
        u64 ideal = start + i * 16666667ull;
        assert(clock_ns + 501000 >= ideal && clock_ns <= ideal + 501000);
    }
    clock_ns += 90000000;
    pace(&s);
    assert(s.delayed == 1 && s.gap_max >= 90000000);
    u64 late = clock_ns;
    clock_ns += 1000000;
    pace(&s);
    assert(clock_ns - late >= 16000000 && clock_ns - late < 18000000);
}

static int configs[2], probes, retired;
static bool exportable;
static u32 choose(EGLDisplay d, const EGLint *attrs, EGLConfig *out, EGLint cap, EGLint *count) {
    assert(cap >= 2);
    out[0] = &configs[0];
    out[1] = &configs[1];
    *count = 2;
    return 1;
}
static EGLSurface trial(EGLDisplay d, EGLConfig config, const EGLint *dims) { ++probes; return config; }
static u32 query(EGLDisplay d, EGLSurface surface, EGLint attr, void **handle) {
    if (exportable && surface == &configs[1]) *handle = surface;
    return 1;
}
static u32 retire(EGLDisplay d, EGLSurface surface) { ++retired; return 1; }
static EGLint error(void) { return 0; }
static void test_sharing(void) {
    E.config = &configs[0];
    E.choose = choose;
    E.create_pbuffer = trial;
    E.query_pointer = query;
    E.destroy_surface = retire;
    E.get_error = error;
    assert(!phone_share_config(true) && E.config == &configs[0]);
    exportable = true;
    assert(phone_share_config(true) && E.config == &configs[1]);
    assert(probes == 4 && retired == probes);
}

int main(void) {
    test_sharing();
    test_pacing();
    g_fn[F_GEN_BUFFERS] = g_fn[F_GEN_FENCES] = generate;
    g_fn[F_DELETE_BUFFERS] = destroy;
    g_fn[F_DEL_FENCES] = destroy_fences;
    g_fn[F_BUFFER_DATA] = allocate;
    g_fn[F_BUFFER_IV] = parameter;
    g_fn[F_MAP_EXT] = map_pack;
    g_fn[F_UNMAP_OES] = unmap_pack;
    g_fn[F_FLUSH] = flush_pack;
    g_fn[F_SET_FENCE] = set_fence;
    g_fn[F_TEST_FENCE] = test_fence;
    u32 output = 0;
    gl_surf surface = {.width = 1, .height = 1, .pixels = (u8 *)&output};
    gl_ctx context = {.nv_fence = true};
#define READ(mode) es2_readback(&surface, &context, mode, read_pixel, bind_pack, 4)
    assert(READ(READ_SWAP) == READ_QUEUED && !bound && surface.slots == 3);
    assert(READ(READ_SWAP) == READ_QUEUED && !bound);
    assert(READ(READ_SWAP) == READ_READY && output == 1);
    assert(READ(READ_SWAP) == READ_READY && output == 2);
    ready = true;
    assert(READ(READ_SWAP) == READ_READY && output == 4);
    assert(READ(READ_SWAP) == READ_READY && output == 5);
    ready = false;
    assert(READ(READ_SWAP) == READ_QUEUED);
    assert(READ(READ_LAST) == READ_READY && output == 7 && !surface.pending);
    assert(READ(READ_SWAP) == READ_QUEUED);
    assert(READ(READ_LAST) == READ_READY && output == 8);
    release_pack_buffers(&surface);
    assert(deleted == 3 && deleted_fences == 3 && !bound);
    usage = 320ull << 20;
    assert(READ(READ_SWAP) == READ_QUEUED && surface.slots == 2);
    assert(READ(READ_SWAP) == READ_READY && output == 9);
    fail_map = true;
    assert(READ(READ_SWAP) == READ_FAILED && surface.pbo_disabled && !bound);
    assert(deleted == 5 && deleted_fences == 3 && !surface.pending);
    usage = 370ull << 20;
    assert(READ(READ_SWAP) == READ_FAILED && !surface.slots);
    puts("ES2 triple buffering, fence recovery, idle drain and memory fallback passed");
}
