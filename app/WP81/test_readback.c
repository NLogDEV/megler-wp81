/* Exercise the actual WP81 GL queue with a delayed ES2 driver. Link with
 * section GC so the rest of the Android runtime is not required. */
#define MG_WP81
#include "../../core/src/drivers/mg_java_gl.c"
#include <assert.h>

i32 mg_atomic_xchg(volatile i32* p, i32 v) { i32 old = *p; *p = v; return old; }
i32 mg_atomic_add(volatile i32* p, i32 v) { return *p += v; }
static u32 bound, number, frames[4], deleted, deleted_fences;
static u64 usage, clock_ns, oversleep;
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
void mg_sleep_ns(u64 ns) { clock_ns += (ns + 999999) / 1000000 * 1000000 + oversleep; }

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
    // One expensive compositor handoff should not be followed by a
    // burst. Allow one tick of catch-up and half a tick of rounding.
    clock_ns += 25000000;
    pace(&s);
    const u64 after_handoff = clock_ns;
    clock_ns += 2000000;
    pace(&s);
    assert(clock_ns - after_handoff >= 15166000 && clock_ns - after_handoff < 17000000);
    s.delayed = 0;
    clock_ns += 90000000;
    pace(&s);
    assert(s.delayed == 1 && s.gap_max >= 90000000);
    u64 late = clock_ns;
    clock_ns += 1000000;
    pace(&s);
    assert(clock_ns - late >= 16000000 && clock_ns - late < 18000000);
    oversleep = 800000;
    for (int i = 0; i < 60; ++i) {
        clock_ns += 9000000;
        pace(&s);
    }
    assert(s.wake_bias > 790000 && s.wake_bias <= 801000);
    assert(clock_ns + 501000 >= s.due && clock_ns <= s.due + 501000);
    oversleep = 0;
    puts("Frame phase, missed deadline recovery and timer compensation passed");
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

/* A display with DXGI export but no EGL_KHR_fence_sync. */
static int surfaces[3], events[3], created, submissions, waits, releases, deliveries;
static bool fail_wait, fail_bind, removed;
static int finishes, completed;
static void finish_shared(void) { ++finishes; completed = submissions; }
u32 mg_egl_device_removed(void) { return removed ? 0x887a0005 : 0; }
void mg_lock_acquire(mg_lock *lock) {}
void mg_lock_release(mg_lock *lock) {}
void *mg_egl_phone_device(void *display) { return surfaces; }
bool mg_egl_phone_fence(void *device, void **event, void *previous) {
    assert(device == surfaces);
    int slot = submissions++ % 3;
    if (!*event) *event = &events[slot];
    assert(*event == &events[slot]);
    if (previous) {
        assert(previous == &events[(slot + 2) % 3]);
        ++waits;
        if (fail_wait) return false;
        completed = submissions - 1;
    }
    return true;
}
void mg_phone_fence_free(void *event) { if (event) ++releases; }
static EGLSurface create_shared(EGLDisplay d, EGLConfig config, const EGLint *dims) {
    assert(created < 3);
    return &surfaces[created++];
}
static u32 shared_handle(EGLDisplay d, EGLSurface surface, EGLint attr, void **handle) {
    *handle = surface;
    return 1;
}
static u32 make_shared(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext ctx) {
    assert(draw == read && read == &surfaces[submissions % 3]);
    return !fail_bind;
}
static bool receive(void *user, int layer, void *handle, int width, int height) {
    assert(layer == 0 && mg_wp81_ring_frame(handle));
    assert(completed >= deliveries + 1 && handle == &surfaces[deliveries % 3]);
    ++deliveries;
    return true;
}
static void test_ring(void) {
    static const megler_gfx_host shell = {.gl_frame = receive};
    gl_ctx x = {.version = 2};
    gl_surf s = {.handle = surfaces, .share = surfaces, .width = 480, .height = 853};
    bool shown;
    u64 finished;
    g_shell = &shell;
    C.layers[0].active = true;
    E.create_pbuffer = create_shared;
    E.query_pointer = shared_handle;
    E.make_current = make_shared;
    created = 1;
    E.fences = true; /* EGL advertises emulated fences on the phone. */
    assert(ring_make(&s) && s.ring_n == 3 && s.producer == surfaces);
    E.fences = false;
    for (int i = 0; i < 8; ++i) {
        assert(ring_frame(&s, &x, C.layers, &shown, &finished));
        assert(shown == (i > 0) && deliveries == i);
        assert(!mg_wp81_ring_frame(&surfaces[0]));
    }
    // Simulate the first missed D3D11 query in the Flappy Bird log.
    // The drain orders both pictures and the next successful submission
    // must skip that old event, then resume normal asynchronous delivery.
    g_fn[F_FINISH] = finish_shared;
    fail_wait = true;
    assert(ring_frame(&s, &x, C.layers, &shown, &finished));
    assert(shown && s.ring_n == 3 && finishes == 1 && waits == 8 && deliveries == 8);
    fail_wait = false;
    assert(ring_frame(&s, &x, C.layers, &shown, &finished));
    assert(shown && finishes == 1 && waits == 8 && deliveries == 9);
    assert(ring_frame(&s, &x, C.layers, &shown, &finished));
    assert(shown && finishes == 1 && waits == 9 && deliveries == 10);
    fail_wait = removed = true;
    assert(!ring_frame(&s, &x, C.layers, &shown, &finished));
    assert(!s.ring_n && !s.producer && releases == 3 && deliveries == 10 && finishes == 1);
    removed = false;
    assert(s.handle == &surfaces[2]);
    fail_wait = false;
    fail_bind = true;
    s.handle = s.share = surfaces;
    created = 1;
    submissions = 0;
    assert(ring_make(&s));
    assert(!ring_frame(&s, &x, C.layers, &shown, &finished));
    assert(!s.ring_n && s.handle == surfaces && releases == 4);
    usage = 330ull << 20;
    assert(!ring_make(&s) && !s.ring_n && s.handle == surfaces);
    usage = 0;
    puts("Shared producer rotation, query recovery, device loss, bind rollback and memory fallback passed");
}

