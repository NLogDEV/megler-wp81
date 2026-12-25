/* Link this Linux ARM test with the core WebP sources and the decoder NEON
 * files listed in tools/build-wp81.py. Use -DMG_WP81 -DMG_HAVE_WEBP=1
 * -Ibuild/webp -pthread -Wl,--wrap=pthread_create. Run with paths to a
 * small WebP, a lossless one and a large lossy one. Standard output is
 * raw BGRA for comparison with a scalar run built without MG_WP81. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include "../../core/src/webp/mg_webp.h"

static int cpus, attempts, simulated_failure;
static u64 used;
int mg_cpu_count(void) { return cpus; }
u64 mg_mem_usage(void) { return used; }
u64 mg_mem_limit(void) { return 390ull << 20; }
void *mg_alloc(size_t size) { return calloc(1, size); }
i32 mg_atomic_cas(volatile i32 *p, i32 x, i32 y) { return __sync_val_compare_and_swap(p, x, y); }
i32 mg_atomic_xchg(volatile i32 *p, i32 x) { return __sync_lock_test_and_set(p, x); }

int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *attr, void *(*fn)(void *), void *arg)
{
    ++attempts;
    if (simulated_failure) return EAGAIN;
    return __real_pthread_create(t, attr, fn, arg);
}

int main(int argc, char **argv)
{
    assert(argc > 1);
    for (int i = 1; i < argc; ++i) {
        FILE *file = fopen(argv[i], "rb");
        assert(file);
        fseek(file, 0, SEEK_END);
        size_t len = ftell(file);
        rewind(file);
        u8 *data = malloc(len);
        assert(data && fread(data, 1, len, file) == len);
        fclose(file);
        int w, h;
        assert(mg_webp_size(data, len, &w, &h) && w > 5 && h > 5);
        u8 *full = NULL;
        // Full, scaled, offset tile, dual-core, pressure, failed worker and recovery.
        for (int a = 0; a < 7; ++a) {
            cpus = a == 3 ? 2 : 4;
            used = a == 4 ? 365ull << 20 : 0;
            simulated_failure = a == 5;
            int x = a == 2 ? 3 : 0, y = a == 2 ? 5 : 0;
            int scale = a == 1 ? 2 : 1;
            int dw = (w - x) / scale, dh = (h - y) / scale, stride = dw * 4;
            size_t bytes = (size_t)dh * stride;
            u8 *p = malloc(bytes);
            int before = attempts;
            assert(p);
            bool ok = a == 2 ? mg_webp_region(data, len, p, dw, dh, stride, x, y, dw, dh)
                             : mg_webp_decode(data, len, p, dw, dh, stride);
            assert(ok);
            if (a == 3 || a == 4 || w < 512 || w * h < 512 * 1024) assert(before == attempts);
            if (a >= 3) assert(!memcmp(full, p, bytes));
            assert(fwrite(p, 1, bytes, stdout) == bytes);
            if (a == 0) full = p;
            else free(p);
        }
        free(full);
        free(data);
    }
#ifdef MG_WP81
    assert(attempts > 0);
#endif
    fprintf(stderr, "%d decoder runs, %d worker attempts\n", (argc - 1) * 7, attempts);
    return 0;
}