void *mg_alloc(size_t size) { return calloc(1, size); }

static void test_overlay(void) {
    C.width = 9;
    C.height = 4;
    compose_here();
    u32 src[4][10] = {0}, colors[2] = {0xff010203, 0xff112233};
    u8 rows[4];
    layer l = {.w = 9, .h = 4, .frame = (u8 *)colors, .fw = 2, .fh = 1,
               .bgra = true, .rows = rows, .rows_valid = true};
    src[0][9] = 1; // padding must not trigger a full allocation
    store_views(src, sizeof(src[0]), 0, 0, 9, 4);
    assert(C.out && !C.views);
    classify(&l, 0, 4);
    compose(&l, 0, 0, 9, 4);
    u32 *out = (u32 *)C.out;
    for (int i = 0; i < 36; ++i) assert(out[i] == colors[(i % 9) * 2 / 9]);
    copy_views(2, 1, 4, 2);
    assert(!out[11] && !out[12] && out[10] == colors[0]);
    // The first partial Android update must survive on exactly one row.
    src[1][7] = 0xffabcdef;
    store_views(src, sizeof(src[0]), 7, 1, 8, 2);
    assert(C.views);
    classify(&l, 1, 2);
    compose(&l, 0, 0, 9, 4);
    for (int i = 0; i < 36; ++i)
        assert(out[i] == (i == 16 ? src[1][7] : colors[(i % 9) * 2 / 9]));
    window_resized(768, 1280);
    assert(!C.views && C.out);
    window_resized(480, 800);
    assert(!C.views && C.out);
    free(C.out);
    C.out = NULL;
    puts("Lazy overlay, padded damage, repeated scaled rows and window resize passed");
}

int main(void) {
    test_overlay();
    i32 w = 768, h = 1280;
    phone_render_size(&w, &h);
    assert(w == 768 && h == 1280);
    mg_wp81_limit_gl(true);
    phone_render_size(&w, &h);
    assert(w == 480 && h == 800);
    w = 1920;
    h = 1080;
    phone_render_size(&w, &h);
    assert(w == 853 && h == 480);
    w = 320;
    phone_render_size(&w, &h);
    assert(w == 320 && h == 480);
    test_sharing();
    test_ring();
    test_pacing();
    mg_wp81_refresh(61);
    u64 target = 50000000;
    assert(mg_java_gl_pace(&target, 50000000) == 16393443);
    mg_wp81_refresh(0);
    assert(mg_wp81_period_ns() == 16393443);
    mg_wp81_refresh(60);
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
