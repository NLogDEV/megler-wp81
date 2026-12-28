/*
 * malloc and mmap for guest code.
 *
 * The guest frees with free() whatever malloc, memalign or posix_memalign gave
 * it, and the host's allocators do not all agree to that (an aligned block on
 * Windows has its own free). So every guest block carries a small header that
 * says where the host's block starts, and free() needs to know nothing else.
 * A thread that allocates a lot keeps the small blocks it frees in a cache of
 * its own, as jemalloc's threads do on Android ("each thread's cache", below).
 */
#include "mg_bionic.h"

#include <stdio.h>

#include "mg_fd.h"

#include "../mg_core.h"
#include "../artvm/mg_artvm.h"
#include "../dvm/mg_dvm_internal.h"
#include "../ld/mg_ld.h"

typedef struct ghdr {
    u32 offset;            /* from the host block's start to the guest pointer */
    u32 size;              /* what the guest asked for */
} ghdr;

#define HDR(p) ((ghdr *)((u8 *)(p) - sizeof(ghdr)))

/*
 * What the guest has asked malloc for and not freed, in bytes, modulo 2^32 (mg_g_malloc_bytes): its blocks are the host's.
 * A thread with a cache counts its own in it (tcache.malloced); this word is the rest's, and the ended caches'.
 */
static volatile i32 g_malloced;

/*
 * The alignment of every block malloc gives, bionic's: Android 9's jemalloc hands out multiples of its quantum, 16 bytes,
 * but 8 on 32-bit ARM. Code built for the ABI counts on it -- x86-64's SSE stores (movaps) fault on a block of 8, and
 * exteraGram's libtmessages stopped so at its start when the header made every block 8 bytes off the host's 16.
 * The header is the last bytes of G_ALIGN before the guest's pointer, so a host block of G_ALIGN gives one of G_ALIGN.
 * The host's malloc gives two pointers' worth (Windows' MEMORY_ALLOCATION_ALIGNMENT, glibc's): less than G_ALIGN on 32-bit
 * x86, where every block is made as memalign's.
 */
#define G_ALIGN ((size_t)(MG_ARCH_ARM32 ? 8 : 16))
#define H_ALIGN (2 * sizeof(void *))
/*
 * And the size of every block is jemalloc's too, a multiple of that quantum and at least one: malloc(0) gives 16 bytes
 * (8 on 32-bit ARM), malloc(17) 32, and malloc_usable_size says so. Code that writes a little past what it asked for --
 * a terminating NUL into malloc(strlen(s)), a byte into malloc(0) -- writes into its own block on Android, and did here
 * into the next host block's header: MaxVibe's libqrcode.so writes a 0 into a block of malloc(0), which ended at the host
 * block's last byte once the header took G_ALIGN, and Windows found its heap corrupt a moment later, at another block
 * (c0000374, MaxVibe ending at its start one run in two on x64).
 */
#define USABLE(n) ((size_t)MG_ALIGN_UP((size_t)(n) ? (size_t)(n) : 1, G_ALIGN))
/*
 * A big block is at more than the quantum: jemalloc carves a block of a few hundred bytes or more from a run of its size
 * class, at a multiple of that class's own power of two, and gives one of a page or more a page of its own, so code
 * counts on such a block being at 16 or more on 32-bit ARM too -- zlib's NEON slide_hash in Geekbench 5's libgeekbench.so
 * loads its 64 KB hash table with vld1.16 {d16, d17}, [r2:128], an alignment fault at a block of 8 (the HP Elite x3, 688).
 * Every block of BIG_BLOCK bytes or more is at BIG_ALIGN here, the most a NEON load's hint asks for (32) and a cache line.
 */
#define BIG_BLOCK ((size_t)256)
#define BIG_ALIGN ((size_t)64)
static size_t block_align(size_t n) { return USABLE(n) >= BIG_BLOCK ? BIG_ALIGN : G_ALIGN; }

/*
 * The biggest block a thread's cache keeps (below), and the host's bytes behind a block of usable size u: u, but from
 * BIG_BLOCK to TC_MAX the top of u's bin there, eight to a doubling (264 to 288 bytes are 288, 2049 to 2304 are 2304), so
 * that every block of a bin is big enough for anything asked of the bin. A few per cent of those blocks' bytes; malloc_usable_size
 * stays USABLE.
 */
#define TC_MAX ((size_t)4096)
static size_t host_usable(size_t u)
{
    size_t step = BIG_BLOCK / 8;
    if (u <= BIG_BLOCK || u > TC_MAX) return u;
    while (u - 1 >= step * 16) step *= 2;
    return MG_ALIGN_UP(u, step);
}

/*
 * The flag malloc-guard, a diagnosis (64-bit processors; off by default): every block is followed by GUARD bytes of 0xFD
 * after its usable size, which free and realloc look at first, and the code that asked for the block (its caller's return
 * address) is kept in the spare bytes before the header. A block written past its end is said -- its size, how far past
 * and with what, and which library asked for it, usually the one that wrote -- and its guard is made whole again. Windows'
 * heap finds such damage only later, at another block, with nothing to say whose it was: MaxVibe ended so one run in two
 * (c0000374 in a calloc of the core's), and the guard found its libqrcode.so writing a byte into a block of malloc(0),
 * which had no byte to write then (USABLE above).
 */
/* Where the function this is written in returns to: called by a guest, an address in the guest's code (as mg_egl.c's). */
#if defined(_MSC_VER)
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
#define CALLER() _ReturnAddress()
#else
#define CALLER() MG_HOST_CALLER()
#endif

#define GUARD 64
static volatile i32 g_guard = -1;
static void guard_check(void *p, const char *at);
static MG_HOSTCB void guard_watch(void *unused);

static bool guarding(void)
{
    /* (Decided once, before the first block: a block made without a guard is never looked at for one.) */
    if (g_guard < 0) {
        bool on = H_ALIGN >= G_ALIGN && mg_flag("malloc-guard");
        if (mg_atomic_cas(&g_guard, -1, on ? 1 : 0) == -1 && on) {
            mg_thread *t = mg_thread_start(guard_watch, NULL, 64u * 1024u, "malloc-guard");
            if (t) mg_thread_detach(t);
        }
    }
    return g_guard > 0;
}

/*
 * The living guarded blocks, in a set (open addressing, removed ones marked): a thread looks at every one's guard each
 * second, for a block written past its end that is not freed while the app runs.
 */
#define LIVE_GONE ((void *)1)
static void **g_live;
static size_t g_live_cap, g_live_used;
static mg_lock g_live_lock = MG_LOCK_NAMED("malloc's live list");

static size_t live_slot(void *p, size_t cap) { return (size_t)(((u64)(mg_addr)p >> 4) * 0x9E3779B97F4A7C15ull >> 20) & (cap - 1); }

static void live_add(void *p)
{
    size_t i;
    mg_lock_acquire(&g_live_lock);
    if ((g_live_used + 1) * 2 > g_live_cap) {
        size_t cap = g_live_cap ? g_live_cap * 2 : 65536, k;
        void **was = g_live, **now = (void **)calloc(cap, sizeof(void *));
        if (!now) {
            mg_lock_release(&g_live_lock);
            return;
        }
        g_live_used = 0;
        for (k = 0; k < g_live_cap; k++)
            if (was[k] && was[k] != LIVE_GONE) {
                for (i = live_slot(was[k], cap); now[i]; i = (i + 1) & (cap - 1)) {}
                now[i] = was[k];
                g_live_used++;
            }
        free(was);
        g_live = now;
        g_live_cap = cap;
    }
    for (i = live_slot(p, g_live_cap); g_live[i] && g_live[i] != LIVE_GONE; i = (i + 1) & (g_live_cap - 1)) {}
    if (!g_live[i]) g_live_used++;
    g_live[i] = p;
    mg_lock_release(&g_live_lock);
}

static void live_remove(void *p)
{
    size_t i;
    mg_lock_acquire(&g_live_lock);
    if (g_live_cap)
        for (i = live_slot(p, g_live_cap); g_live[i]; i = (i + 1) & (g_live_cap - 1))
            if (g_live[i] == p) {
                g_live[i] = LIVE_GONE;
                break;
            }
    mg_lock_release(&g_live_lock);
}

static MG_HOSTCB void guard_watch(void *unused)
{
    (void)unused;
    mg_info("malloc-guard: every block malloc gives has a guard of %d bytes after it, looked at when it is freed and each "
            "second while it lives; freed blocks are kept poisoned, %d of them, before they are given back",
            GUARD, 8192);
    for (;;) {
        size_t k;
        mg_sleep_ns(1000000000ull);
        mg_lock_acquire(&g_live_lock);
        for (k = 0; k < g_live_cap; k++)
            if (g_live[k] && g_live[k] != LIVE_GONE) guard_check(g_live[k], "a look at the living");
        mg_lock_release(&g_live_lock);
    }
}

/* Where code is, said for the guard: library+offset and symbol. */
static void say_code(char *out, size_t n, mg_addr pc)
{
    const char *lib = NULL, *sym = NULL;
    const void *sym_addr = NULL, *base = NULL;
    if (pc) sym = mg_ld_symbol_at((const void *)pc, &lib, &sym_addr, &base);
    snprintf(out, n, "%p (%s+0x%lx, %s)", (void *)pc, lib ? lib : "?", (unsigned long)(base ? pc - (mg_addr)base : 0), sym ? sym : "?");
}

static void guard_check(void *p, const char *at)
{
    u8 *g;
    u32 first = GUARD, last = 0, i, off = HDR(p)->offset;
    char bytes[3 * 16 + 1], asked[200];
    if (off < sizeof(ghdr) || off > 2 * MG_PAGE) {
        /* (Not a header malloc wrote: the block's size cannot be taken from it, nor its guard looked at.) */
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) < 20) mg_err("malloc-guard: at %s, the header before the block at %p was overwritten (%08x %08x)", at, p, off, HDR(p)->size);
        return;
    }
    g = (u8 *)p + USABLE(HDR(p)->size);
    for (i = 0; i < GUARD; i++)
        if (g[i] != 0xFD) {
            if (first == GUARD) first = i;
            last = i;
        }
    if (first == GUARD) return;
    for (i = 0; i < 16 && first + i <= last; i++) snprintf(bytes + 3 * i, 4, "%02x ", g[first + i]);
    bytes[3 * i ? 3 * i - 1 : 0] = 0;
    say_code(asked, sizeof(asked), off >= 16 ? *(mg_addr *)((u8 *)p - off) : 0);
    mg_err("malloc-guard: at %s, a block of %u bytes at %p (%u usable) was written past its end, %u to %u bytes after it (%s); "
           "asked for at %s",
           at, (unsigned)HDR(p)->size, p, (unsigned)USABLE(HDR(p)->size), (unsigned)first, (unsigned)last, bytes, asked);
    memset(g, 0xFD, GUARD);
}


/*
 * And the freed: a guarded block is not given back at once but kept in a ring of QUARANTINE, its first POISONED bytes set
 * to 0xDD and its header marked FREED (its own offset and who freed it kept in its guard); a second free of it is said
 * and not done, and when it leaves the ring its bytes are looked at -- a block written after it was freed is said, with
 * who asked for it and who freed it. Blocks of a megabyte and more are given back at once.
 */
#define QUARANTINE 8192
#define POISONED 4096
#define FREED 0xF4EEF4EEu
static void *g_quarantine[QUARANTINE];
static u32 g_quarantine_next;
static mg_lock g_quarantine_lock = MG_LOCK_INIT;

static void release(void *p)
{
    u8 *g;
    u32 off, size = HDR(p)->size, n = size < POISONED ? size : POISONED, i;
    mg_addr freer, caller;
    if (HDR(p)->offset != FREED) {
        mg_err("malloc-guard: the header of the freed block at %p was overwritten after it was freed (%08x %08x); the block is kept",
               p, HDR(p)->offset, size);
        return;
    }
    g = (u8 *)p + USABLE(size);
    memcpy(&off, g, 4);
    memcpy(&freer, g + 8, sizeof(freer));
    for (i = 0; i < n && ((u8 *)p)[i] == 0xDD; i++) {}
    if (i < n) {
        char asked[200], freed[200];
        caller = off >= 16 ? *(mg_addr *)((u8 *)p - off) : 0;
        say_code(asked, sizeof(asked), caller);
        say_code(freed, sizeof(freed), freer);
        mg_err("malloc-guard: a block of %u bytes at %p was written after it was freed, first at +%u (%02x); asked for at %s, "
               "freed at %s", (unsigned)size, p, (unsigned)i, ((u8 *)p)[i], asked, freed);
    }
    free((u8 *)p - off);
}

/* free of a guarded block: false when it was freed already (said). */
static bool guarded_free(void *p, mg_addr freer)
{
    u8 *g;
    u32 off = HDR(p)->offset;
    void *out = NULL;
    if (off == FREED) {
        char freed[200], again[200];
        mg_addr first;
        memcpy(&first, (u8 *)p + USABLE(HDR(p)->size) + 8, sizeof(first));
        say_code(freed, sizeof(freed), first);
        say_code(again, sizeof(again), freer);
        mg_err("malloc-guard: a block of %u bytes at %p was freed twice: first at %s, again at %s", (unsigned)HDR(p)->size, p, freed,
               again);
        return false;
    }
    live_remove(p);
    guard_check(p, "free");
    if (HDR(p)->size >= (1u << 20)) {
        free((u8 *)p - off);
        return true;
    }
    g = (u8 *)p + USABLE(HDR(p)->size);
    memcpy(g, &off, 4);
    memcpy(g + 8, &freer, sizeof(freer));
    HDR(p)->offset = FREED;
    memset(p, 0xDD, HDR(p)->size < POISONED ? HDR(p)->size : POISONED);
    mg_lock_acquire(&g_quarantine_lock);
    out = g_quarantine[g_quarantine_next];
    g_quarantine[g_quarantine_next] = p;
    g_quarantine_next = (g_quarantine_next + 1) % QUARANTINE;
    mg_lock_release(&g_quarantine_lock);
    if (out) release(out);
    return true;
}

/*
 * Each thread's cache of the blocks it has freed, as Android's jemalloc keeps one for each thread (its tcache): a thread
 * that allocates a lot takes its small blocks from its cache and frees them into it, touching neither the host's heap nor
 * anything another thread touches. Before, every block came from the host's malloc and went back to its free, and every
 * one counted its bytes into one word that every thread added to: threads that allocated at once waited for each other
 * there, and in the heap's own lock where the heap is the NT heap. On this PC (x64, the NT heap) four threads freeing and
 * allocating blocks of mixed sizes made 1.4 to 1.6 times what one made, eight fewer than one, and four freeing and
 * allocating small pairs 1.26 times (mg_tests --malloc-bench); Geekbench 5's multi-core workloads, threads of C++ that
 * allocate all the time, scaled worse on the HP Elite x3 than Android's on the same phone (690).
 *
 * A cache keeps blocks of up to TC_MAX bytes in bins: one bin for each usable size below BIG_BLOCK, any block of which is
 * as good as any other, and eight to a doubling above it, whose blocks the host makes of the bin's top size (host_usable).
 * A bin keeps up to 16 blocks (8 above 128 bytes, 4 above a kilobyte), a cache TC_BYTES of the host's at most; a full bin
 * gives its older half back to the host, and every TC_TRIM takes and puts the cache gives back half of what each bin did
 * not need since the last time. A block in a cache is still the host's whole block, its header kept: any thread's cache
 * takes it, or the host's free, so a block freed by another thread than the one that made it -- a consumer's of a
 * producer's -- is no different, and nothing is owned. Big blocks, memalign's at more than a block's own alignment and
 * malloc-guard's are the host's at once.
 *
 * Only a thread that allocates fast has a cache: TC_WARM mallocs within TC_WARM_MS milliseconds. The hundreds of threads
 * an app has that seldom allocate keep none, and allocate as before. A thread that ends gives its cache back to the host,
 * whoever started it (mg_tls_alloc_ending: a fiber-local slot's callback on Windows). What a thread with a cache asks for
 * and frees is counted in its cache, and mg_g_malloc_bytes adds the caches up. The flag no-malloc-cache: no thread has
 * one, and malloc is as it was before (to tell its effect on a phone); none either while malloc-guard is on.
 */
#define TC_SMALL ((u32)(BIG_BLOCK / G_ALIGN) - 1)
#define TC_BINS (TC_SMALL + 33)
#define TC_BYTES ((u32)32768)
#define TC_TRIM 1024u
#define TC_WARM 256u
#define TC_WARM_MS 100u

typedef struct tcache {
    void *head[TC_BINS];               /* each bin's blocks, the last freed first, each linked through its first word */
    u8 count[TC_BINS];
    u8 low[TC_BINS];                   /* the fewest the bin has had since the last trim */
    u32 bytes;                         /* the host's bytes behind its blocks */
    u32 events;                        /* takes and puts since the last trim */
    volatile i32 malloced;             /* the thread's part of g_malloced */
    struct tcache *next, *prev;
} tcache;

static MG_THREAD_LOCAL tcache *t_cache;
/* Towards a cache: the mallocs since `t_since` (milliseconds), and whether the thread's cache has gone with its end. */
static MG_THREAD_LOCAL u32 t_mallocs, t_since;
static MG_THREAD_LOCAL bool t_ended;

static tcache *g_caches;
static u32 g_cache_count;
static bool g_cache_slot_made;
static u32 g_cache_slot;
static mg_lock g_caches_lock = MG_LOCK_INIT;
/* Whether threads may have caches: -1 not decided yet (the flag no-malloc-cache), and the tests' mg_g_malloc_caches_allow. */
static volatile i32 g_caches_allowed = -1;

/* The bin of usable size u, G_ALIGN to TC_MAX: one for each size below BIG_BLOCK (2^8), then eight to a doubling. */
static u32 tc_bin(size_t u)
{
    u32 k = 8;
    if (u < BIG_BLOCK) return (u32)(u / G_ALIGN) - 1;
    if (u == BIG_BLOCK) return TC_SMALL;
    while ((u - 1) >> (k + 1)) k++;
    return TC_SMALL + 1 + (k - 8) * 8 + (u32)((u - 1) >> (k - 3)) - 8;
}

/* The host's bytes behind each block of bin b: host_usable of its sizes. */
static u32 tc_bin_bytes(u32 b)
{
    u32 r;
    if (b < TC_SMALL) return (b + 1) * (u32)G_ALIGN;
    if (b == TC_SMALL) return (u32)BIG_BLOCK;
    r = b - TC_SMALL - 1;
    return (r % 8 + 9) << (r / 8 + 5);
}

static void host_release(void *p) { free((u8 *)p - HDR(p)->offset); }

/* The `n` blocks of bin b freed longest ago given back to the host. */
static void bin_release(tcache *tc, u32 b, u32 n)
{
    void **link = &tc->head[b], *p;
    u32 keep = tc->count[b] - n, i;
    for (i = 0; i < keep; i++) link = (void **)*link;
    p = *link;
    *link = NULL;
    while (p) {
        void *next = *(void **)p;
        host_release(p);
        p = next;
    }
    tc->count[b] = (u8)keep;
    if (tc->low[b] > keep) tc->low[b] = (u8)keep;
    tc->bytes -= n * tc_bin_bytes(b);
}

/* Half of what each bin did not need since the last trim given back. */
static void cache_trim(tcache *tc)
{
    u32 b;
    tc->events = 0;
    for (b = 0; b < TC_BINS; b++) {
        if (tc->low[b]) bin_release(tc, b, (tc->low[b] + 1u) / 2u);
        tc->low[b] = tc->count[b];
    }
}

/* A block of n bytes from the cache, or NULL. */
static void *cache_take(tcache *tc, size_t n)
{
    size_t u = USABLE(n);
    u32 b;
    u8 *p;
    if (u > TC_MAX) return NULL;
    if (++tc->events >= TC_TRIM) cache_trim(tc);
    b = tc_bin(u);
    p = (u8 *)tc->head[b];
    if (!p) return NULL;
    tc->head[b] = *(void **)p;
    if (--tc->count[b] < tc->low[b]) tc->low[b] = tc->count[b];
    tc->bytes -= tc_bin_bytes(b);
    HDR(p)->size = (u32)n;
    tc->malloced += (i32)n;
    return p;
}

/* The freed block p, of `size` bytes, kept in the cache: false when it is the host's to free. */
static bool cache_put(tcache *tc, void *p, u32 size)
{
    size_t u = USABLE(size), align;
    u32 b, bytes, room;
    if (u > TC_MAX) return false;
    /* (A memalign's block made at more than a block of its size is, or at less than a big block's: the host's.) */
    align = u >= BIG_BLOCK ? BIG_ALIGN : G_ALIGN;
    if (HDR(p)->offset > align + sizeof(ghdr) || ((mg_addr)p & (align - 1))) return false;
    if (++tc->events >= TC_TRIM) cache_trim(tc);
    b = tc_bin(u);
    if (tc->head[b] == p) {
        /* (Freed again, the second time right after the first: two mallocs to come would have had it each.) */
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 5) mg_warn("malloc: the block at %p (%u bytes) was freed twice in a row; the second free is left undone", p, (unsigned)size);
        return true;
    }
    bytes = tc_bin_bytes(b);
    room = bytes <= 128 ? 16 : bytes <= 1024 ? 8 : 4;
    if (tc->count[b] >= room) bin_release(tc, b, room / 2);
    if (tc->bytes + bytes > TC_BYTES) return false;
    *(void **)p = tc->head[b];
    tc->head[b] = p;
    tc->count[b]++;
    tc->bytes += bytes;
    tc->malloced -= (i32)size;
    return true;
}

/* Every block of the cache given back to the host, its count to g_malloced, and the cache freed. */
static void cache_drop(tcache *tc)
{
    u32 b;
    for (b = 0; b < TC_BINS; b++)
        if (tc->count[b]) bin_release(tc, b, tc->count[b]);
    mg_lock_acquire(&g_caches_lock);
    if (tc->prev) tc->prev->next = tc->next;
    else g_caches = tc->next;
    if (tc->next) tc->next->prev = tc->prev;
    g_cache_count--;
    mg_atomic_add(&g_malloced, tc->malloced);
    mg_lock_release(&g_caches_lock);
    free(tc);
}

/* The thread ends (any thread: the host's slot with an end): its cache goes. */
static MG_HOSTCB void cache_end(void *v)
{
    tcache *tc = (tcache *)v;
#if !defined(MG_CORE_ELF)
    /* (The ELF core's thread-local variables are fiber-local data too, whose end may have come before this one: left alone there.) */
    if (t_cache == tc) {
        t_cache = NULL;
        t_ended = true;
    }
#endif
    cache_drop(tc);
}

/* A malloc on a thread with no cache: one made for it once it has allocated fast enough (TC_WARM in TC_WARM_MS), or NULL. */
static MG_NOINLINE tcache *cache_warm(void)
{
    tcache *tc;
    u32 now;
    bool first = false;
    if (++t_mallocs < TC_WARM) return NULL;
    t_mallocs = 0;
    now = (u32)(mg_time_monotonic_ns() / 1000000u);
    if (now - t_since > TC_WARM_MS || t_ended) {
        t_since = now;
        return NULL;
    }
    if (g_caches_allowed < 0) g_caches_allowed = mg_flag("no-malloc-cache") ? 0 : 1;
    if (!g_caches_allowed) return NULL;
    tc = (tcache *)calloc(1, sizeof(*tc));
    if (!tc) return NULL;
    mg_lock_acquire(&g_caches_lock);
    if (!g_cache_slot_made) {
        g_cache_slot = mg_tls_alloc_ending(cache_end);
        g_cache_slot_made = first = true;
    }
    tc->next = g_caches;
    if (g_caches) g_caches->prev = tc;
    g_caches = tc;
    g_cache_count++;
    mg_lock_release(&g_caches_lock);
    mg_tls_set_ending(g_cache_slot, tc);
    t_cache = tc;
    if (first)
        mg_info("malloc: thread %u allocates fast enough to keep a cache of the small blocks it frees, the first to (the host's malloc "
                "takes its blocks from %s)", (unsigned)mg_thread_self_id(), mg_heap_kind());
    return tc;
}

/* The calling thread's cache, or NULL: none while malloc-guard is on. */
static tcache *thread_cache(void)
{
    tcache *tc;
    if (guarding()) return NULL;
    tc = t_cache;
    return tc ? tc : cache_warm();
}

/* The thread's part of g_malloced: its cache's, or the word all threads without one add to. */
static void counted(i32 delta)
{
    tcache *tc = t_cache;
    if (tc) tc->malloced += delta;
    else mg_atomic_add(&g_malloced, delta);
}

u64 mg_g_malloc_bytes(void)
{
    tcache *tc;
    u32 sum;
    mg_lock_acquire(&g_caches_lock);
    sum = (u32)mg_atomic_add(&g_malloced, 0);
    for (tc = g_caches; tc; tc = tc->next) sum += (u32)tc->malloced;
    mg_lock_release(&g_caches_lock);
    return sum;
}

void mg_g_malloc_caches(u32 *threads, u64 *bytes)
{
    tcache *tc;
    *bytes = 0;
    mg_lock_acquire(&g_caches_lock);
    *threads = g_cache_count;
    for (tc = g_caches; tc; tc = tc->next) *bytes += tc->bytes;
    mg_lock_release(&g_caches_lock);
}

void mg_g_malloc_caches_allow(int allow) { mg_atomic_xchg(&g_caches_allowed, allow < 0 ? -1 : allow ? 1 : 0); }

/* Whether a library only passes allocations on for its callers: C++'s runtime (its operator new), the C library. */
static bool relay_lib(const mg_lib *lib)
{
    const char *name = mg_ld_lib_name(lib);
    return !strncmp(name, "libc++", 6) || !strncmp(name, "libstdc++", 9) || !strncmp(name, "libgnustl", 9) || !strcmp(name, "libc.so");
}

/*
 * The library whose code asked for a block: the caller's; or, where the caller is C++'s runtime (an operator new) or no
 * library of the app's (the core's own strdup and the like), the first way back into another library of the app's on the
 * thread's stack above, up to `hi` -- not an unwinding, but it usually names who asked, as a fault's report does. `via`:
 * the runtime the block was asked for through, or NULL. NULL: none found (the platform's own code).
 */
static const mg_lib *asker(mg_addr caller, const mg_lib **via, const void *lo, const void *hi)
{
    volatile mg_addr here = 0;
    const mg_lib *lib = mg_ld_lib_of((const void *)MG_CODE_ADDR(caller)), *found;
    mg_addr at, end;
    *via = NULL;
    if (lib && !relay_lib(lib)) return lib;
    *via = lib;
    at = MG_ALIGN_DOWN((mg_addr)&here, (mg_addr)sizeof(mg_addr));
    /* (Only on the thread's own stack: a signal's handler may run on another, of a size of the app's choosing.) */
    if (!hi || at < (mg_addr)lo || at >= (mg_addr)hi) return NULL;
    end = (mg_addr)hi - at > 8192 ? at + 8192 : (mg_addr)hi;
    for (; at + sizeof(mg_addr) <= end; at += sizeof(mg_addr)) {
        mg_addr word = MG_CODE_ADDR(*(const mg_addr *)at);
        if (word < 0x10000 || !mg_ld_is_guest_code(word)) continue;
        found = mg_ld_lib_of((const void *)word);
        if (found && !relay_lib(found)) return found;
    }
    return NULL;
}

/* The calling thread's own stack, where a thread of Android code says it (none for one that never ran any). */
static const mg_gthread *stack_of(void)
{
    void **tp = (void **)mg_guest_tp_get();
    return tp ? (const mg_gthread *)tp[1] : NULL;
}
#define STACK_LO(g) ((g) ? (g)->stack_lo : NULL)
#define STACK_HI(g) ((g) ? (g)->stack_hi : NULL)

/* Who asked, for a line: "libwotblitz.so (through libc++_shared.so)", "libfoo.so", "the platform's code". */
static void asker_said(mg_addr caller, char *out, size_t n)
{
    const mg_gthread *g = stack_of();
    const mg_lib *via, *lib = asker(caller, &via, STACK_LO(g), STACK_HI(g));
    if (lib && via) snprintf(out, n, "%s (through %s)", mg_ld_lib_name(lib), mg_ld_lib_name(via));
    else if (lib) snprintf(out, n, "%s", mg_ld_lib_name(lib));
    else if (via) snprintf(out, n, "%s", mg_ld_lib_name(via));
    else snprintf(out, n, "the platform's code");
}

/*
 * A block the host's heap found no room for: its malloc gave NULL. In a 32-bit process that is a want of addresses, not of
 * memory -- the heap needs a free stretch of them for a segment of its own, or, for a block of more than about half a
 * megabyte, one of the block's size (the segment heap maps such a block alone) -- and none was there. World of Tanks Blitz
 * ended so on the HP Elite x3 (0.1.0.843), an operator new of its C++ refused (std::terminate, then the game's own write
 * at 0), with both of the reserves of addresses the core keeps (mg_host.h) still kept: they went to mappings, libraries,
 * the Java heap and Mesa's buffers that found no room, never to malloc. Now one goes to such a block too, which is asked
 * for once more there (the smallest reserve that holds it; none when it is bigger than every reserve), and the first few
 * such blocks are said, with who asked and how the addresses stood. True: a reserve was given, ask again.
 */
static bool no_room(size_t bytes, mg_addr caller)
{
    static volatile i32 said;
    if (mg_atomic_add(&said, 1) < 8) {
        u32 free_mb = 0, largest = 0, reserved = 0, committed = 0;
        char who[128];
        asker_said(caller, who, sizeof(who));
        mg_host_address_space(&free_mb, &largest, &reserved, &committed);
        mg_warn("malloc: a block of %u KB that %s asked for found no room in the host's heap: %u MB of addresses free, the "
                "largest stretch %u MB, %u MB reserved and %u committed; the app's malloc %u MB",
                (unsigned)((bytes + 1023) >> 10), who, (unsigned)free_mb, (unsigned)largest, (unsigned)reserved,
                (unsigned)committed, (unsigned)(mg_g_malloc_bytes() >> 20));
    }
    /* (Under ART the heap's tail goes at the next check, where the heap does not need it: artvm/mg_artvm.c, "the heap's tail".) */
    mg_artvm_heap_short("a block of the app's malloc found no room");
    return mg_host_reserve_held(NULL) && mg_host_reserve_free_for(bytes, "a block of the app's malloc that found no room");
}

/* For the tests: what a block of `bytes` that found no room does (no_room). */
bool mg_g_malloc_no_room(size_t bytes) { return no_room(bytes, (mg_addr)CALLER()); }

/*
 * The flag malloc-map-from-<KB> (16 to 4096; off by default, to compare on a phone): every block of the app's malloc of
 * that many kilobytes or more is a mapping of its own (mg_mem_alloc), given back whole when it is freed -- its addresses
 * free again for anyone, where the host's heap keeps those of what is freed in its segments for itself (no_room). What it
 * costs: each such block takes its size rounded up to the host's 64 KB of addresses while it lives, and a system call to
 * make and one to free. Its header's offset says so (MAPPED), the mapping's start that far before the block.
 */
#define MAPPED 0x80000000u
static volatile i32 g_map_from = -1;   /* bytes; 0: no block mapped so */

static void map_from_flag(const char *rest, void *user)
{
    long kb = strtol(rest, NULL, 10);
    if (kb >= 16 && kb <= 4096) *(i32 *)user = (i32)(kb << 10);
}

static size_t map_from(void)
{
    if (g_map_from < 0) {
        i32 bytes = 0;
        mg_flags_each("malloc-map-from-", map_from_flag, &bytes);
        if (bytes) mg_info("malloc: every block of %u KB or more is a mapping of its own, given back whole when freed (the flag malloc-map-from-%u)",
                           (unsigned)(bytes >> 10), (unsigned)(bytes >> 10));
        g_map_from = bytes;
    }
    return g_map_from ? (size_t)g_map_from : (size_t)-1;
}

/* For the tests: blocks of `bytes` or more mapped each on its own from now on (0: none; -1: as the flag says). */
void mg_g_malloc_map_from(i32 bytes) { g_map_from = bytes; }

static size_t mapped_span(u32 off, u32 n) { return MG_ALIGN_UP((size_t)off + USABLE(n), (size_t)MG_PAGE); }

static void *mapped_block(size_t align, size_t n, mg_addr caller)
{
    const u32 off = (u32)(align > sizeof(ghdr) ? align : sizeof(ghdr));
    const size_t span = mapped_span(off, (u32)n);
    u8 *base = (u8 *)mg_mem_alloc(span), *p;
    if (!base && no_room(span, caller)) base = (u8 *)mg_mem_alloc(span);
    if (!base) {
        mg_set_errno(GE_NOMEM);
        return NULL;
    }
    p = base + off;
    HDR(p)->offset = off | MAPPED;
    HDR(p)->size = (u32)n;
    counted((i32)n);
    return p;
}

/* The host's part of a block given back: a mapping of its own whole, else the host's heap's block. */
static void host_free(void *p)
{
    const u32 off = HDR(p)->offset;
    if (off & MAPPED) mg_mem_release((u8 *)p - (off & ~MAPPED), mapped_span(off & ~MAPPED, HDR(p)->size));
    else free((u8 *)p - off);
}

/* A block of n bytes at a multiple of align, its header right before it, from a host block made bigger to hold both
   (zeroed by the host for calloc's). */
static void *aligned_block(size_t align, size_t n, bool zero, mg_addr caller)
{
    size_t extra = guarding() ? GUARD : 0, bytes;
    u8 *raw, *p;
    if ((align & (align - 1)) || n > 0x7FFFFF00u - align) {
        mg_set_errno(GE_INVAL);
        return NULL;
    }
    /* (A mapping's pages are zero: calloc's block is made as malloc's.) */
    if (!extra && n >= map_from() && align <= MG_PAGE) return mapped_block(align, n, caller);
    bytes = host_usable(USABLE(n)) + align + sizeof(ghdr) + extra;
    raw = (u8 *)(zero ? calloc(1, bytes) : malloc(bytes));
    if (!raw && no_room(bytes, caller)) raw = (u8 *)(zero ? calloc(1, bytes) : malloc(bytes));
    if (!raw) {
        mg_set_errno(GE_NOMEM);
        return NULL;
    }
    p = (u8 *)MG_ALIGN_UP((mg_addr)raw + sizeof(ghdr), (mg_addr)align);
    HDR(p)->offset = (u32)(p - raw);
    HDR(p)->size = (u32)n;
    if (extra) {
        if (p - raw >= 16) *(mg_addr *)raw = caller;
        memset(p + USABLE(n), 0xFD, GUARD);
        live_add(p);
    }
    counted((i32)n);
    return p;
}

/* malloc's block (zeroed for calloc's): at G_ALIGN after the host's, or made as memalign's where the host gives less or
   the block is big (BIG_BLOCK). */
static void *plain_block(size_t n, bool zero, mg_addr caller)
{
    size_t extra = guarding() ? GUARD : 0, align = block_align(n);
    u8 *raw;
    if (H_ALIGN < G_ALIGN || align > G_ALIGN) return aligned_block(align, n, zero, caller);
    raw = (u8 *)(zero ? calloc(1, USABLE(n) + G_ALIGN + extra) : malloc(USABLE(n) + G_ALIGN + extra));
    if (!raw && no_room(USABLE(n) + G_ALIGN + extra, caller))
        raw = (u8 *)(zero ? calloc(1, USABLE(n) + G_ALIGN + extra) : malloc(USABLE(n) + G_ALIGN + extra));
    if (!raw) {
        mg_set_errno(GE_NOMEM);
        return NULL;
    }
    HDR(raw + G_ALIGN)->offset = (u32)G_ALIGN;
    HDR(raw + G_ALIGN)->size = (u32)n;
    if (extra) {
        *(mg_addr *)raw = caller;
        memset(raw + G_ALIGN + USABLE(n), 0xFD, GUARD);
        live_add(raw + G_ALIGN);
    }
    counted((i32)n);
    return raw + G_ALIGN;
}

/*
 * Who makes the app's malloc's blocks, and of what sizes: whenever a thread has asked for another MADE_SAMPLE bytes, the
 * block that crossed the mark is counted, once for each mark it crossed, for the library that asked (asker) and for its
 * size's class -- the segment heap's ways: its low-fragmentation heap to 16 KB, its blocks of variable size to 128 KB, its
 * pages in a segment to 508 KB, larger ones mapped each alone. The memory lines say it (mg_g_malloc_made), and start
 * again. World of Tanks Blitz's malloc grew from 107 MB to 270 MB in ten seconds on 0.1.0.843, after the WebView of its
 * ads came (whose Chromium allocates in its own mappings and never calls malloc), and nothing said whose. What is made,
 * not what is kept: blocks freed meanwhile count too.
 */
#define MADE_SAMPLE ((u32)256 * 1024)
#define MADE_LIBS 24
static MG_THREAD_LOCAL u32 t_made;     /* bytes asked for since the thread's last mark */
static struct {
    const mg_lib *lib, *via;            /* via: C++'s runtime it was asked for through, or NULL */
    u32 marks;
} g_made[MADE_LIBS];
static u32 g_made_platform, g_made_more, g_made_size[5];
static mg_lock g_made_lock = MG_LOCK_INIT;

static MG_NOINLINE void made_marked(size_t n, mg_addr caller)
{
    const u32 marks = t_made / MADE_SAMPLE;
    const mg_gthread *g = stack_of();
    const mg_lib *via, *lib;
    int i;
    t_made %= MADE_SAMPLE;
    lib = asker(caller, &via, STACK_LO(g), STACK_HI(g));
    mg_lock_acquire(&g_made_lock);
    g_made_size[n <= 16384 ? 0 : n <= 131072 ? 1 : n <= 520192 ? 2 : n <= ((size_t)4 << 20) ? 3 : 4] += marks;
    if (!lib && !via) {
        g_made_platform += marks;
    } else {
        for (i = 0; i < MADE_LIBS && g_made[i].marks && (g_made[i].lib != lib || g_made[i].via != via); i++) {}
        if (i == MADE_LIBS) {
            g_made_more += marks;
        } else {
            g_made[i].lib = lib;
            g_made[i].via = via;
            g_made[i].marks += marks;
        }
    }
    mg_lock_release(&g_made_lock);
}

/* `n` bytes asked for by the code at `caller`: a mark crossed is counted (made_marked). */
static inline void made(size_t n, mg_addr caller)
{
    t_made += n > ((size_t)1 << 30) ? (u32)1 << 30 : (u32)n;
    if (t_made >= MADE_SAMPLE) made_marked(n, caller);
}

bool mg_g_malloc_made(char *out, size_t cap, u64 least)
{
    u32 all = 0, size[5], platform, more, marks[MADE_LIBS];
    const mg_lib *lib[MADE_LIBS], *via[MADE_LIBS];
    static const char *const k_size[5] = { "to 16 KB", "to 128 KB", "to 508 KB", "to 4 MB", "more" };
    size_t at;
    int i, j, n = 0;
    mg_lock_acquire(&g_made_lock);
    for (i = 0; i < 5; i++) all += g_made_size[i];
    if ((u64)all * MADE_SAMPLE < least || !all) {
        mg_lock_release(&g_made_lock);
        return false;
    }
    memcpy(size, g_made_size, sizeof(size));
    platform = g_made_platform;
    more = g_made_more;
    for (i = 0; i < MADE_LIBS && g_made[i].marks; i++, n++) {
        lib[i] = g_made[i].lib;
        via[i] = g_made[i].via;
        marks[i] = g_made[i].marks;
    }
    memset(g_made, 0, sizeof(g_made));
    memset(g_made_size, 0, sizeof(g_made_size));
    g_made_platform = g_made_more = 0;
    mg_lock_release(&g_made_lock);
    if (!cap) return true;
    out[0] = 0;
    at = 0;
    /* (Each piece written while there is room; `at` stays inside `out`.) */
#define MADE_ADD(...)                                                   \
    do {                                                                \
        int w_ = snprintf(out + at, cap - at, __VA_ARGS__);             \
        if (w_ > 0) at = at + (size_t)w_ < cap ? at + (size_t)w_ : cap - 1; \
    } while (0)
    MADE_ADD("%u MB made since the last line (sampled every %u KB); by who asked:", (unsigned)(((u64)all * MADE_SAMPLE) >> 20),
             (unsigned)(MADE_SAMPLE >> 10));
    /* (The most first, to the first eight; and the rest together.) */
    for (j = 0; j < 8; j++) {
        int best = -1;
        for (i = 0; i < n; i++)
            if (marks[i] && (best < 0 || marks[i] > marks[best])) best = i;
        if (best < 0) break;
        if (lib[best] && via[best])
            MADE_ADD("%s %s through %s %u%%", j ? "," : "", mg_ld_lib_name(lib[best]), mg_ld_lib_name(via[best]),
                     (unsigned)((u64)marks[best] * 100 / all));
        else
            MADE_ADD("%s %s %u%%", j ? "," : "", mg_ld_lib_name(lib[best] ? lib[best] : via[best]), (unsigned)((u64)marks[best] * 100 / all));
        marks[best] = 0;
    }
    for (i = 0; i < n; i++) more += marks[i];
    if (platform) MADE_ADD("%s the platform's code %u%%", j ? "," : "", (unsigned)((u64)platform * 100 / all));
    if (more) MADE_ADD("%s others %u%%", j || platform ? "," : "", (unsigned)((u64)more * 100 / all));
    MADE_ADD("; by size:");
    for (i = 0, j = 0; i < 5; i++)
        if (size[i]) MADE_ADD("%s %s %u%%", j++ ? "," : "", k_size[i], (unsigned)((u64)size[i] * 100 / all));
#undef MADE_ADD
    return true;
}

/*
 * For the main thread's census of its native methods (mg_java.c, hot_native): a thread of the runtime's says while it is in
 * malloc, calloc, realloc or free, and counts the calls, itself (mg_dvm_thread.in_malloc, mallocs, frees). What was is put
 * back as it leaves: realloc's malloc and free inside it are realloc's.
 */
static mg_dvm_thread *malloc_in(bool freeing, u8 *was)
{
    mg_dvm_thread *t = mg_dvm_self_existing();
    *was = 0;
    if (!t) return NULL;
    *was = t->in_malloc;
    t->in_malloc = 1;
    if (freeing) t->frees++;
    else t->mallocs++;
    return t;
}

static void malloc_out(mg_dvm_thread *t, u8 was)
{
    if (t) t->in_malloc = was;
}

void *mg_g_malloc(size_t n)
{
    tcache *tc;
    mg_dvm_thread *t;
    void *p = NULL;
    u8 was;
    if (n > 0x7FFFFF00u) {
        mg_set_errno(GE_NOMEM);
        return NULL;
    }
    t = malloc_in(false, &was);
    made(n, (mg_addr)CALLER());
    if ((tc = thread_cache()) != NULL) p = cache_take(tc, n);
    if (!p) p = plain_block(n, false, (mg_addr)CALLER());
    malloc_out(t, was);
    return p;
}

void *mg_g_calloc(size_t n, size_t m)
{
    u64 total = (u64)n * (u64)m;
    tcache *tc;
    mg_dvm_thread *t;
    void *p = NULL;
    u8 was;
    if (total > 0x7FFFFF00u) {
        mg_set_errno(GE_NOMEM);
        return NULL;
    }
    t = malloc_in(false, &was);
    made((size_t)total, (mg_addr)CALLER());
    if ((tc = thread_cache()) != NULL && (p = cache_take(tc, (size_t)total)) != NULL) memset(p, 0, USABLE((size_t)total));
    if (!p) p = plain_block((size_t)total, true, (mg_addr)CALLER());
    malloc_out(t, was);
    return p;
}

void mg_g_free(void *p)
{
    u32 size;
    tcache *tc;
    mg_dvm_thread *t;
    u8 was;
    if (!p) return;
    t = malloc_in(true, &was);
    size = HDR(p)->size;
    if (guarding()) {
        if (guarded_free(p, (mg_addr)CALLER())) counted(-(i32)size);
        malloc_out(t, was);
        return;
    }
    tc = t_cache;
    if (tc) {
        if (cache_put(tc, p, size)) {
            malloc_out(t, was);
            return;
        }
        tc->malloced -= (i32)size;
    } else {
        mg_atomic_add(&g_malloced, -(i32)size);
    }
    host_free(p);
    malloc_out(t, was);
}

/*
 * memalign's block: at `align`, and at least where malloc's of its size is -- a big block at BIG_ALIGN. memalign(16, 300)
 * on 32-bit ARM was at 16 alone, where malloc(300) is at 64 and jemalloc's run of 320-byte blocks leaves one at 64 too.
 */
static void *g_memalign(size_t align, size_t n)
{
    if (align <= G_ALIGN) return mg_g_malloc(n);
    if (align < block_align(n)) align = block_align(n);
    made(n, (mg_addr)CALLER());
    return aligned_block(align, n, false, (mg_addr)CALLER());
}

static void *g_realloc_marked(void *p, size_t n, mg_addr caller);

void *mg_g_realloc(void *p, size_t n)
{
    void *q;
    mg_dvm_thread *t;
    u8 was;
    if (!p) return mg_g_malloc(n);
    t = malloc_in(false, &was);
    q = g_realloc_marked(p, n, (mg_addr)CALLER());
    malloc_out(t, was);
    return q;
}

/* realloc's work, `caller` the code that called it (CALLER() of mg_g_realloc). */
static void *g_realloc_marked(void *p, size_t n, mg_addr caller)
{
    void *q;
    u32 old;
    if (!n) {
        mg_g_free(p);
        return NULL;
    }
    if (n > 0x7FFFFF00u) {
        mg_set_errno(GE_NOMEM);
        return NULL;
    }
    /* (What it grows by is made: made_marked.) */
    if (n > HDR(p)->size) made(n - HDR(p)->size, caller);
    /* The host's bytes behind it the same, and its place what its new size asks for: it stays, the host not asked. */
    if (!guarding() && host_usable(USABLE(n)) == host_usable(USABLE(HDR(p)->size)) && !((mg_addr)p & (block_align(n) - 1))) {
        counted((i32)((u32)n - HDR(p)->size));
        HDR(p)->size = (u32)n;
        return p;
    }
    /* The host's realloc, in place where it can: a block at the quantum or at BIG_ALIGN (or a memalign's of no more) stays
       one, at what its new size asks for (block_align); where the host's new block puts it elsewhere, it is moved inside.
       (Not a block that grows to what is mapped on its own, malloc-map-from: made anew below, as a mapping is not the heap's.) */
    if (!guarding() && H_ALIGN >= G_ALIGN && HDR(p)->offset >= G_ALIGN && HDR(p)->offset <= BIG_ALIGN + sizeof(ghdr) && n < map_from()) {
        u32 was = HDR(p)->size, off = HDR(p)->offset;
        size_t align = block_align(n), keep = USABLE(was) < USABLE(n) ? USABLE(was) : USABLE(n), need;
        u8 *raw = (u8 *)p - off, *grown;
        if (align == G_ALIGN) {
            /* (Its contents first where the smaller block keeps them, G_ALIGN in, and back if the host cannot.) */
            if (off != G_ALIGN) memmove(raw + G_ALIGN, p, keep);
            grown = (u8 *)realloc(raw, USABLE(n) + G_ALIGN);
            if (!grown && no_room(USABLE(n) + G_ALIGN, caller)) grown = (u8 *)realloc(raw, USABLE(n) + G_ALIGN);
            if (!grown) {
                if (off != G_ALIGN) memmove(p, raw + G_ALIGN, keep);
                mg_set_errno(GE_NOMEM);
                return NULL;
            }
            q = grown + G_ALIGN;
        } else {
            need = host_usable(USABLE(n)) + align + sizeof(ghdr);
            if (need < off + keep) need = off + keep;
            grown = (u8 *)realloc(raw, need);
            if (!grown && no_room(need, caller)) grown = (u8 *)realloc(raw, need);
            if (!grown) {
                mg_set_errno(GE_NOMEM);
                return NULL;
            }
            q = (u8 *)MG_ALIGN_UP((mg_addr)grown + sizeof(ghdr), (mg_addr)align);
            if (q != grown + off) memmove(q, grown + off, keep);
        }
        HDR(q)->offset = (u32)((u8 *)q - grown);
        HDR(q)->size = (u32)n;
        counted((i32)((u32)n - was));
        return q;
    }
    /* An aligned block: the host cannot grow it in place and keep the alignment (nor a block's guard). */
    old = HDR(p)->size;
    q = plain_block(n, false, caller);
    if (!q) return NULL;
    memcpy(q, p, USABLE(old) < USABLE(n) ? USABLE(old) : USABLE(n));
    if (guarding()) {
        if (guarded_free(p, caller)) counted(-(i32)old);
    } else {
        mg_g_free(p);
    }
    return q;
}

char *mg_g_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = (char *)mg_g_malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static int g_posix_memalign(void **out, size_t align, size_t n)
{
    void *p;
    if (align < sizeof(void *) || (align & (align - 1))) return GE_INVAL;
    p = g_memalign(align, n);
    if (!p) return GE_NOMEM;
    *out = p;
    return 0;
}

static void *g_aligned_alloc(size_t align, size_t n) { return g_memalign(align, n); }
static void *g_valloc(size_t n) { return g_memalign(MG_PAGE, n); }
static void *g_pvalloc(size_t n) { return g_memalign(MG_PAGE, MG_ALIGN_UP(n, MG_PAGE)); }
static size_t g_malloc_usable_size(const void *p) { return p ? USABLE(HDR(p)->size) : 0; }
static int g_mallopt(int param, int value) { (void)param; (void)value; return 1; }
static int g_malloc_trim(size_t pad) { (void)pad; return 0; }

/* bionic's struct mallinfo: ten size_t's, returned by value. */
typedef struct g_mallinfo_t {
    size_t arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost;
} g_mallinfo_t;

static g_mallinfo_t g_mallinfo(void)
{
    g_mallinfo_t m;
    u64 used = mg_mem_usage();
    memset(&m, 0, sizeof(m));
#if MG_GUEST_LP64
    m.uordblks = (size_t)used;
#else
    m.uordblks = used > 0xFFFFFFFFu ? 0xFFFFFFFFu : (size_t)used;
#endif
    m.arena = m.uordblks;
    return m;
}

static void *g_reallocarray(void *p, size_t n, size_t m)
{
    u64 total = (u64)n * (u64)m;
    if (total > 0x7FFFFF00u) {
        mg_set_errno(GE_NOMEM);
        return NULL;
    }
    return mg_g_realloc(p, (size_t)total);
}

/*
 * The C++ runtime's allocation functions, for apps that link the system's minimal libstdc++. Their names say size_t's
 * type as the Itanium ABI mangles it: unsigned int (j) in 32-bit Android, unsigned long (m) in 64-bit.
 */
#if MG_GUEST_LP64
#define CXX_SIZE "m"
#else
#define CXX_SIZE "j"
#endif
static void *g_new(size_t n)
{
    void *p = mg_g_malloc(n ? n : 1);
    if (!p) mg_guest_fatal("guest: operator new(%u) failed", (unsigned)n);
    return p;
}
static void *g_new_nothrow(size_t n, const void *tag) { (void)tag; return mg_g_malloc(n ? n : 1); }
static void g_delete(void *p) { mg_g_free(p); }
static void g_delete_nothrow(void *p, const void *tag) { (void)tag; mg_g_free(p); }
static void g_delete_sized(void *p, size_t n) { (void)n; mg_g_free(p); }

/* -------------------------------------------------------------------- mmap
 *
 * Anonymous memory and private copies of files, and shared memory: a MAP_SHARED mapping of an ashmem region or a memfd is
 * a view of the region's own pages (mg_fd_shm_map), so that every mapping of it, in any thread, is the same memory, as on
 * Linux. Chromium moves everything between its browser and its renderer through such regions (Mojo's data pipes, which
 * carry a page's bytes), mapping one twice: with each mapping a copy of the region, the renderer read nothing of what the
 * network wrote, and every page the WebView loaded was empty. A region asked for as
 * writable and executable at once -- a JIT's code heap -- is so on the host where
 * the phone allows it (mg_mem_rwx, the plain VirtualProtect; flag no-rwx: never),
 * and V8's code, written while it runs, costs no fault. Where it does not, it is
 * writable until something executes in it and executable until something writes
 * to it: the fault handler flips the page (mg_mmap_fix_fault), a fault and a
 * flip for every write after a run.
 * So are the pages of the app's own libraries it asks so of, to patch its code
 * (an inline hook: Instagram's libdistract rewrites a function of its
 * libc++_shared.so, and ended on the write while the page stayed executable).
 *
 * Anonymous memory mapped with no access (PROT_NONE) is address space and nothing more, as on Linux: reserved, not
 * committed, until mprotect gives some of it access (committed then, zeroed the first time); mapped again over itself
 * with no access (MAP_FIXED, PROT_NONE), what was there is given back, as Linux gives zeroed pages for it. Allocators
 * reserve that way and commit what they use: Chromium's PartitionAlloc its 2 MB super pages, a Chromium browser's linker
 * the range its library goes into. Each was committed whole before, and Windows counts committed memory against the app's
 * limit whether it is touched or not: a WebView in Spotify ended out of memory with 1586 MB committed and 307 MB of
 * address space free.
 *
 * A file mapped read-only and shared (MAP_SHARED, PROT_READ, the descriptor opened read-only) is a view of the file
 * itself (mg_fd_file_map), which costs the app no memory of its own: the WebView maps its ICU data and its .pak files so,
 * 55 MB of them, each read into memory of the app's before. So is a private read-only mapping of a file of the host's
 * own that nobody here writes (mg_fd_host_file_map: Windows's fonts, which Skia and FreeType map so, 13 to 21 MB each for
 * Chinese, Japanese and Korean, for as long as a typeface is used); making such a mapping writable later is refused
 * (EACCES), which nothing that maps a font does. So is a shared mapping that may be written, of a file opened for reading
 * and writing, where the Java runtime's own code makes it (mg_fd_file_map_shared: dex2oat's vdex and swap file, see mmap).
 * Any other mapping of a file is a copy of what it holds.
 *
 * Anonymous memory an allocator is done with and gives back with madvise (MADV_DONTNEED, MADV_FREE) is the system's
 * again: its readable and writable pages are decommitted, and stay the app's -- touched again, a page is committed again,
 * zero, as Linux gives it (mg_mmap_fix_fault), and so is one the system itself is about to write into, which would refuse
 * rather than fault (before_system_write). Chromium's PartitionAlloc gives its free pages back so, and V8 the pages of its
 * heap; madvise did nothing before, and Play Store with Google's sign-in page had 1593 MB committed of its 2 GB when the
 * WebView ended. PartitionAlloc also counts on a page given back being zero when it is used again, as a block that has
 * to be zero is then not cleared.
 *
 * Save Go's (madvise by number from a library of Go's, mg_ld_lib_is_go): its runtime cuts its goroutines' stacks from its
 * heap, whose free pages its scavenger gives back so, and soon puts a goroutine on such pages; the first touch of one is
 * then the goroutine's own, on its stack, with the stack pointer on that page, and Windows lays a fault's records right
 * below the stack pointer, there being no other stack for them: it cannot, and ends the process before any handler runs
 * (a Go library's 1000 goroutines with 64 KB frames: every run that gave its heap back between two rounds of them). Go
 * says nothing when it uses such a page again (on Linux it need not), and GODEBUG=harddecommit, which would have it map
 * them again first, never reaches a library of Go's on Android: its _rt0_*_android_lib hands the runtime an argv of
 * "gojni" and no environment. Its pages are given back and committed again at once: zero when next touched, their
 * memory the system's, still counted against the commit limit. (POSIX's fault handler has a stack of its own,
 * host/mg_host_posix.c.)
 */
#define G_PROT_READ 1
#define G_PROT_WRITE 2
#define G_PROT_EXEC 4
#define G_MAP_SHARED 1
#define G_MAP_FIXED 0x10
#define G_MAP_ANONYMOUS 0x20
#define G_MAP_FAILED ((void *)(mg_addr)-1)

/* Whether a copy-on-write view of the runtime's was made (region.cow): the faults to look for one (fix_fault_kind). */
static volatile i32 g_cow_views;
/* The tests' copy-on-write views of any code's private file mappings, not the runtime's alone (mg_mmap_set_cow_any). */
static volatile i32 g_cow_any;

void mg_mmap_set_cow_any(int on) { g_cow_any = on ? 1 : 0; }

/*
 * Writable shared views of files (mmap, "Writable, by the Java runtime's own code"): how many were made, and the tests'
 * switch that makes one for any code's writable shared mapping of a regular file, not the runtime's alone. The flag
 * mmap-shared-copies: none, the runtime's such mappings copies as before.
 */
static volatile i32 g_shared_views, g_shared_views_any, g_shared_copies_flag = -1;

void mg_mmap_set_shared_views_any(int on) { g_shared_views_any = on ? 1 : 0; }
u32 mg_mmap_shared_views(void) { return (u32)g_shared_views; }

static bool shared_view_wanted(mg_addr caller)
{
    mg_addr site;
    const mg_lib *maker;
    if (g_shared_views_any) return true;
    if (g_shared_copies_flag < 0) g_shared_copies_flag = mg_flag("mmap-shared-copies") ? 1 : 0;
    if (g_shared_copies_flag) return false;
    site = mg_bionic_syscall_site();
    maker = mg_ld_lib_of((const void *)MG_CODE_ADDR(site ? site : caller));
    return maker && mg_ld_lib_is_runtime(maker);
}

typedef struct region {
    u8 *base;
    size_t size;
    bool wx;               /* some page was asked for as writable and executable */
    /*
     * Which pages the app still has, a bit each. The host gives address
     * space back only a whole reservation at a time, and apps unmap in
     * pieces (an allocator maps a little more than it wants, unmaps the end
     * to line the block up, and unmaps the rest when it is done with it):
     * the reservation goes when its last page has. Without this count the
     * second unmapping looked like one more piece, and the addresses of
     * every big block an engine ever freed stayed taken (755 MB of a 2 GB
     * process, with Unity, half a minute in).
     */
    u8 *live;
    u32 live_pages;
    /* Reserved on the host a piece of PIECE bytes at a time from its base, the last piece perhaps shorter (see "pieces"). */
    bool pieced;
    /*
     * A shared mapping of a file (MAP_SHARED) that is the layer's own copy of its bytes: the file, held, and which of its
     * bytes the region holds from its base. What the app writes into a writable one (PROT_WRITE, `write_back`) is written
     * back to the file at msync, at munmap, and when the app ends (mg_mem_write_back) -- not as it is written, as the
     * kernel would. What is written to the file through a descriptor is copied into every such mapping of it as it is
     * written (mg_mem_file_written), into pages made writable for the copy where they are not: `file_prot` is the access
     * they were mapped with, for a host that cannot say a page's (mg_mem_page_state).
     */
    void *file;
    u64 file_offset;
    size_t file_bytes;
    bool write_back;
    int file_prot;
    /* A view of shared memory (mg_fd_shm_map): unmapped, not released, when its last page goes; its pages stay till then. */
    void *view;
    size_t view_size;
    /* A read-only view of a file that other mappings of the same bytes share (view_again): how many regions have it, NULL for one. */
    volatile i32 *view_users;
    /* Anonymous memory, all of it (no file was mapped into it): what madvise may give back. */
    bool anon;
    /*
     * A private view of a file the runtime's code mapped (mmap, "the Java runtime's own"): copy-on-write, read-only on the
     * host until a page is written, which `cow_write` allows (the access the app last gave it): the write's fault makes that
     * page a copy of its own (fix_fault_kind).
     */
    bool cow, cow_write;
    /* Some page of it was mapped or made accessible (mmap's or mprotect's protection not PROT_NONE): see hint_followed. */
    bool opened;
    /* Which pages madvise gave back and nothing has touched since, a bit each (gone_mark); NULL until the first. */
    u8 *gone;
    u32 gone_pages;
    /*
     * Which of those were never touched since it was mapped as zero shared memory, committed as touched (zero_lazy_wanted):
     * their first touch is no page "touched again" after madvise (g_taken_again). NULL for a region not mapped so.
     */
    u8 *zero;
    u32 zero_pages;
    /* Which pages the app made no-access itself (mmap or mprotect with PROT_NONE), a bit each: a fault there is the app's. */
    u8 *noaccess;
    /*
     * The library whose code mapped it (a system call's place by number, else libc's caller; NULL: none known, the layer's
     * own among them), and whether that was Go's runtime, by number from a library of Go's: whose the census of the
     * addresses says it is (mg_mmap_whose).
     */
    const mg_lib *maker;
    bool go;
    /* Its own number, given as it went into the list (g_region_serial): a write-back knows it again by it, the lock let go meanwhile. */
    u32 serial;
    /*
     * The file mapped into it, as /proc/self/maps and /proc/self/map_files say it (mg_mmap_files): its guest path
     * (malloc'd; NULL for anonymous and shared memory, and for a file mapped over a mapping there was), its inode, which
     * of the file's bytes the region's base holds, and the access and sharing it was mapped with.
     */
    char *path;
    u32 path_ino;
    u64 path_offset;
    u8 path_prot;
    bool path_shared;
    /*
     * A private mapping of shared memory: the region's name (ashmem's, malloc'd; NULL for none), for the census alone -- ART
     * maps each of its spaces so ("dalvik-main space", "dalvik-LinearAlloc", "dalvik-data-code-cache"), and the census said
     * all of them as "libart.so 242 MB (anonymous)" (Facebook, 0.1.0.950).
     */
    char *shm_name;
    struct region *next, *file_next;
} region;

/*
 * A new region's file (region.path): the guest path of the regular file `fd` names, NULL for anything else. Taken before
 * the region goes into the list, out of the mappings' lock: the descriptors' lock is never taken under it.
 */
static void region_name(region *r, int fd, u64 offset, int prot, int flags)
{
    r->path = mg_fd_file_path(fd, &r->path_ino);
    r->path_offset = offset;
    r->path_prot = (u8)(prot & 7);
    r->path_shared = (flags & G_MAP_SHARED) != 0;
}

/*
 * Pieces. The host gives addresses back only a whole reservation at a time, so the addresses of a mapping the app unmaps
 * part of stay taken until it has unmapped the rest (region.live). An app that reserves a range and gives back what it did
 * not use kept all of it: Chrome's linker reserves 192 MB for its libchrome.so (101 MB), has the library loaded at the
 * range's start (android_dlopen_ext) and unmaps the rest, and on the HP Elite x3 (0.1.0.782) the browser's range and its
 * renderer's held 186 MB of addresses that neither used, in a 2 GB process whose largest free stretch was 3 MB when ANGLE
 * lost Chrome's GPU contexts for want of room, and whose next renderer found no 101 MB for its copy of the library.
 *
 * So a big reservation of the app's -- anonymous, with no access, 16 MB or more -- is made of pieces of a megabyte, each a
 * reservation of its own on the host (pieces_make). A piece none of whose pages the app has any more is given back to the
 * system as the app unmaps its last page, and the region is cut there (region_cut): it ends before the piece, and what
 * follows is a region of its own. A piece the app still has a page of stays whole, so of what Chrome's linker gives back
 * less than a megabyte is kept. The host takes commit, protection and decommit over such a region a reservation at a time
 * (host/mg_host_win32.c, by_allocation). On a 64-bit host addresses are not short, and a reservation stays whole there
 * (mg_mmap_set_pieces has the tests try pieces anywhere).
 */
#define PIECE (1u << 20)
#define PIECED_MIN (16u << 20)

static volatile i32 g_pieces = -1;          /* -1: as the host is (pieces on a 32-bit one); 0 or 1: as the tests set it */
static u64 g_pieces_given;                  /* the bytes of pieces given back so far (mg_mmap_pieces_given) */

void mg_mmap_set_pieces(int on) { g_pieces = on < 0 ? -1 : on ? 1 : 0; }

static bool pieces_wanted(size_t reserve, int prot, int flags)
{
    if ((prot & 7) || !(flags & G_MAP_ANONYMOUS) || (flags & (G_MAP_SHARED | G_MAP_FIXED)) || reserve < PIECED_MIN) return false;
    return g_pieces < 0 ? sizeof(void *) == 4 : g_pieces > 0;
}

/*
 * And ART's main space, where the heap has a growth limit below its capacity (mg_mmap_set_heap_pieces, artvm/mg_artvm.c,
 * "the heap's tail"): ART maps it as a new ashmem region, "dalvik-main space", MAP_PRIVATE and readable and writable, its
 * whole capacity at once, and gives its end back as it clamps its growth limit (Heap::ClampGrowthLimit unmaps the space
 * past the limit, as Android does for an app without largeHeap). Reserved whole, the 64 MB ART let go of stayed reserved
 * as long as the space, which is to the end of the process: a pieced main space gives them back, a megabyte at a time.
 * Facebook under ART (0.1.0.950, HP Elite x3) ended with the largest free stretch 7 MB and 256 MB reserved for a heap of
 * 138 MB at its most.
 */
static volatile i32 g_heap_pieces;

void mg_mmap_set_heap_pieces(int on) { g_heap_pieces = on ? 1 : 0; }

static bool heap_pieces_wanted(int fd, bool private_shm, size_t reserve, int flags)
{
    if (!g_heap_pieces || !private_shm || (flags & G_MAP_FIXED) || reserve < PIECED_MIN) return false;
    if (!(g_pieces < 0 ? sizeof(void *) == 4 : g_pieces > 0)) return false;
    return mg_fd_shm_named(fd, "dalvik-main space");
}

/* Piece k's bytes in a pieced region of `size` bytes. */
static size_t piece_size(size_t size, size_t k) { return size - k * PIECE < PIECE ? size - k * PIECE : PIECE; }
static size_t piece_count(size_t size) { return (size + PIECE - 1) / PIECE; }

/*
 * `size` bytes at `p`, reserved whole on the host, made pieces there: given back, and reserved again a piece at a time.
 * 1 when made; 0 when not, `p` reserved whole again; -1 when another thread took some of the range meanwhile and it could
 * not be had whole again either: `p` is reserved no more.
 */
static int pieces_make(u8 *p, size_t size)
{
    size_t k, n = piece_count(size);
    mg_mem_release(p, size);
    for (k = 0; k < n; k++)
        if (mg_mem_reserve_at(p + k * PIECE, piece_size(size, k)) != p + k * PIECE) break;
    if (k == n) return 1;
    while (k-- > 0) mg_mem_release(p + k * PIECE, piece_size(size, k));
    return mg_mem_reserve_at(p, size) == p ? 0 : -1;
}

/* Pieces [from, to) of a pieced region of `size` bytes at `base`, given back to the host. */
static void pieces_release(u8 *base, size_t size, size_t from, size_t to)
{
    for (; from < to; from++) mg_mem_release(base + from * PIECE, piece_size(size, from));
}

/*
 * Where what is big and lasts goes. Windows hands out addresses from the bottom up, the lowest free range that holds an
 * allocation, and there is everything of the process's that comes and goes: threads' stacks, the heaps' segments, the Java
 * heap's arenas, the app's small mappings, Direct3D's own memory. A library's image and a big reservation of the app's went
 * there too, among them, and when one of the app's processes ended, the range its libchrome.so (101 MB) had held was the
 * lowest hole that held the next small allocation, and the next: on the HP Elite x3 (0.1.0.792) Chrome's two utility
 * processes gave back two such ranges as they ended, and half a minute later the process had 358 MB of addresses free in
 * no stretch of more than 17 MB. The renderer Chrome started for a Google search found no room for its copy of the
 * library, and Direct3D none for a texture of 14 MB, on which ANGLE's GPU context was lost.
 *
 * So on a 32-bit host they are reserved at the top of what is free (mg_mem_reserve_high): a library's image (ld/mg_ld.c)
 * and a big reservation of the app's, made of pieces (Chrome's linker's 192 MB for its library). What comes and goes fills
 * the holes at the bottom first and reaches the top only once nothing below has room; a process's copies that end leave
 * their range at the top, where the next process's copies go. Android gives each process addresses of its own; this keeps
 * the processes' libraries apart from the rest of one. On a 64-bit host addresses are not short and nothing changes
 * (mg_mmap_set_high has the tests try it there).
 */
static volatile i32 g_high = -1;           /* -1: as the host is (at the top on a 32-bit one); 0 or 1: as the tests set it */

void mg_mmap_set_high(int on) { g_high = on < 0 ? -1 : on ? 1 : 0; }

static bool lasting_high(void) { return g_high < 0 ? sizeof(void *) == 4 : g_high > 0; }

void *mg_mem_reserve_lasting(size_t size) { return lasting_high() ? mg_mem_reserve_high(size) : mg_mem_reserve(size); }

/*
 * The two ends. What the app maps -- its anonymous mappings of every size, and its views of shared memory and of files
 * (host/mg_host_win32.c, view_high) -- goes at the top of what is free as well, on a 32-bit host, and the bottom is left to
 * what the system and the core allocate there: Direct3D's memory, the heaps, the threads' stacks, the Java heap's arenas.
 * Each end then packs itself, and what is free gathers between them in one stretch.
 *
 * At the bottom the two were mixed, and each one's coming and going cut up the other's room. Chrome running Speedometer
 * (HP Elite x3, 0.1.0.799) took and gave back V8's 256 KB pages some 28000 times in eight minutes, and Chrome's shared
 * memory between its processes by the hundred, among the textures Direct3D made and freed for its tiles: after four
 * minutes the process had 280 MB of addresses free in no stretch of more than 12 MB, Direct3D found no room for a 14 MB
 * buffer of the 1440x2560 screen, Skia lost its context on that and the page was never drawn again; the next renderer had
 * found no 101 MB for its libchrome.so before that. A process's pages go where pages of its were, among their own kind.
 *
 * The images of libraries and the big reservations of pieces are at the top already (above); a process's copy that ends
 * leaves its range among the app's mappings, which fill it from above, and the next copy goes into the free stretch
 * between the ends. Under the flag mmap-low the app's mappings and views go where Windows puts them, as before, to
 * compare. On a 64-bit host nothing changes.
 */
static volatile i32 g_app_high = -1;       /* -1: not known yet; 0 or 1 */

void mg_mmap_set_app_high(int on)
{
    g_app_high = on < 0 ? -1 : on ? 1 : 0;
    mg_views_set_high(on);
}

static bool app_high(void)
{
    i32 on = g_app_high;
    if (on < 0) {
        on = lasting_high() && !mg_flag("mmap-low") ? 1 : 0;
        if (!on) mg_views_set_high(0);
        g_app_high = on;
    }
    return on > 0;
}

/* A reservation of the app's (`app`; Go's runtime's arenas are not, which grow upward from where its hints say) or one that lasts. */
static void *reserve_app(size_t size, bool lasting, bool app)
{
    return lasting || (app && app_high()) ? mg_mem_reserve_lasting(size) : mg_mem_reserve(size);
}

/* How many of a byte's bits are set. (MSVC compiles this too, which has no __builtin_popcount.) */
static u32 bits_of(u8 b)
{
    b = (u8)(b - ((b >> 1) & 0x55));
    b = (u8)((b & 0x33) + ((b >> 2) & 0x33));
    return (u32)((b + (b >> 4)) & 0x0F);
}

/* Of byte `b` of a page bitmap, the bits of pages [page, end) (page < end, one of them in it). */
static u8 bits_in(size_t b, size_t page, size_t end)
{
    u8 in = 0xFF;
    if (b == page >> 3) in &= (u8)(0xFFu << (page & 7));
    if (b == (end - 1) >> 3) in &= (u8)(0xFFu >> (7 - ((end - 1) & 7)));
    return in;
}

/* Marks the pages of [offset, offset + size) of a region as the app's or not; both are multiples of a page. */
static void region_mark(region *r, size_t offset, size_t size, bool on)
{
    const size_t page = offset / MG_PAGE, end = (offset + size) / MG_PAGE;
    size_t b;
    for (b = page >> 3; page < end && b <= (end - 1) >> 3; b++) {
        const u8 in = bits_in(b, page, end), change = (u8)((on ? ~r->live[b] : r->live[b]) & in);
        if (!change) continue;
        r->live[b] ^= change;
        if (on) r->live_pages += bits_of(change);
        else r->live_pages -= bits_of(change);
    }
}

static region *g_regions;
static mg_lock g_region_lock = MG_LOCK_NAMED("the app's mappings' lock");

bool mg_mmap_fork_unsupported(void)
{
    bool unsupported = false;
    mg_lock_acquire(&g_region_lock);
    for (const region *r = g_regions; r && !unsupported; r = r->next)
        unsupported = r->write_back || (r->path_shared && (r->anon || !r->path)) || (r->view && !r->path);
    mg_lock_release(&g_region_lock);
    return unsupported;
}
/*
 * Who holds g_region_lock, since when and where it was taken: the hang observer says it when the lock stands still
 * (mg_bionic.c). Aurora Store's sign-in page stood still on a Lumia 650 (650) with the lock held by a thread the log did
 * not name -- every mmap, munmap, mprotect and madvise waited, and Chromium's threads with them -- and the UI thread waited
 * for it as the app was suspended. A thread that takes it again while it holds it is said at once: that is a thread
 * stuck for good (a fault met under the lock, whose handling maps).
 */
static mg_holder g_region_hold = MG_HOLDER_INIT;
static void region_taken(const char *site) { mg_holder_take(&g_region_hold, site); }
static void region_wanted(const char *site)
{
    static volatile i32 said;
    if (mg_holder_mine(&g_region_hold) && !mg_atomic_xchg(&said, 1))
        mg_log(MG_LOG_ERROR, "mem: the mappings' lock is taken again in %s by the thread that holds it since %s: this thread stops for good",
               site, g_region_hold.what ? g_region_hold.what : "?");
}
#define mg_lock_acquire(l) ((l) == &g_region_lock ? (region_wanted(__func__), mg_lock_acquire(l), region_taken(__func__)) : mg_lock_acquire(l))
#define mg_lock_try(l) ((l) == &g_region_lock ? (mg_lock_try(l) ? (region_taken(__func__), true) : false) : mg_lock_try(l))
#define mg_lock_release(l) ((l) == &g_region_lock ? mg_holder_let_go(&g_region_hold) : (void)0, mg_lock_release(l))

bool mg_mem_lock_look(mg_hold_seen *seen) { return mg_holder_look(&g_region_hold, seen, NULL, 0); }
bool mg_mem_lock_mine(void) { return mg_holder_mine(&g_region_hold); }

void mg_g_mapped_addresses(u64 *spanned, u64 *reserved)
{
    region *r;
    *spanned = *reserved = 0;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next) {
        *spanned += r->size;
        *reserved += mg_host_reserved_in(r->base, r->size);
    }
    mg_lock_release(&g_region_lock);
}

/*
 * Of the addresses the app's mappings span, those the app has not got: unmapped in pieces (an allocator's ends cut off a
 * block it lined up) or past its last page to the host's 64 KB, and kept reserved until the rest of the mapping goes.
 */
u64 mg_mmap_kept_unmapped(void)
{
    region *r;
    u64 n = 0;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next)
        if (!r->view && r->size > (size_t)r->live_pages * MG_PAGE) n += r->size - (size_t)r->live_pages * MG_PAGE;
    mg_lock_release(&g_region_lock);
    return n;
}

/*
 * Marks pages of [offset, offset + size) of a region as given back by madvise or not, as region_mark marks; only pages the
 * app has are marked. g_gone counts them in every region, so that nothing is looked up while there are none. Under the lock.
 */
static volatile i32 g_gone;
/*
 * And by the megabyte of the addresses they are in (of 64-bit addresses several share a count): whether there is one near some address is asked before each
 * read of a file (before_system_write), and was found out by a walk through the app's mappings, nine hundred of them in the Play Store.
 */
static volatile i32 g_gone_in[4096];

static bool gone_near(const void *p, size_t size)
{
    mg_addr a;
    if ((size >> 20) >= 4095 || (mg_addr)p + size - 1 < (mg_addr)p) return true;
    for (a = (mg_addr)p >> 20; a <= ((mg_addr)p + size - 1) >> 20; a++) if (g_gone_in[a & 4095] > 0) return true;
    return false;
}

/* The eight pages from `at` on whose bits are in `change`, counted in or out. */
static void gone_count(mg_addr at, u8 change, bool on)
{
    int k;
    if (at >> 20 == (at + 8 * MG_PAGE - 1) >> 20) {
        mg_atomic_add(&g_gone_in[(at >> 20) & 4095], on ? (i32)bits_of(change) : -(i32)bits_of(change));
        return;
    }
    for (k = 0; k < 8; k++) if (change >> k & 1) mg_atomic_add(&g_gone_in[((at + (mg_addr)k * MG_PAGE) >> 20) & 4095], on ? 1 : -1);
}

static void gone_mark(region *r, size_t offset, size_t size, bool on)
{
    const size_t page = offset / MG_PAGE, end = (offset + size) / MG_PAGE;
    u32 n = 0;
    size_t b;
    if (!r->gone) {
        if (!on) return;
        r->gone = (u8 *)mg_alloc(r->size / MG_PAGE / 8 + 1);
    }
    for (b = page >> 3; page < end && b <= (end - 1) >> 3; b++) {
        const u8 in = bits_in(b, page, end), change = (u8)(in & (on ? r->live[b] & ~r->gone[b] : r->gone[b]));
        if (!change) continue;
        r->gone[b] ^= change;
        n += bits_of(change);
        gone_count((mg_addr)r->base + (mg_addr)b * 8 * MG_PAGE, change, on);
        /* (Not given back any more: not a zero page untouched either.) */
        if (!on && r->zero && (r->zero[b] & change)) {
            r->zero_pages -= bits_of((u8)(r->zero[b] & change));
            r->zero[b] &= (u8)~change;
        }
    }
    if (on) r->gone_pages += n;
    else r->gone_pages -= n;
    if (n) mg_atomic_add(&g_gone, on ? (i32)n : -(i32)n);
}

static bool gone_has(const region *r, size_t page) { return r->gone && (r->gone[page >> 3] & (1u << (page & 7))) != 0; }

/* Marks pages of [offset, offset + size) of a region as no-access by the app's own choice or not. Under the lock. */
static void noaccess_mark(region *r, size_t offset, size_t size, bool on)
{
    size_t page = offset / MG_PAGE, end = (offset + size) / MG_PAGE, b;
    if (!r->noaccess) {
        if (!on) return;
        r->noaccess = (u8 *)mg_alloc(r->size / MG_PAGE / 8 + 1);
    }
    if (end > r->size / MG_PAGE) end = r->size / MG_PAGE;
    for (b = page >> 3; page < end && b <= (end - 1) >> 3; b++) {
        if (on) r->noaccess[b] |= bits_in(b, page, end);
        else r->noaccess[b] &= (u8)~bits_in(b, page, end);
    }
}

static bool noaccess_has(const region *r, size_t page) { return r->noaccess && (r->noaccess[page >> 3] & (1u << (page & 7))) != 0; }
static bool live_has(const region *r, size_t page) { return (r->live[page >> 3] & (1u << (page & 7))) != 0; }

/*
 * What was last done to the access of the app's anonymous memory and to what of it is committed, for a fault that finds a
 * page in a state it should not be in (mg_mmap_fix_fault says those of its page): D madvise gave it back, N mapped again
 * with no access, U unmapped, P made no-access, A given access, F committed again when touched, S committed again for the
 * system to write into, Z mapped as zero shared memory, committed as touched (zero_lazy_wanted).
 */
typedef struct mem_event {
    u32 ms, thread;
    mg_addr at;
    u32 size;
    char kind;
} mem_event;
#define MEM_EVENTS 4096
static mem_event g_mem_events[MEM_EVENTS];
static volatile i32 g_mem_event_next;

static void mem_note(char kind, const void *at, size_t size)
{
    mem_event *e = &g_mem_events[(u32)(mg_atomic_add(&g_mem_event_next, 1) - 1) % MEM_EVENTS];
    e->ms = (u32)(mg_time_monotonic_ns() / 1000000ull);
    e->thread = mg_thread_self_id();
    e->at = (mg_addr)at;
    e->size = (u32)size;
    e->kind = kind;
}

/* The events of the page at `page`, oldest first, into `out`. */
static void mem_events_of(const u8 *page, char *out, size_t cap)
{
    u32 end = (u32)g_mem_event_next, count = end < MEM_EVENTS ? end : MEM_EVENTS, i;
    size_t n = 0;
    out[0] = 0;
    for (i = end - count; i != end && n + 64 < cap; i++) {
        const mem_event *e = &g_mem_events[i % MEM_EVENTS];
        if ((mg_addr)page >= e->at && (mg_addr)page < e->at + e->size)
            n += (size_t)snprintf(out + n, cap - n, " %c %08x+%u at %u ms by %u;", e->kind, (unsigned)e->at, (unsigned)e->size, (unsigned)e->ms,
                                  (unsigned)e->thread);
    }
}

/* The pages given back in [offset, offset + size) of a region, committed again (zero) and the app's as before. Under the lock. */
static u64 g_taken_again, g_given_back, g_zero_touched;
static bool gone_back(region *r, size_t offset, size_t size)
{
    size_t page = offset / MG_PAGE, end = (offset + size + MG_PAGE - 1) / MG_PAGE, first;
    bool ok = true;
    if (!r->gone_pages) return true;
    if (end > r->size / MG_PAGE) end = r->size / MG_PAGE;
    while (page < end) {
        if (!gone_has(r, page)) {
            page++;
            continue;
        }
        for (first = page; page < end && gone_has(r, page); page++) {}
        if (mg_mem_commit(r->base + first * MG_PAGE, (page - first) * MG_PAGE, MG_PROT_RW)) {
            size_t i, zero = 0;
            /* (Pages of zero shared memory touched the first time: not "touched again", zero_lazy_wanted.) */
            if (r->zero_pages)
                for (i = first; i < page; i++) zero += (r->zero[i >> 3] >> (i & 7)) & 1;
            gone_mark(r, first * MG_PAGE, (page - first) * MG_PAGE, false);
            g_taken_again += (u64)(page - first - zero) * MG_PAGE;
            g_zero_touched += (u64)zero * MG_PAGE;
            mem_note('F', r->base + first * MG_PAGE, (page - first) * MG_PAGE);
        } else {
            ok = false;
        }
    }
    return ok;
}

/* Memory the system itself is about to write into (mg_mem_set_before_system_write): the pages of it given back, committed again. */
static MG_HOSTCB void before_system_write(void *p, size_t size)
{
    u8 *at = (u8 *)p, *end = at + size;
    region *r;
    bool held;
    if (!g_gone || !size || !gone_near(p, size)) return;
    /*
     * A thread that holds the lock already goes on under it. The write-back read the file into g_file_chunk under the lock,
     * and the host's read asks here first: once the app had given pages back (madvise -- Chromium's PartitionAlloc and V8 do
     * it all the time), the 5-second write-back took the lock again, its thread stopped for good, and every mmap, munmap,
     * mprotect and madvise of the app's with it -- Aurora Store's and Gmail's Google sign-in pages stood still on a Lumia 650
     * (650; 651's hang report: "the mappings' lock is taken again in before_system_write ... since mg_mem_write_back_all").
     * No file is read under the lock any more (write_back_out); this stays for whatever else reads under it.
     */
    held = mg_holder_mine(&g_region_hold);
    if (!held) mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next) {
        u8 *lo, *hi;
        if (!r->gone_pages || r->base >= end || r->base + r->size <= at) continue;
        lo = at > r->base ? at : r->base;
        hi = end < r->base + r->size ? end : r->base + r->size;
        gone_back(r, (size_t)(lo - r->base), (size_t)(hi - lo));
    }
    if (!held) mg_lock_release(&g_region_lock);
}

static volatile i32 g_file_copies;   /* regions holding a file: while there are none, a write to a file looks for none */

/* Only file copies need to see a write. A busy app can have thousands
 * of unrelated anonymous mappings. Updated under g_region_lock. */
static region *g_with_file;

static void with_file_add(region *r)
{
    r->file_next = g_with_file;
    g_with_file = r;
    mg_atomic_add(&g_file_copies, 1);
}

static void with_file_drop(region *r)
{
    region **link = &g_with_file;
    while (*link && *link != r) link = &(*link)->file_next;
    if (!*link) return;
    *link = r->file_next;
    r->file_next = NULL;
    mg_atomic_add(&g_file_copies, -1);
}


/* Bytes copied into a region's pages, which the app may hold read-only: made writable for the copy, then given back the
   access they had. Pages the app unmapped, and pages not committed, are left. Under the lock. */
static void copy_into(region *r, u8 *to, const u8 *from, size_t n)
{
    u8 *page = (u8 *)MG_ALIGN_DOWN((mg_addr)to, (mg_addr)MG_PAGE);
    for (; page < to + n; page += MG_PAGE) {
        size_t index = (size_t)(page - r->base) / MG_PAGE;
        u8 bit = (u8)(1u << (index & 7));
        u8 *lo = page < to ? to : page, *hi = page + MG_PAGE < to + n ? page + MG_PAGE : to + n;
        bool committed = true, writable;
        int prot = -1;
        if (!(r->live[index >> 3] & bit)) continue;
        if (!mg_mem_page_state(page, &committed, &prot)) prot = r->noaccess && (r->noaccess[index >> 3] & bit) ? MG_PROT_NONE : r->file_prot;
        if (!committed) continue;
        writable = prot == MG_PROT_RW || prot == MG_PROT_RWX;
        if (!writable && !mg_mem_protect(page, MG_PAGE, MG_PROT_RW)) continue;
        memcpy(lo, from + (lo - to), (size_t)(hi - lo));
        if (!writable) {
            mg_mem_protect(page, MG_PAGE, prot < 0 ? MG_PROT_R : prot);
            if (prot == MG_PROT_RX) mg_icache_flush(page, MG_PAGE);
        }
    }
}

/* `n` bytes written to `file` at `at`, into each region but `skip` that holds a copy of some of them. Under the lock. */
static void copies_written(const region *skip, const void *file, u64 at, const u8 *buf, size_t n)
{
    region *r;
    for (r = g_with_file; r; r = r->file_next) {
        u64 lo, hi;
        if (r == skip || !mg_fd_held_same(r->file, file)) continue;
        lo = at > r->file_offset ? at : r->file_offset;
        hi = at + n < r->file_offset + r->file_bytes ? at + n : r->file_offset + r->file_bytes;
        if (lo < hi) copy_into(r, r->base + (size_t)(lo - r->file_offset), buf + (size_t)(lo - at), (size_t)(hi - lo));
    }
}

bool mg_mem_file_copies(void) { return g_file_copies > 0; }

/*
 * What was written to a file through a descriptor, into the copies of it mapped shared. Bolt (Psiphon's database, in
 * WhatsApp's libgojni.so) maps its file shared and read-only, writes it with pwrite and reads what it wrote, its new meta
 * page first, through the mapping; with the copy as it was at mmap the next transaction saw the one before. LMDB writes
 * its meta page through a second descriptor of the file, and SQLite with mmap_size reads through a mapping so too.
 */
void mg_mem_file_written(void *file, u64 at, const void *buf, size_t n)
{
    if (!n || !g_file_copies) return;
    mg_lock_acquire(&g_region_lock);
    copies_written(NULL, file, at, (const u8 *)buf, n);
    mg_lock_release(&g_region_lock);
}

/*
 * Write-backs: what the app wrote into a writable shared file mapping, back to the file and into the file's other mappings.
 * They read and write the file with the mappings' lock let go, one write-back at a time (g_write_back_lock, which nothing
 * else waits for): a chunk of the mapping's pages is copied under the mappings' lock, then compared with what the file holds
 * and written where it differs past it. They were made under the mappings' lock, which every mmap, munmap, mprotect and
 * madvise of the app's waits for, and the fault handler's mending of a page: every 5 s the write-back thread read each
 * mapping's file whole and wrote what differed, and walked the list of mappings from its start for each of them, all with the
 * lock held -- a pass of a moment on a PC, and as long as the phone's flash takes, which is far longer while another thread
 * puts a file on the disk (Viber's hang report has a SQLite thread in fsync). The lock order is g_write_back_lock, then
 * g_region_lock; a write-back may take the mappings' lock, never the other way round. And the mappings' lock is the last
 * taken of all: nothing is waited for under it, not the descriptors' lock either (mg_libc_io.c), whose holder -- a pipe's
 * bytes copied into the app's buffer, epoll_wait's events written into it, a select's sets read from it -- may meet a page
 * the app gave back with madvise and wait in the fault handler for the mappings' lock (fix_fault). The write-back took a
 * hold of its file under it, which took the descriptors' lock, and so did mmap of a shared file: each such thread and a
 * fault's waited for each other for good.
 */
#define FILE_CHUNK (16 * MG_PAGE)
static mg_lock g_write_back_lock = MG_LOCK_NAMED("the mappings' write-back lock");
/* Who writes back (the suspension's word when it cannot wait any longer). */
static mg_holder g_write_back_hold = MG_HOLDER_INIT;
/* The file's bytes as they are, and the mapping's copied to be written: a chunk at a time, under g_write_back_lock. */
static u8 g_file_chunk[FILE_CHUNK], g_page_copy[FILE_CHUNK];
/* The writable shared file mappings there are (a region's `file` and `write_back`), counted under the mappings' lock. */
static volatile i32 g_write_backs;
/* Each region's own number (region.serial), given as it goes into the list: a region looked at before is known again by it. */
static u32 g_region_serial;
void (*volatile mg_mem_write_back_io_hook)(void);

static region *region_of(const void *p);
static bool write_back_regions_by(u64 deadline);

static void write_back_lock(void)
{
    mg_lock_acquire(&g_write_back_lock);
    mg_holder_take(&g_write_back_hold, "a write-back");
}

/* g_write_back_lock by `deadline` (mg_time_monotonic_ns): false when it was not to be had by then. */
static bool write_back_lock_by(u64 deadline)
{
    while (!mg_lock_try(&g_write_back_lock)) {
        if (mg_time_monotonic_ns() >= deadline) return false;
        mg_sleep_ns(2000000ull);
    }
    mg_holder_take(&g_write_back_hold, "a write-back");
    return true;
}

static void write_back_unlock(void)
{
    mg_holder_let_go(&g_write_back_hold);
    mg_lock_release(&g_write_back_lock);
}

/* `r`, if it is still in the list with its `serial`: a region looked at under the lock before, which may have gone since. Under the lock. */
static region *region_still(const region *r, u32 serial)
{
    region *x;
    for (x = g_regions; x; x = x->next)
        if (x == r && x->serial == serial) return x;
    return NULL;
}

/* `r` into the list, with a number of its own. Under the lock. */
static void region_link(region *r)
{
    r->serial = ++g_region_serial;
    r->next = g_regions;
    g_regions = r;
}

/*
 * What the app wrote into [from, from + size) of region `r` (its `serial`), back to the file, and into the file's other
 * mappings: the pages it still has, and of them those that differ from what the file holds -- most of a store's pages are as
 * they were the last time, and write_back_loop goes over them every few seconds. A chunk's pages are copied under the
 * mappings' lock, the file read and written past it; the file held apart for it (mg_fd_held_ref), as the mapping may be
 * unmapped meanwhile, and then the rest is left. With a `deadline` (mg_time_monotonic_ns; 0: none) the mappings' lock is
 * waited for no later than it: false when it gave up then. Under g_write_back_lock, the mappings' lock not held.
 */
static bool write_back_out(region *r, u32 serial, size_t from, size_t size, u64 deadline)
{
    void *file = NULL;
    u64 file_offset = 0;
    size_t end = 0, at;
    bool done = true;
#define WRITE_BACK_REGIONS_LOCK() (!deadline ? (mg_lock_acquire(&g_region_lock), true) : write_back_regions_by(deadline))
    if (!WRITE_BACK_REGIONS_LOCK()) return false;
    if (region_still(r, serial) && r->file && r->write_back && from < r->file_bytes) {
        /* (A count alone, no lock: the region's own hold keeps the file while the region is in the list, see above.) */
        file = mg_fd_held_ref(r->file);
        file_offset = r->file_offset;
        end = size < r->file_bytes - from ? from + size : r->file_bytes;
    }
    mg_lock_release(&g_region_lock);
    if (!file) return true;
    for (at = from / MG_PAGE * MG_PAGE; at < end; at += FILE_CHUNK) {
        const size_t chunk_end = at + FILE_CHUNK < end ? at + FILE_CHUNK : end, first = at / MG_PAGE;
        size_t page;
        u32 have = 0;   /* the chunk's pages copied, a bit each */
        i32 got;
        if (!WRITE_BACK_REGIONS_LOCK()) {
            done = false;
            break;
        }
        if (!region_still(r, serial)) {
            /* (Unmapped meanwhile: its munmap wrote it back.) */
            mg_lock_release(&g_region_lock);
            break;
        }
        for (page = first; page * MG_PAGE < chunk_end; page++) {
            const size_t a = page * MG_PAGE < from ? from : page * MG_PAGE, b = (page + 1) * MG_PAGE < chunk_end ? (page + 1) * MG_PAGE : chunk_end;
            /* (Not a page the app unmapped, made no-access, or gave back: reading it would fault, and it holds nothing of the file's.) */
            if (b <= a || !live_has(r, page) || noaccess_has(r, page) || gone_has(r, page)) continue;
            memcpy(g_page_copy + (a - at), r->base + a, b - a);
            have |= 1u << (page - first);
        }
        mg_lock_release(&g_region_lock);
        if (!have) continue;
        if (mg_mem_write_back_io_hook) mg_mem_write_back_io_hook();
        got = mg_fd_held_pread(file, g_file_chunk, (u32)(chunk_end - at), file_offset + at);
        for (page = first; page * MG_PAGE < chunk_end; page++) {
            size_t a = page * MG_PAGE < from ? from : page * MG_PAGE, b = (page + 1) * MG_PAGE < chunk_end ? (page + 1) * MG_PAGE : chunk_end;
            if (!(have & (1u << (page - first)))) continue;
            /* Up to the file's end, which the app may have moved in since it mapped it: Linux writes a mapping back no further. */
            if (got >= 0 && b > at + (size_t)got) b = at + (size_t)got;
            if (b <= a) continue;
            if (got >= 0 && !memcmp(g_file_chunk + (a - at), g_page_copy + (a - at), b - a)) continue;
            if (mg_fd_held_pwrite(file, g_page_copy + (a - at), (u32)(b - a), file_offset + a) <= 0 || g_file_copies <= 1) continue;
            /* The file's other mappings are given the bytes as a write through a descriptor gives them: memory alone, under the lock. */
            if (!WRITE_BACK_REGIONS_LOCK()) {
                done = false;
                continue;
            }
            copies_written(region_still(r, serial), file, file_offset + a, g_page_copy + (a - at), b - a);
            mg_lock_release(&g_region_lock);
        }
    }
#undef WRITE_BACK_REGIONS_LOCK
    mg_fd_let_go(file);
    return done;
}

/* [addr, addr + len) of the mapping that holds `addr` written back, where it is a writable shared file mapping: msync, munmap. */
static void write_back_range(void *addr, size_t len)
{
    region *r;
    u32 serial = 0;
    size_t from = 0;
    bool wanted;
    mg_lock_acquire(&g_region_lock);
    r = region_of(addr);
    wanted = r && r->file && r->write_back;
    if (wanted) {
        serial = r->serial;
        from = (size_t)((u8 *)addr - r->base);
    }
    mg_lock_release(&g_region_lock);
    if (!wanted) return;
    write_back_lock();
    write_back_out(r, serial, from, len, 0);
    write_back_unlock();
}

/* A writable shared file mapping as it was when the list was made: one write-back's worth of mg_mem_write_back_all. */
typedef struct write_back_item {
    region *r;
    u32 serial;
    size_t bytes;
} write_back_item;

/* The writable shared file mappings of up to `largest` bytes (0: all), `cap` at most, into `items`. Under the lock: one walk. */
static u32 write_back_list(write_back_item *items, u32 cap, size_t largest)
{
    region *r;
    u32 n = 0;
    for (r = g_regions; r && n < cap; r = r->next) {
        if (!r->file || !r->write_back || (largest && r->file_bytes > largest)) continue;
        items[n].r = r;
        items[n].serial = r->serial;
        items[n].bytes = r->file_bytes;
        n++;
    }
    return n;
}

/*
 * Every writable shared file mapping written back, one at a time. The kernel's page cache holds what an app writes into such
 * a mapping, and the file has it even when the app is killed; here it was in the mapping alone until msync, munmap or the
 * app's end. A phone's app is suspended and then ended without notice, and TikTok Lite's key-value store (KEVA), which maps
 * its files so and does not msync, found them half written at the next start: 368 "fail to mark" a start on a Lumia 650
 * from its second start on, and what it kept was wrong (package 628). Now also as the app is suspended
 * (megler_settle_files), all of them, and every 5 s (write_back_loop) those of up to `largest` bytes: each pass reads what
 * it compares, and a store's files are small, where a database mapped whole and written so (Realm's) may not be. The
 * mappings are listed in one walk under the lock; it walked the list from its start once for every mapping there is.
 */
void mg_mem_write_back_all(size_t largest)
{
    const u32 cap = (u32)g_write_backs + 8;
    write_back_item *items = (write_back_item *)mg_alloc(cap * sizeof(*items));
    u32 n, i;
    mg_lock_acquire(&g_region_lock);
    n = write_back_list(items, cap, largest);
    mg_lock_release(&g_region_lock);
    for (i = 0; i < n; i++) {
        write_back_lock();
        write_back_out(items[i].r, items[i].serial, 0, items[i].bytes, 0);
        write_back_unlock();
    }
    free(items);
}

/* Who holds the lock that a write-back could not wait for any longer, said. */
static void write_back_gave_up(const char *as, bool writer)
{
    mg_hold_seen seen;
    if (writer) {
        mg_holder_look(&g_write_back_hold, &seen, NULL, 0);
        mg_log(MG_LOG_WARN, "mem: the files' shared mappings were not all written back %s: another write-back (host thread %u) has been "
               "reading and writing its file for %.1f s", as, (unsigned)seen.owner, (double)seen.held_ns / 1e9);
    } else {
        mg_holder_look(&g_region_hold, &seen, NULL, 0);
        mg_log(MG_LOG_WARN, "mem: the files' shared mappings were not all written back %s: the mappings' lock is held by host thread %u, "
               "taken in %s %.1f s ago", as, (unsigned)seen.owner, seen.what ? seen.what : "?", (double)seen.held_ns / 1e9);
    }
}

/* The mappings' lock by `deadline`, for write_back_out. */
static bool write_back_regions_by(u64 deadline)
{
    while (!mg_lock_try(&g_region_lock)) {
        if (mg_time_monotonic_ns() >= deadline) return false;
        mg_sleep_ns(2000000ull);
    }
    return true;
}

/* All of them, waiting for each lock no later than `deadline`; `as` says when, in the word said if it gave up. */
static bool write_back_all_by(u64 deadline, const char *as)
{
    const u32 cap = (u32)g_write_backs + 8;
    write_back_item *items = (write_back_item *)mg_alloc(cap * sizeof(*items));
    u32 n, i;
    bool done = true;
    if (!write_back_lock_by(deadline)) {
        free(items);
        write_back_gave_up(as, true);
        return false;
    }
    if (!write_back_regions_by(deadline)) {
        write_back_unlock();
        free(items);
        write_back_gave_up(as, false);
        return false;
    }
    n = write_back_list(items, cap, 0);
    mg_lock_release(&g_region_lock);
    for (i = 0; i < n && done; i++) done = write_back_out(items[i].r, items[i].serial, 0, items[i].bytes, deadline);
    write_back_unlock();
    free(items);
    if (!done) write_back_gave_up(as, false);
    return done;
}

/*
 * As the app is suspended, on the shell's UI thread, which is not to stand still behind a lock that stands still --
 * Aurora Store's was "not answered for 5031 ms" as Windows suspended it, waiting in mg_mem_write_back_all (650). False,
 * said with the holder, when it gave up.
 */
bool mg_mem_write_back_all_until(u64 deadline) { return write_back_all_by(deadline, "as the app was suspended"); }

/*
 * At the app's end, which may be a fault's: not when this thread holds either lock (the fault met under it), and a lock
 * left taken by another is waited for a second at most.
 */
void mg_mem_write_back(void)
{
    if (mg_holder_mine(&g_region_hold) || mg_holder_mine(&g_write_back_hold)) return;
    write_back_all_by(mg_time_monotonic_ns() + 1000000000ull, "as the app ended");
}

static MG_HOSTCB void write_back_loop(void *unused)
{
    (void)unused;
    for (;;) {
        mg_sleep_ns(5000000000ull);
        mg_mem_write_back_all(4u << 20);
    }
}

/* The thread of write_back_loop, once there is a writable shared file mapping. */
static void write_back_start(void)
{
    static volatile i32 started;
    mg_thread *t;
    if (started || mg_atomic_xchg(&started, 1)) return;
    t = mg_thread_start(write_back_loop, NULL, 64u * 1024u, "mmap-write-back");
    if (t) mg_thread_detach(t);
}

static region *region_of(const void *p)
{
    region *r;
    for (r = g_regions; r; r = r->next)
        if ((const u8 *)p >= r->base && (const u8 *)p < r->base + r->size) return r;
    return NULL;
}

static int host_prot(int prot)
{
    if (prot & G_PROT_WRITE) return MG_PROT_RW;
    if (prot & G_PROT_EXEC) return MG_PROT_RX;
    if (prot & G_PROT_READ) return MG_PROT_R;
    return MG_PROT_NONE;
}

/* fd-backed mappings read the file through the io layer. */
i32 mg_fd_pread(int fd, void *buf, u32 n, u64 offset);

static bool rwx_on(void);

/*
 * Go's runtime on a 32-bit processor stakes out its heap's addresses as it starts (runtime/malloc.go, mallocinit): an arena
 * of 512 MB, or of 256 or 128 where that is not to be had, each with 4 MB more to line it up (sysReserveAligned), all of
 * it reserved with no access by a system call of its own (mmap2 by number), to keep its heap in one piece -- on Linux, where
 * a 32-bit process has 3 GB. WhatsApp's libgojni.so (Psiphon's tunnel core, Go 1.26.5) took 516 MB so, then 260 in a run
 * where 516 were not to be had, of a 2 GB process that ran out of addresses (the HP Elite x3, 0.1.0.671), for a heap of a
 * few megabytes. On a 32-bit host such a reservation from a library of Go's (its build ID note, and the call's place in its
 * code: mg_bionic_syscall_site) is refused with ENOMEM, which Go takes for none to be had: it then reserves nothing big,
 * its heap growing 4 MB at a time at a hint past its library's image, or anywhere, lined up (mheap.sysAlloc). Every
 * refusal is handled there, in the version WhatsApp has as in 1.27 (a nil from sysReserve: the next size, then none).
 * What Go asks for so on a 64-bit host, and what any other code reserves (Chromium's, Unity's), is left as it is.
 */
#define GO_UP_FRONT (64u << 20)

static mg_lock g_go_lock = MG_LOCK_INIT;
static u32 g_go_refused;
static u64 g_go_refused_bytes;

void mg_mmap_go_refused(u32 *count, u64 *bytes)
{
    mg_lock_acquire(&g_go_lock);
    if (count) *count = g_go_refused;
    if (bytes) *bytes = g_go_refused_bytes;
    mg_lock_release(&g_go_lock);
}

static bool go_up_front_refused(size_t len, int prot, int flags)
{
    static const mg_lib *said[8];
    static u32 nsaid;
    mg_addr site;
    const mg_lib *lib;
    u32 i;
    bool first;
    if (sizeof(void *) != 4 || len < GO_UP_FRONT || (prot & 7) || !(flags & G_MAP_ANONYMOUS) || (flags & (G_MAP_FIXED | G_MAP_SHARED))) return false;
    site = mg_bionic_syscall_site();
    lib = site ? mg_ld_lib_of((const void *)MG_CODE_ADDR(site)) : NULL;
    if (!lib || !mg_ld_lib_is_go(lib)) return false;
    /* (Said once for each library: its runtime asks again for less, and the sizes after the first say nothing new.) */
    mg_lock_acquire(&g_go_lock);
    g_go_refused++;
    g_go_refused_bytes += len;
    for (i = 0; i < nsaid && said[i] != lib; i++) {}
    first = i == nsaid;
    if (first && nsaid < MG_COUNT(said)) said[nsaid++] = lib;
    mg_lock_release(&g_go_lock);
    if (first)
        mg_info("go: %s's runtime asked to reserve %u MB up front: refused on a 32-bit Windows, Go reserves as it grows", mg_ld_lib_name(lib),
                (unsigned)(len >> 20));
    return true;
}

/*
 * And as its heap grows: 4 MB at a hint past what it has (mheap.sysAlloc), and where the hint is not followed, an arena's
 * size and 4 MB more anywhere (sysReserveAligned(nil, ...)), of which it keeps the 4 MB lined up and gives the ends back --
 * which stay reserved here until the rest goes, twice the addresses for every such arena. Such a reservation of Go's (by
 * number from a library of Go's, with no access, a multiple of 4 MB) is made lined up on 4 MB, which Go takes for one it
 * may use whole (`p&(align-1) == 0`): an arena of 8 MB, nothing given back.
 */
#define GO_ARENA (4u << 20)

static bool go_lined_up(size_t len, int prot, int flags)
{
    mg_addr site;
    if (sizeof(void *) != 4 || len < 2 * GO_ARENA || len >= GO_UP_FRONT || (len & (GO_ARENA - 1)) || (prot & 7) || !(flags & G_MAP_ANONYMOUS) ||
        (flags & (G_MAP_FIXED | G_MAP_SHARED)))
        return false;
    site = mg_bionic_syscall_site();
    return site && mg_ld_lib_is_go(mg_ld_lib_of((const void *)MG_CODE_ADDR(site)));
}

/*
 * `size` reserved at an address lined up on `align`: anywhere first (at the top of what is free, for what lasts), to see where
 * there is room, given back and reserved again lined up there.
 */
static u8 *reserve_lined_up(size_t size, size_t align, bool lasting, bool app)
{
    int tries;
    for (tries = 0; tries < 8; tries++) {
        u8 *q = (u8 *)reserve_app(size + align, lasting, app), *p;
        if (!q) return NULL;
        mg_mem_release(q, size + align);
        /* (Found at the top of a free stretch, the mapping goes as high in it as it can, against what is above; else as low.) */
        if (lasting_high() && (lasting || (app && app_high()))) p = (u8 *)MG_ALIGN_DOWN((mg_addr)q + align, (mg_addr)align);
        else p = (u8 *)MG_ALIGN_UP((mg_addr)q, (mg_addr)align);
        /* (Another thread may have taken it meanwhile: then again.) */
        q = (u8 *)mg_mem_reserve_at(p, size);
        if (q == p) return p;
        if (q) mg_mem_release(q, size);
    }
    return NULL;
}

/*
 * An address asked for without MAP_FIXED, on a 32-bit host: where it is followed.
 *
 * Chromium picks such addresses at random -- V8 each 256 KB page of its heap, PartitionAlloc its 2 MB super pages and every
 * block of a megabyte or more, each at a random address lined up on its size between 512 MB and 1.5 GB (GetRandomPageBase)
 * -- and Linux, with 3 GB and more for a 32-bit process, places a mapping there when the range is free. Followed so in
 * Windows's 2 GB, the WebView's pages lay scattered over that gigabyte, and what the app and Windows map anywhere filled
 * the holes between them: Bili-Space's WebView, playing a video on a phone, ended after some two and a half minutes on a
 * block of 14 MB with 820 MB of the process's addresses free, none of it in a stretch of more than 14 (issue #38).
 * Chromium's own 32-bit Windows build picks no address at all, for that reason: "the randomization plus huge alignment
 * causes excessive fragmentation".
 *
 * So on a 32-bit host the address of a reservation -- anonymous, with no access, as Chromium reserves -- is followed where
 * it says something of where the caller's memory is to be:
 *  - next to a mapping of the app's (PartitionAlloc asks for its next super page right after its last one, to keep its
 *    pages together), or asked for by Go's runtime by number (its heap grows at a hint past what it has), or
 *  - when the thread's last mapping without MAP_FIXED was given back whole, untouched, before it asked again: the caller
 *    is looking for a place of its own -- PartitionAlloc's pool for its pointers' reference counts refuses super pages next
 *    to memory it has seen used otherwise and asks again elsewhere (the out-of-memory crash of 66376a69, when every answer
 *    was the same place), and a mapping that came back unaligned is given back and asked for again at the aligned address
 *    after it;
 * and otherwise it says how the caller wants the mapping lined up: the mapping goes where Windows has room, as an address of
 * Chromium's own Windows build would, lined up as the address is (on its lowest bit set, up to the mapping's size and 2
 * MB), so that the caller takes it as it is rather than giving it back and asking for more to cut a lined-up piece from.
 * On a 64-bit host every address is followed when its range is free, as Linux follows it; and so it is on a 32-bit host
 * under the flag mmap-follow-hints, to compare.
 */
static MG_THREAD_LOCAL u8 *t_last_answer;   /* the last mapping mmap gave this thread without MAP_FIXED */
static MG_THREAD_LOCAL bool t_answer_refused; /* that mapping given back whole and untouched since */
static volatile i32 g_hints_followed, g_hints_lined_up, g_hints_passed;
static volatile i32 g_views_again;           /* read-only mappings of a file given a view there was (view_again) */

u32 mg_mmap_views_again(void) { return (u32)g_views_again; }

void mg_mmap_hints(u32 *followed, u32 *lined_up, u32 *passed)
{
    if (followed) *followed = (u32)g_hints_followed;
    if (lined_up) *lined_up = (u32)g_hints_lined_up;
    if (passed) *passed = (u32)g_hints_passed;
}

static volatile i32 g_follow_every = -1;   /* -1: as the flag mmap-follow-hints says; 0 or 1: as the tests set it */

void mg_mmap_set_follow_hints(int on) { g_follow_every = on < 0 ? -1 : on ? 1 : 0; }

static bool hint_followed(const u8 *addr, size_t reserve, int prot, int flags, bool searching, mg_addr caller)
{
    static int every = -1;
    region *r;
    bool next_to = false;
    mg_addr site, from;
    if (sizeof(void *) != 4 || searching) return true;
    if (!(flags & G_MAP_ANONYMOUS) || (flags & G_MAP_SHARED)) return true;
    if (g_follow_every > 0) return true;
    if (every < 0) every = mg_flag("mmap-follow-hints") ? 1 : 0;
    if (every && g_follow_every < 0) return true;
    site = mg_bionic_syscall_site();
    /* (Go's runtime by number: its heap's next arena at the hint past what it has, as before; see go_lined_up.) */
    if (site && mg_ld_lib_is_go(mg_ld_lib_of((const void *)MG_CODE_ADDR(site)))) return true;
    /*
     * A mapping with access, where it is near the code that asks for it: LuaJIT maps its code readable and writable at
     * addresses it picks near its own, which its jumps reach (32 MB either way on ARM), and gives up its compiler where it
     * is answered elsewhere. Chromium's V8 and Oilpan ask for their pages readable and writable at random addresses too,
     * all over the gigabyte, and were followed there as LuaJIT was: at Chrome's start (HP Elite x3, 0.1.0.801) single
     * pages of 256 KB stood every 10 to 70 MB over the 480 MB free in the middle, the next renderer found no 101 MB for its
     * libchrome.so with 658 MB free, and Direct3D no 32 MB for its heap's next block, on which every allocation of the
     * GPU's failed. Away from its caller's code such a mapping goes as a reservation does (next to the app's own, or lined up).
     */
    from = site ? (mg_addr)MG_CODE_ADDR(site) : caller;
    /*
     * Android's own runtime, ART (libart.so, and dex2oat's libdex2oat.so): its boot image is laid out at addresses fixed
     * when it was made -- the image at its base, its oat file at the address the image names, the heap after them -- and
     * it is asked for there, without MAP_FIXED, as Linux follows it when the range is free (docs/ART-PLAN.md).
     */
    if (from) {
        const mg_lib *lib = mg_ld_lib_of((const void *)MG_CODE_ADDR(from));
        const char *name = lib ? mg_ld_lib_name(lib) : NULL, *slash = name ? strrchr(name, '/') : NULL;
        if (slash) name = slash + 1;
        if (name && (!strcmp(name, "libart.so") || !strcmp(name, "libdex2oat.so"))) return true;
    }
    if ((prot & 7) && from && ((mg_addr)addr > from ? (mg_addr)addr - from : from - (mg_addr)addr) < (32u << 20)) return true;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r && !next_to; r = r->next) next_to = r->base + r->size == addr || addr + reserve == r->base;
    mg_lock_release(&g_region_lock);
    return next_to;
}

/*
 * A caller looking for a place of its own (hint_followed's `searching`) about to be answered with a place it has just given
 * back untouched: `p`, reserved again, `size` bytes, lined up on `align` (64 KB or less: not lined up). Where the caller gave
 * it back because the place itself does not suit it, the same answer comes back to it every time, and it gives up:
 * PartitionAlloc's pool for its pointers' reference counts bans every super page it has seen used otherwise, asks for
 * another at every 2 MB of the 4 GB (ReserveMemoryFromPool's last resort), and ends in an out-of-memory crash when the one
 * answer it gets is banned. Subway Surfers' ad WebView did so on the HP Elite x3 (0.1.0.887, 1364 MB of the 2048 in use, 92
 * MB free in stretches of 16 MB at most): every one of some two thousand answers was 35A00000, while the 96 MB of addresses
 * kept in reserve for an allocation that finds no room were never given, as there was an answer.
 * So the places this thread's search was refused (t_refused, since its last answer it kept) are held while the mapping is
 * looked for elsewhere -- another place that is free, else one of those reserves given back for it
 * (mg_host_reserve_free_for) and looked for there -- and only where there is none at all is a refused place the answer
 * again, as Linux would give it.
 */
#define REFUSED_KEPT 8
static MG_THREAD_LOCAL u8 *t_refused[REFUSED_KEPT];   /* the places this thread's search was refused, the newest at t_refused_at - 1 */
static MG_THREAD_LOCAL size_t t_refused_size;        /* of the size asked for in it (a caller asking for another size is not refused) */
static MG_THREAD_LOCAL u32 t_refused_at;

static bool was_refused(const u8 *p, size_t size)
{
    u32 i;
    if (size != t_refused_size) return false;
    for (i = 0; i < REFUSED_KEPT; i++)
        if (t_refused[i] == p) return true;
    return false;
}

static u8 *answer_elsewhere(size_t size, size_t align, bool app)
{
    return align > 65536 ? reserve_lined_up(size, align, false, app) : (u8 *)reserve_app(size, false, app);
}

static u8 *answer_again(u8 *p, size_t size, size_t align, bool app)
{
    u8 *held[REFUSED_KEPT];
    int n = 0, i;
    bool reserve_given = false;
    while (p && was_refused(p, size) && n < REFUSED_KEPT) {
        u8 *q;
        held[n++] = p;
        q = answer_elsewhere(size, align, app);
        if (!q && !reserve_given && mg_host_reserve_held(NULL) &&
            mg_host_reserve_free_for(size + (align > 65536 ? align : 0), "a mapping whose free places its caller refused")) {
            reserve_given = true;
            q = answer_elsewhere(size, align, app);
        }
        if (!q) break;
        p = q;
    }
    /* (None but refused places: the newest of them, as before.) */
    if (p == held[n - 1] || (n == REFUSED_KEPT && was_refused(p, size))) {
        if (p != held[n - 1]) mg_mem_release(p, size);
        p = held[--n];
    }
    for (i = 0; i < n; i++) mg_mem_release(held[i], size);
    return p;
}

/* How an address not followed asks for its mapping to be lined up: on its lowest bit set, from 64 KB up to `reserve` and 2 MB. */
static size_t hint_alignment(const u8 *addr, size_t reserve)
{
    size_t align = 65536;
    while (align < (2u << 20) && align < reserve && !((mg_addr)addr & align)) align <<= 1;
    return align;
}

/*
 * mmap(MAP_FIXED) over a library's own image, which Linux takes as it takes one over any mapping: what was there goes, and
 * the range is zero (anonymous) or a private copy of the file from `offset`, with the access asked for. NetEase's NIS
 * protection (libnesec.so, in IT之家) maps its own file over its code so as it unpacks it, and aborted where this was
 * refused (issue #35). The pages stay the library's, no region of the app's: munmap leaves them, as it leaves a library's.
 */
static int g_mprotect(void *addr, size_t len, int prot);

static void *over_image(u8 *p, size_t size, size_t len, int prot, int flags, int fd, u64 offset)
{
    size_t got = 0;
    /* (Pages of its code shared with its copies, or not filled yet, ld/mg_ld_text.c: the app's from now on, a copy of their own as written.) */
    mg_ld_text_settle(p, size);
    if (!mg_mem_commit(p, size, MG_PROT_RW) || !mg_mem_protect(p, size, MG_PROT_RW)) {
        mg_set_errno(GE_NOMEM);
        return G_MAP_FAILED;
    }
    memset(p, 0, size);
    if (!(flags & G_MAP_ANONYMOUS)) {
        while (got < len) {
            i32 n = mg_fd_pread(fd, p + got, (u32)(len - got), offset + got);
            if (n <= 0) break;
            got += (size_t)n;
        }
    }
    mg_icache_flush(p, size);
    if ((prot & 7) != (G_PROT_READ | G_PROT_WRITE)) g_mprotect(p, size, prot);
    mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, over its library's own image, %u bytes of the file", (void *)p, (unsigned)len, prot,
             (unsigned)flags, fd, (void *)p, (unsigned)got);
    return p;
}

/*
 * Whose a new mapping is (region.maker): the library of the system call's place by number, or of libc's caller. A view of
 * shared memory or of a file is somebody's as well: an ended process's views go with it (mg_mem_unmap_made_by), as the
 * kernel unmaps a dead process's. They were nobody's, and stayed: each of Chrome 158's short utility processes left some 10
 * MB of views behind -- 134 MB in a minute, after 13 of them -- and the addresses between its copies of libchrome.so were cut
 * up till no 101 MB were left in one piece for the renderer of the next site (HP Elite x3, 0.1.0.798).
 */
static void region_maker(region *r, mg_addr caller);

/*
 * One view for the same bytes of a file mapped read-only again. On Android each of Chrome's processes maps the system's
 * fonts, ICU's data and its own resources into an address space of its own; here the processes of one app share one, and
 * each mapping was a view of its own: every renderer of Chrome took some 40 MB of addresses for the same font files of
 * Windows and 11 MB for libchrome.so's resources again (HP Elite x3, 0.1.0.801), in a process that ran out of room. A
 * mapping of a file read-only (PROT_READ, nothing else) whose bytes -- the file, its offset and length -- a view of the
 * app's has already, all its pages still mapped, now gets that view's address; the view goes when the last mapping that
 * has it does (region_release). Read-only, the view is the same for both whatever the file does, as two views of it would
 * be; a view is never made writable (mprotect). NULL where there is none: a view of its own is made.
 */
static u8 *view_again(int fd, u64 offset, size_t size, int prot, int flags, mg_addr caller)
{
    region *r, *again;
    u32 ino = 0;
    char *path;
    volatile i32 *users;
    if ((prot & 7) != G_PROT_READ) return NULL;
    path = mg_fd_file_path(fd, &ino);
    if (!path) return NULL;
    again = (region *)mg_alloc(sizeof(*again));
    users = (volatile i32 *)mg_alloc(sizeof(*users));
    region_maker(again, caller);
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next)
        if (r->view && !r->cow && r->path && r->path_prot == G_PROT_READ && r->path_ino == ino && r->path_offset == offset && r->size == size &&
            (size_t)r->live_pages * MG_PAGE == size && !strcmp(r->path, path))
            break;
    if (r) {
        if (!r->view_users) {
            *users = 1;
            r->view_users = users;
            users = NULL;
        }
        mg_atomic_add(r->view_users, 1);
        again->base = r->base;
        again->size = r->size;
        again->view = r->view;
        again->view_size = r->view_size;
        again->view_users = r->view_users;
        again->live = (u8 *)mg_alloc(size / MG_PAGE / 8 + 1);
        region_mark(again, 0, size, true);
        again->path = path;
        again->path_ino = ino;
        again->path_offset = offset;
        again->path_prot = (u8)(prot & 7);
        again->path_shared = (flags & G_MAP_SHARED) != 0;
        region_link(again);
        mg_atomic_add(&g_views_again, 1);
    }
    mg_lock_release(&g_region_lock);
    free((void *)users);
    if (r) return again->base;
    free(path);
    free(again);
    return NULL;
}

static volatile i32 g_mmap_refusals;

u32 mg_mmap_refused(void) { return (u32)g_mmap_refusals; }

static void region_maker(region *r, mg_addr caller)
{
    const mg_addr site = mg_bionic_syscall_site();
    r->maker = mg_ld_lib_of((const void *)MG_CODE_ADDR(site ? site : caller));
    r->go = site && r->maker && mg_ld_lib_is_go(r->maker);
}

/*
 * A shared mapping of a file (MAP_FIXED) at `p` over memory the layer owns, its `len` bytes read from `offset` already: made
 * the region's copy of the file, kept in step with what is written to the file and written back where it may be written, as
 * a shared mapping made in a place of the layer's choosing is (region.file) -- where it begins at the region's base, or where
 * the region's copy of that file ends and it goes on from there in the file too. Realm reserves 64 MB with no access for its
 * reader's view of a database, maps the file over the start of it with MAP_FIXED, and maps on page by page there as the file
 * grows (File::MapBase::try_reserve, try_extend_to); its commits are written through other mappings of the file and msync.
 * Such a mapping was a copy of the file made once, never kept in step: Realm read a commit's top array there as zeros, and
 * Friendly For Twitter, once its named pipes were made, ended at its first Realm on "Invalid top array size (ref: 2408, array
 * size: 0)". False where it is neither: such a mapping stays a copy of its own.
 */
static bool fixed_file_join(u8 *p, size_t len, int prot, int fd, u64 offset)
{
    void *held = mg_fd_hold(fd);
    region *r;
    bool joined = false, started = false;
    if (!held) return false;
    mg_lock_acquire(&g_region_lock);
    r = region_of(p);
    if (r && !r->view && p == r->base && !r->file) {
        r->file = held;
        held = NULL;
        r->file_offset = offset;
        r->file_bytes = len;
        r->file_prot = host_prot(prot);
        r->write_back = (prot & G_PROT_WRITE) != 0;
        with_file_add(r);
        if (r->write_back) mg_atomic_add(&g_write_backs, 1);
        joined = true;
    } else if (r && !r->view && r->file && mg_fd_held_same(r->file, held) && p == r->base + r->file_bytes &&
               offset == r->file_offset + r->file_bytes) {
        r->file_bytes += len;
        if ((prot & G_PROT_WRITE) && !r->write_back) {
            r->write_back = true;
            mg_atomic_add(&g_write_backs, 1);
        }
        joined = true;
    }
    started = joined && r->write_back;
    mg_lock_release(&g_region_lock);
    mg_fd_let_go(held);
    if (started) write_back_start();
    return joined;
}

/*
 * The addresses of ART's boot image, held from the start (mg_mmap_hold_for_art, megler_init under the flag art): the image,
 * its oat file and the heap after them are laid out at fixed addresses when the image is made (tools/android9-art-image.sh,
 * --base), and asked for there; on a phone Windows had put something just above 0x70000000 before ART started, and the oat
 * file found its place taken (0.1.0.238). Held in pieces of 1 MB, each given back as a mapping asked for at an address in
 * it comes (g_mmap_common), so that the rest stays held.
 */
#define ART_HOLD_PIECE (1u << 20)
#define ART_HOLD_PIECES 128
static u8 *g_art_hold[ART_HOLD_PIECES];
static u8 *g_art_hold_base;
static volatile i32 g_art_hold_left;

void mg_mmap_hold_for_art(void *base)
{
    int i, held = 0;
    if (sizeof(void *) != 4 || g_art_hold_base) return;
    g_art_hold_base = (u8 *)base;
    for (i = 0; i < ART_HOLD_PIECES; i++) {
        g_art_hold[i] = (u8 *)mg_mem_reserve_at(g_art_hold_base + (size_t)i * ART_HOLD_PIECE, ART_HOLD_PIECE);
        if (g_art_hold[i]) held++;
    }
    g_art_hold_left = held;
    mg_info("art: %d MB of addresses held at %p for the boot image (%d of %d pieces free at the start)", held,
            base, held, ART_HOLD_PIECES);
}

/* The pieces free again held again (dex2oat's runtime, run before the app's, gave the image's addresses back: mg_artvm.c). */
void mg_mmap_hold_for_art_again(void)
{
    int i, held = 0;
    if (!g_art_hold_base) return;
    mg_lock_acquire(&g_region_lock);
    for (i = 0; i < ART_HOLD_PIECES; i++) {
        if (g_art_hold[i]) continue;
        g_art_hold[i] = (u8 *)mg_mem_reserve_at(g_art_hold_base + (size_t)i * ART_HOLD_PIECE, ART_HOLD_PIECE);
        if (g_art_hold[i]) {
            held++;
            g_art_hold_left++;
        }
    }
    mg_lock_release(&g_region_lock);
    mg_info("art: %d MB of the boot image's addresses held again", held);
}

/* All the pieces still held given back: the app does not run on ART after all (mg_artvm_set_root). */
void mg_mmap_hold_for_art_drop(void)
{
    int i, given = 0;
    if (!g_art_hold_base) return;
    mg_lock_acquire(&g_region_lock);
    for (i = 0; i < ART_HOLD_PIECES; i++) {
        if (!g_art_hold[i]) continue;
        mg_mem_release(g_art_hold[i], ART_HOLD_PIECE);
        g_art_hold[i] = NULL;
        given++;
    }
    g_art_hold_left = 0;
    mg_lock_release(&g_region_lock);
    if (given) mg_info("art: %d MB of the boot image's addresses given back: the app runs on Megler's VM", given);
}

static void art_hold_give(const u8 *addr, size_t len)
{
    size_t i, first, last;
    if (!g_art_hold_left || !addr || addr + len <= g_art_hold_base ||
        addr >= g_art_hold_base + (size_t)ART_HOLD_PIECES * ART_HOLD_PIECE) return;
    first = addr > g_art_hold_base ? (size_t)(addr - g_art_hold_base) / ART_HOLD_PIECE : 0;
    last = (size_t)(addr + len - 1 - g_art_hold_base) / ART_HOLD_PIECE;
    if (last >= ART_HOLD_PIECES) last = ART_HOLD_PIECES - 1;
    mg_lock_acquire(&g_region_lock);
    for (i = first; i <= last; i++) {
        if (!g_art_hold[i]) continue;
        mg_mem_release(g_art_hold[i], ART_HOLD_PIECE);
        g_art_hold[i] = NULL;
        g_art_hold_left--;
    }
    mg_lock_release(&g_region_lock);
}

/*
 * Private mappings of a file that is not written through them -- ART's compiled code and its data, an app's oat file's
 * segments (ElfOatFile: its rodata read-only, its text read and run), the boot image's oat -- filled as they are touched,
 * not read in whole when they are mapped: each was read here page by page at every start, the Play Store's 187 MB of
 * compiled code with it, and every page of it committed whether the app ran it or not. The pages are left uncommitted;
 * the fault at a page's first touch reads it from the file (FILL_CHUNK at a time, the pages around it that are not in yet)
 * and gives it the mapping's access (lazy_fill, first in fix_fault). mprotect, madvise and mremap of such pages fill them
 * first and leave them to the layer as before (lazy_settle); munmap forgets them (lazy_forget).
 *
 * Off unless the flag lazy-maps is there. On the HP Elite x3 (0.1.0.933) it cost more than it saved and broke ART:
 * TikTok Lite's first frame came at 4.73 s with it and 2.92 s without (one start each), and one start ended in ART's
 * "Check failed: dex_pc < accessor.InsnsSizeInCodeUnits() (dex_pc=4294967295)" -- a stack map read as the pages it was in
 * were being filled. From the commit of a page until its bytes are copied in, every other thread sees it without a fault
 * of its own: the filler cannot make the bytes appear at once, where Windows 10 Mobile has no placeholders to map a
 * filled view into the middle of a reservation (ld/mg_ld_text.c fills a section through another view instead, which only
 * a library's own placement allows). Under qemu the threads never met there.
 */
#define LAZY_MIN ((size_t)256 << 10)
#define FILL_CHUNK ((size_t)64 << 10)

typedef struct lazy_map {
    u8 *start;
    size_t len;                 /* page-aligned */
    u64 file_off;               /* of `start` */
    u64 file_size;              /* the file's size when mapped: past it, zero */
    mg_file *file;              /* a host handle of its own, read in the fault handler */
    int prot;                   /* what a page filled gets: MG_PROT_R or MG_PROT_RX */
    u8 *filled;                 /* a bit a page */
    size_t nfilled;
    struct lazy_map *next;
} lazy_map;

static lazy_map *g_lazy;
static mg_lock g_lazy_lock = MG_LOCK_INIT;
static volatile i32 g_lazy_on = -1;
static volatile i32 g_lazy_maps, g_lazy_fills;

static bool lazy_bit(const lazy_map *m, size_t i) { return (m->filled[i >> 3] >> (i & 7)) & 1; }
static void lazy_set(lazy_map *m, size_t i)
{
    if (!lazy_bit(m, i)) {
        m->filled[i >> 3] |= (u8)(1u << (i & 7));
        m->nfilled++;
    }
}

/*
 * Whether a mapping of `fd` with `prot` may be filled as touched: the host path of its file (malloc'd), or NULL. A private
 * one not written; and a shared one with MAP_FIXED, read-only, of ART's compiled files alone (a vdex: ART maps it shared
 * over the place its oat file keeps for it), which nothing writes while it is mapped -- not a database's file another
 * mapping writes, which a shared mapping here is kept in step with (fixed_file_join).
 */
static char *lazy_wanted(int fd, size_t len, int prot, int flags, u64 offset)
{
    char *guest, *host;
    mg_stat st;
    if (len < LAZY_MIN || (flags & G_MAP_ANONYMOUS) || (prot & G_PROT_WRITE) || !(prot & G_PROT_READ)) return NULL;
    if ((flags & G_MAP_SHARED) && !(flags & G_MAP_FIXED)) return NULL;
    if (offset & (MG_PAGE - 1)) return NULL;
    if (g_lazy_on < 0) g_lazy_on = mg_flag("lazy-maps") ? 1 : 0;
    if (!g_lazy_on || mg_fd_shm_prot(fd) >= 0) return NULL;
    if (!(guest = mg_fd_file_path(fd, NULL))) return NULL;
    if ((flags & G_MAP_SHARED) && (strlen(guest) < 5 || strcmp(guest + strlen(guest) - 5, ".vdex"))) {
        free(guest);
        return NULL;
    }
    host = mg_fs_host_path(guest);
    free(guest);
    if (host && mg_path_stat(host, &st, NULL) && !st.is_dir && st.size > offset) return host;
    free(host);
    return NULL;
}

/* [p, p + size) of a private file mapping filled as touched: its pages uncommitted until then. */
static void lazy_add(u8 *p, size_t size, mg_file *f, u64 offset, u64 file_size, int prot)
{
    lazy_map *m = (lazy_map *)mg_alloc(sizeof(*m));
    m->start = p;
    m->len = size;
    m->file_off = offset;
    m->file_size = file_size;
    m->file = f;
    m->prot = (prot & G_PROT_EXEC) ? MG_PROT_RX : MG_PROT_R;
    m->filled = (u8 *)mg_alloc(size / MG_PAGE / 8 + 1);
    mg_lock_acquire(&g_lazy_lock);
    m->next = g_lazy;
    g_lazy = m;
    mg_lock_release(&g_lazy_lock);
    if (mg_atomic_add(&g_lazy_maps, 1) == 1)
        mg_info("mmap: a private mapping of a file not written through it is filled as it is touched (%u KB at %p), not read in whole "
                "(the flag lazy-maps)", (unsigned)(size >> 10), (void *)p);
}

/*
 * Pages [first, last) of `m` that are not in yet read from the file and given its access. Under g_lazy_lock. The bytes
 * are read into a buffer first and copied in once they are all there: from the commit on, another thread sees the pages
 * without a fault of its own, and read in place it read zeros where the read had not come yet -- dex2oat's threads,
 * reading the boot image's oat beside each other, ended on what they read so (under qemu).
 */
static u8 g_lazy_buf[FILL_CHUNK];

static bool lazy_fill_pages(lazy_map *m, size_t first, size_t last)
{
    size_t i = first;
    while (i < last) {
        size_t j, n, want, got = 0;
        u8 *at;
        u64 from;
        if (lazy_bit(m, i)) {
            i++;
            continue;
        }
        for (j = i; j < last && !lazy_bit(m, j) && (j - i) * MG_PAGE < FILL_CHUNK; j++) {}
        at = m->start + i * MG_PAGE;
        n = (j - i) * MG_PAGE;
        from = m->file_off + (u64)i * MG_PAGE;
        want = from >= m->file_size ? 0 : (size_t)(m->file_size - from < n ? m->file_size - from : n);
        while (got < want) {
            int err = 0;
            i64 r = mg_file_pread(m->file, g_lazy_buf + got, want - got, from + got, &err);
            if (r <= 0) break;
            got += (size_t)r;
        }
        if (got < n) memset(g_lazy_buf + got, 0, n - got);
        if (!mg_mem_commit(at, n, MG_PROT_RW)) return false;
        memcpy(at, g_lazy_buf, n);
        if (!mg_mem_protect(at, n, m->prot)) return false;
        if (m->prot == MG_PROT_RX) mg_icache_flush(at, n);
        for (; i < j; i++) lazy_set(m, i);
        mg_atomic_add(&g_lazy_fills, 1);
    }
    return true;
}

/*
 * A thread that faults on a page another thread filled meanwhile (they fill under one lock: the second waits, then finds
 * it in) goes on and tries again; one that faults twice running at the same filled page is no such race -- its access is
 * one the page does not allow -- and the fault is not this layer's. A word pair per thread, hashed by its number.
 */
static volatile mg_addr g_lazy_retry[64][2];

static bool lazy_retry_once(mg_addr page)
{
    u32 me = mg_thread_self_id();
    volatile mg_addr *slot = g_lazy_retry[me & 63];
    if (slot[0] == (mg_addr)me && slot[1] == page) {
        slot[1] = 0;
        return false;
    }
    slot[0] = (mg_addr)me;
    slot[1] = page;
    return true;
}

/* A fault at a page of such a mapping not in yet: it and the pages around it filled (fix_fault). */
static bool lazy_fill(mg_addr address, bool write)
{
    lazy_map *m;
    bool done = false, raced = false;
    if (!g_lazy) return false;
    mg_lock_acquire(&g_lazy_lock);
    for (m = g_lazy; m; m = m->next) {
        if (address >= (mg_addr)m->start && address < (mg_addr)m->start + m->len) {
            size_t pi = (size_t)(address - (mg_addr)m->start) / MG_PAGE, per = FILL_CHUNK / MG_PAGE;
            size_t first = pi / per * per, last = first + per;
            if (last > m->len / MG_PAGE) last = m->len / MG_PAGE;
            if (!lazy_bit(m, pi)) done = lazy_fill_pages(m, first, last);
            else raced = !write;
            break;
        }
    }
    mg_lock_release(&g_lazy_lock);
    if (raced) return lazy_retry_once(MG_ALIGN_DOWN(address, (mg_addr)MG_PAGE));
    return done;
}

/* Every page of [p, p + size) of such mappings filled, and left to the layer from then on (mprotect, madvise, mremap). */
static void lazy_settle(const void *p, size_t size)
{
    lazy_map *m;
    if (!g_lazy || !size) return;
    mg_lock_acquire(&g_lazy_lock);
    for (m = g_lazy; m; m = m->next) {
        u8 *lo = (u8 *)p > m->start ? (u8 *)p : m->start, *hi = (u8 *)p + size < m->start + m->len ? (u8 *)p + size : m->start + m->len;
        if (lo < hi) lazy_fill_pages(m, (size_t)(lo - m->start) / MG_PAGE, (size_t)(hi - m->start + MG_PAGE - 1) / MG_PAGE);
    }
    mg_lock_release(&g_lazy_lock);
}

/* [p, p + size) unmapped: its pages filled as touched no longer; a mapping wholly gone is dropped, its file closed. */
static void lazy_forget(const void *p, size_t size)
{
    lazy_map **link, *m, *gone = NULL;
    if (!g_lazy || !size) return;
    mg_lock_acquire(&g_lazy_lock);
    for (link = &g_lazy; (m = *link) != NULL;) {
        u8 *lo = (u8 *)p > m->start ? (u8 *)p : m->start, *hi = (u8 *)p + size < m->start + m->len ? (u8 *)p + size : m->start + m->len;
        if (lo < hi) {
            size_t i, first = (size_t)(lo - m->start) / MG_PAGE, last = (size_t)(hi - m->start + MG_PAGE - 1) / MG_PAGE;
            for (i = first; i < last; i++) lazy_set(m, i);
            if (m->nfilled >= m->len / MG_PAGE && lo == m->start && hi == m->start + m->len) {
                *link = m->next;
                m->next = gone;
                gone = m;
                continue;
            }
        }
        link = &m->next;
    }
    mg_lock_release(&g_lazy_lock);
    while (gone) {
        m = gone;
        gone = m->next;
        mg_file_close(m->file);
        free(m->filled);
        free(m);
    }
}

/*
 * Shared memory never written (mg_fd_shm_zero) mapped privately, readable and writable, of ZERO_LAZY_MIN or more: its pages
 * left uncommitted and marked as madvise leaves the pages it gives back (gone_mark), committed zero as they are touched
 * (fix_fault, before_system_write), as Linux gives them. ART maps every space of its so -- an ashmem region mapped
 * MAP_PRIVATE -- and Linux commits none of it until touched: here each was committed whole as it was mapped. dex2oat's
 * main space (-Xmx512m) was 512 MB committed until RosAlloc gave it back a tenth of a second later (madvise of its whole
 * capacity), the 574 MB Windows counted in Spotify's compile (HP Elite x3, 0.1.0.952); and the spaces nothing gives back
 * stayed committed whole, touched or not: the live and mark bitmaps (capacity / 64 each: 8 MB for dex2oat's 512 MB, 4 MB
 * for an app's 256), the allocation and live stacks (8 MB each), the card table. The flag mmap-zero-committed: committed
 * at once, as before.
 */
#define ZERO_LAZY_MIN ((size_t)1 << 20)
static volatile i32 g_zero_lazy_on = -1;
static u64 g_zero_lazy_bytes;               /* mapped so, under g_region_lock: for the census */

static bool zero_lazy_wanted(int fd, size_t size)
{
    if (size < ZERO_LAZY_MIN) return false;
    if (g_zero_lazy_on < 0) g_zero_lazy_on = mg_flag("mmap-zero-committed") ? 0 : 1;
    return g_zero_lazy_on && mg_fd_shm_zero(fd);
}

void mg_mmap_set_zero_lazy(int on) { g_zero_lazy_on = on < 0 ? -1 : on ? 1 : 0; }

void mg_mmap_zero_lazy(u64 *mapped, u64 *touched)
{
    mg_lock_acquire(&g_region_lock);
    if (mapped) *mapped = g_zero_lazy_bytes;
    if (touched) *touched = g_zero_touched;
    mg_lock_release(&g_region_lock);
}

static void *g_mmap_common(void *addr, size_t len, int prot, int flags, int fd, u64 offset, mg_addr caller)
{
    size_t size = MG_ALIGN_UP(len, MG_PAGE), reserve = MG_ALIGN_UP(len, 65536);
    region *r;
    u8 *p;
    art_hold_give((const u8 *)addr, reserve);
    /*
     * A private mapping of shared memory (ashmem, memfd) is anonymous memory for madvise: its pages given back are zero
     * when next touched. On Linux they are the region's again, and ART maps its heap so (MemMap over a new ashmem region,
     * MAP_PRIVATE) and counts on MADV_DONTNEED leaving zeros (kMadviseZeroes): kept, the collector's freed runs held old
     * objects, and a PhantomReference test broke ART's heap. (A region written through a shared mapping before is the
     * one case that differs, which nothing does that maps it privately.)
     */
    const bool private_shm = !(flags & G_MAP_ANONYMOUS) && !(flags & G_MAP_SHARED) && mg_fd_shm_prot(fd) >= 0;
    /* (Filled as touched, see lazy_add: its file's host path, and the file opened once the pages are there.) */
    char *lazy_path = NULL;
    mg_file *lazy = NULL;
    u64 lazy_size = 0;
    if (!len) {
        mg_set_errno(GE_INVAL);
        return G_MAP_FAILED;
    }
    if (go_up_front_refused(len, prot, flags)) {
        mg_set_errno(GE_NOMEM);
        return G_MAP_FAILED;
    }
    if (!(flags & G_MAP_ANONYMOUS)) {
        /* Shared memory whose protection was narrowed (ASharedMemory_setProt) maps no wider, as ashmem refuses it. */
        int allowed = mg_fd_shm_prot(fd);
        if (allowed >= 0 && (prot & ~allowed & 7)) {
            mg_set_errno(GE_PERM);
            return G_MAP_FAILED;
        }
    }
    if ((flags & G_MAP_SHARED) && !(flags & (G_MAP_FIXED | G_MAP_ANONYMOUS))) {
        /* Shared memory: a view of the region's pages (see the top). Anything else that is not shared memory goes on below. */
        void *base = NULL;
        size_t mapped = 0;
        bool writable = false;
        /* To be run and not written (PROT_EXEC without PROT_WRITE): a view the host lets run (mg_section_map_code). */
        p = (u8 *)mg_fd_shm_map(fd, offset, len, (prot & G_PROT_EXEC) && !(prot & G_PROT_WRITE), &writable, &base, &mapped);
        if (p) {
            if ((prot & G_PROT_WRITE) && !writable) {
                mg_section_unmap(base, mapped);
                mg_set_errno(GE_ACCES);
                return G_MAP_FAILED;
            }
            r = (region *)mg_alloc(sizeof(*r));
            r->base = p;
            r->size = size;
            r->view = base;
            r->view_size = mapped;
            region_maker(r, caller);
            r->live = (u8 *)mg_alloc(size / MG_PAGE / 8 + 1);
            region_mark(r, 0, size, true);
            mg_lock_acquire(&g_region_lock);
            region_link(r);
            mg_lock_release(&g_region_lock);
            if (host_prot(prot) != MG_PROT_RW) mg_mem_protect(p, size, host_prot(prot));
            mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, shared memory", addr, (unsigned)len, prot, (unsigned)flags, fd, (void *)p);
            return p;
        }
        if (*mg_errno_ptr() != GE_NODEV) return G_MAP_FAILED;
        if ((prot & 7) == G_PROT_READ) {
            /* A file read-only: a view of the file (see the top), where it is a regular file opened read-only -- the one there is, where one has its bytes. */
            if ((p = view_again(fd, offset, size, prot, flags, caller)) != NULL) {
                mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, the view of the file there was", addr, (unsigned)len, prot, (unsigned)flags, fd, (void *)p);
                return p;
            }
            p = (u8 *)mg_fd_file_map(fd, offset, len, &base, &mapped);
            if (p) {
                r = (region *)mg_alloc(sizeof(*r));
                r->base = p;
                r->size = size;
                r->view = base;
                r->view_size = mapped;
                region_maker(r, caller);
                r->live = (u8 *)mg_alloc(size / MG_PAGE / 8 + 1);
                region_mark(r, 0, size, true);
                region_name(r, fd, offset, prot, flags);
                mg_lock_acquire(&g_region_lock);
                region_link(r);
                mg_lock_release(&g_region_lock);
                mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, a view of the file", addr, (unsigned)len, prot, (unsigned)flags, fd, (void *)p);
                return p;
            }
        }
        if ((prot & G_PROT_WRITE) && !(prot & G_PROT_EXEC) && shared_view_wanted(caller)) {
            /*
             * Writable, by the Java runtime's own code (a runtime library, ld/mg_ld.h): a view of the file itself
             * (mg_fd_file_map_shared), not a copy -- the file's pages, which Windows writes out and charges to no one's
             * commit. dex2oat maps so the app's DEX it has copied into the vdex, for the whole compile (OatWriter::OpenDexFiles:
             * PROT_READ | PROT_WRITE, MAP_SHARED), and its swap file's chunks (SwapSpace, the compiled code): as copies, read
             * in whole and committed, Spotify's 88 MB of DEX were the compile process's own for its 57 s on the HP Elite x3
             * (0.1.0.952), in a process Windows gives 70 MB out of sight, and written back whole as they were unmapped. An
             * app's own shared mappings of files stay copies kept in step with the file (region.file), as before.
             */
            const int was = *mg_errno_ptr();
            p = (u8 *)mg_fd_file_map_shared(fd, offset, len, &base, &mapped);
            if (!p) mg_set_errno(was);
            if (p) {
                r = (region *)mg_alloc(sizeof(*r));
                r->base = p;
                r->size = size;
                r->view = base;
                r->view_size = mapped;
                region_maker(r, caller);
                r->live = (u8 *)mg_alloc(size / MG_PAGE / 8 + 1);
                region_mark(r, 0, size, true);
                region_name(r, fd, offset, prot, flags);
                mg_lock_acquire(&g_region_lock);
                region_link(r);
                mg_lock_release(&g_region_lock);
                mg_atomic_add(&g_shared_views, 1);
                mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, a writable view of the file", addr, (unsigned)len, prot, (unsigned)flags,
                         fd, (void *)p);
                return p;
            }
        }
    }
    if (!addr && !(flags & (G_MAP_SHARED | G_MAP_FIXED | G_MAP_ANONYMOUS)) && (prot & 7) && !(prot & G_PROT_EXEC)) {
        /*
         * (Where no address is asked for: ART maps its boot image at the address it was made for, which a view cannot be
         * put at -- "Failed to mmap at expected address", the image left out, under qemu.)
         *
         * Private, of a regular file, made by the Java runtime's own code (a runtime library, ld/mg_ld.h): a copy-on-write
         * view of the file (mg_fd_file_map_cow), not a copy. ART maps an app's DEX files straight from its APK where they
         * are stored (ZipEntry::MapDirectlyFromFile: PROT_READ | PROT_WRITE, MAP_PRIVATE, then read-only once opened),
         * and the boot class path's and the framework's, each whole: a copy of each was the process's memory --
         * Facebook's base.apk 186 MB and GmsCore.apk 119 MB of it under ART on 0.1.0.939 (Megler's own runtime views
         * them). The same addresses, none of the memory but for a page written: the host keeps it read-only and a write
         * the app's access allows makes that page a copy of its own (cow, fix_fault_kind).
         */
        const mg_addr site = mg_bionic_syscall_site();
        const mg_lib *maker = mg_ld_lib_of((const void *)MG_CODE_ADDR(site ? site : caller));
        if ((maker && mg_ld_lib_is_runtime(maker)) || g_cow_any) {
            void *base = NULL;
            size_t mapped = 0;
            const int was = *mg_errno_ptr();
            p = (u8 *)mg_fd_file_map_cow(fd, offset, len, &base, &mapped);
            if (!p) mg_set_errno(was);
            if (p) {
                r = (region *)mg_alloc(sizeof(*r));
                r->base = p;
                r->size = size;
                r->view = base;
                r->view_size = mapped;
                r->cow = true;
                r->cow_write = (prot & G_PROT_WRITE) != 0;
                g_cow_views = 1;
                region_maker(r, caller);
                r->live = (u8 *)mg_alloc(size / MG_PAGE / 8 + 1);
                region_mark(r, 0, size, true);
                region_name(r, fd, offset, prot, flags);
                mg_lock_acquire(&g_region_lock);
                region_link(r);
                mg_lock_release(&g_region_lock);
                mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, a copy-on-write view of the file", addr, (unsigned)len, prot, (unsigned)flags,
                         fd, (void *)p);
                return p;
            }
        }
    }
    if (!(flags & (G_MAP_SHARED | G_MAP_FIXED | G_MAP_ANONYMOUS)) && (prot & 7) == G_PROT_READ) {
        /* Private and read-only, of a file of the host's own (a font of Windows's): a view of the file as well (see the top), the one there is where one has its bytes. */
        void *base = NULL;
        size_t mapped = 0;
        if ((p = view_again(fd, offset, size, prot, flags, caller)) != NULL) {
            mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, the view of the host's file there was", addr, (unsigned)len, prot, (unsigned)flags, fd, (void *)p);
            return p;
        }
        p = (u8 *)mg_fd_host_file_map(fd, offset, len, &base, &mapped);
        if (p) {
            r = (region *)mg_alloc(sizeof(*r));
            r->base = p;
            r->size = size;
            r->view = base;
            r->view_size = mapped;
            region_maker(r, caller);
            r->live = (u8 *)mg_alloc(size / MG_PAGE / 8 + 1);
            region_mark(r, 0, size, true);
            region_name(r, fd, offset, prot, flags);
            mg_lock_acquire(&g_region_lock);
            region_link(r);
            mg_lock_release(&g_region_lock);
            mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, a view of the host's file", addr, (unsigned)len, prot, (unsigned)flags, fd, (void *)p);
            return p;
        }
    }
    lazy_path = lazy_wanted(fd, len, prot, flags, offset);
    if (flags & G_MAP_FIXED) {
        bool view;
        void *fixed_dropped = NULL;
        /* Only over memory this layer already owns: a fresh address cannot be demanded of the host. */
        mg_lock_acquire(&g_region_lock);
        r = region_of(addr);
        if (!r || (u8 *)addr + size > r->base + r->size || ((mg_addr)addr & (MG_PAGE - 1))) {
            static volatile i32 said;
            const mg_lib *in = mg_ld_lib_of(addr);
            mg_lock_release(&g_region_lock);
            /* Over a library's own image: as Linux has it (over_image). */
            free(lazy_path);
            if (!r && !((mg_addr)addr & (MG_PAGE - 1)) && mg_ld_image_of(addr, size)) return over_image((u8 *)addr, size, len, prot, flags, fd, offset);
            /* (Where and what, the first few times.) */
            if (mg_atomic_add(&said, 1) <= 8)
                mg_warn("mmap(MAP_FIXED) at %p, %u bytes, prot %d, flags 0x%x, fd %d: an address the layer does not own%s%s", addr, (unsigned)len,
                        prot, (unsigned)flags, fd, in ? ", in the image of " : "", in ? mg_ld_lib_name(in) : "");
            mg_set_errno(GE_NOMEM);
            return G_MAP_FAILED;
        }
        region_mark(r, (size_t)((u8 *)addr - r->base), size, true);
        gone_mark(r, (size_t)((u8 *)addr - r->base), size, false);
        noaccess_mark(r, (size_t)((u8 *)addr - r->base), size, !(prot & 7));
        /* Mapped over the region's copy of a file: what follows `addr` is not that copy any more (fixed_file_join may make it
           one again). The copy is kept in step no further, and a region whose copy it was from its base holds no file. */
        if (r->file && (size_t)((u8 *)addr - r->base) < r->file_bytes) {
            r->file_bytes = (size_t)((u8 *)addr - r->base);
            if (!r->file_bytes) {
                fixed_dropped = r->file;
                with_file_drop(r);
                if (r->write_back) mg_atomic_add(&g_write_backs, -1);
                r->file = NULL;
                r->write_back = false;
            }
        }
        if (!(flags & G_MAP_ANONYMOUS) && !private_shm) r->anon = false;
        if ((prot & 7) || !(flags & G_MAP_ANONYMOUS)) r->opened = true;
        mem_note(!(prot & 7) ? 'N' : 'A', addr, size);
        view = r->view != NULL;
        mg_lock_release(&g_region_lock);
        if (fixed_dropped) {
            mg_fd_let_go(fixed_dropped);
        }
        p = (u8 *)addr;
        if (!(prot & 7) && (flags & G_MAP_ANONYMOUS) && !view) {
            /* No access: given back, to be committed (zeroed) when mprotect gives it some. */
            mg_mem_decommit(p, size);
            mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, decommitted", addr, (unsigned)len, prot, (unsigned)flags, fd, (void *)p);
            return p;
        }
        if (lazy_path && view) {
            free(lazy_path);
            lazy_path = NULL;
        }
        if (lazy_path) {
            /* (Filled as touched: what was there given back, see lazy_add.) */
            mg_mem_decommit(p, size);
        } else {
            if (!mg_mem_commit(p, size, MG_PROT_RW) || !mg_mem_protect(p, size, MG_PROT_RW)) {
                mg_set_errno(GE_NOMEM);
                return G_MAP_FAILED;
            }
            memset(p, 0, size);
        }
    } else {
        /*
         * An address asked for without MAP_FIXED is a hint, which Linux follows when the range is free: so it is here, where
         * the host can reserve that range (an address on the host's 64 KB granularity); anywhere else otherwise. Chromium's
         * PartitionAlloc reserves its 2 MB super pages at addresses it picks, at random and then one after another, until one
         * suits its pool, and gave up with an out-of-memory crash when every answer was the same place, which it had banned.
         * On a 32-bit host only where it says where the caller's memory is to be (hint_followed); else as how it is to be
         * lined up.
         */
        const bool searching = t_answer_refused;
        /* (A big reservation, of pieces, lasts: at the top of what is free on a 32-bit host, see mg_mem_reserve_lasting.) */
        const bool lasting = pieces_wanted(reserve, prot, flags) || heap_pieces_wanted(fd, private_shm, reserve, flags);
        /* (Go's runtime's own, by the system call's place: they stay where Windows puts them, see reserve_app.) */
        const mg_addr site = mg_bionic_syscall_site();
        const bool go = site && mg_ld_lib_is_go(mg_ld_lib_of((const void *)MG_CODE_ADDR(site)));
        /* (Shared memory never written, mapped privately, readable and writable: committed as touched, see zero_lazy_wanted.) */
        const bool zero_lazy = private_shm && !lazy_path && host_prot(prot) == MG_PROT_RW && zero_lazy_wanted(fd, size);
        size_t align = 0;
        bool pieced = false;
        t_answer_refused = false;
        /* (A search over: the last answer was kept. Its refused places are forgotten.) */
        if (!searching) memset(t_refused, 0, sizeof(t_refused));
        p = NULL;
        if (addr && !((mg_addr)addr & 0xFFFF)) {
            if (hint_followed((const u8 *)addr, reserve, prot, flags, searching, caller)) {
                p = (u8 *)mg_mem_reserve_at(addr, reserve);
                if (p) mg_atomic_add(&g_hints_followed, 1);
            }
            /* (Not under mg_mmap_set_follow_hints(2), 0.1.0.758's way, to compare: where the address is not free, anywhere.) */
            if (!p && g_follow_every != 2) align = hint_alignment((const u8 *)addr, reserve);
            if (!p && align > 65536 && (p = reserve_lined_up(reserve, align, lasting, !go)) != NULL) mg_atomic_add(&g_hints_lined_up, 1);
            else if (!p) mg_atomic_add(&g_hints_passed, 1);
        }
        if (!p && !addr && go_lined_up(len, prot, flags)) p = reserve_lined_up(reserve, GO_ARENA, false, false);
        /* (The app's at the top of what is free with what lasts, on a 32-bit host: see "the two ends".) */
        if (!p) p = (u8 *)reserve_app(reserve, lasting, !go);
        /* (The very place the caller has just given back untouched, again: somewhere else, see answer_again.) */
        if (p && searching && !lasting && was_refused(p, reserve)) p = answer_again(p, reserve, align, !go);
        /* (No room: one of the reserves of addresses given back for it, and the mapping tried once more there, mg_host.h; none
           for a probe bigger than every reserve. Under ART the heap's tail goes at the next check, where the heap does not
           need it: artvm/mg_artvm.c, "the heap's tail". Not for a probe of a huge size.) */
        if (!p && reserve <= ((size_t)64 << 20)) mg_artvm_heap_short("an app's mapping found no room");
        if (!p && mg_host_reserve_held(NULL) && mg_host_reserve_free_for(reserve, "an app's mapping that found no room"))
            p = (u8 *)reserve_app(reserve, lasting, !go);
        /* (A big reservation made pieces where it is, see "pieces"; somewhere else, whole, should the range be lost meanwhile.) */
        if (p && lasting) {
            int tries, made = -1;
            for (tries = 0; p && tries < 4 && (made = pieces_make(p, reserve)) < 0; tries++) p = (u8 *)mg_mem_reserve_lasting(reserve);
            pieced = made > 0;
        }
        /* (Anonymous and with no access, reserved alone: see the top. Zero shared memory too, committed as touched.) */
        if (!p || (!lazy_path && !zero_lazy && ((prot & 7) || !(flags & G_MAP_ANONYMOUS)) && !mg_mem_commit(p, size, MG_PROT_RW))) {
            /* (No room for an ordinary mapping: the app is told its memory runs short, mg_mmap_refused. A probe of a huge size is no news.) */
            if (!p && reserve <= ((size_t)32 << 20)) mg_atomic_add(&g_mmap_refusals, 1);
            if (p) mg_mem_release(p, reserve);
            free(lazy_path);
            mg_set_errno(GE_NOMEM);
            return G_MAP_FAILED;
        }
        r = (region *)mg_alloc(sizeof(*r));
        r->base = p;
        r->size = reserve;
        r->pieced = pieced;
        r->anon = (flags & G_MAP_ANONYMOUS) != 0 || private_shm;
        r->path_shared = (flags & G_MAP_SHARED) != 0;
        region_maker(r, caller);
        r->live = (u8 *)mg_alloc(reserve / MG_PAGE / 8 + 1);
        region_mark(r, 0, size, true);
        if (!(prot & 7)) noaccess_mark(r, 0, size, true);
        r->opened = (prot & 7) || !(flags & G_MAP_ANONYMOUS);
        if (!(flags & G_MAP_ANONYMOUS)) region_name(r, fd, offset, prot, flags);
        if (private_shm) r->shm_name = mg_fd_shm_name(fd);
        t_last_answer = p;
        mg_lock_acquire(&g_region_lock);
        region_link(r);
        /* (Its pages as madvise leaves them: the app's, uncommitted, zero when first touched.) */
        if (zero_lazy) {
            gone_mark(r, 0, size, true);
            r->zero = (u8 *)mg_alloc(reserve / MG_PAGE / 8 + 1);
            memcpy(r->zero, r->gone, reserve / MG_PAGE / 8 + 1);
            r->zero_pages = r->gone_pages;
            mem_note('Z', p, size);
            g_zero_lazy_bytes += size;
        }
        mg_lock_release(&g_region_lock);
        if (zero_lazy) mg_mem_set_before_system_write(before_system_write);
    }
    if (lazy_path) {
        mg_stat st;
        int err = 0;
        if (mg_path_stat(lazy_path, &st, NULL) && (lazy = mg_file_open(lazy_path, MG_O_READ, &err)) != NULL) lazy_size = st.size;
        free(lazy_path);
        lazy_path = NULL;
        /* (The file not to be had after all: read in whole, into pages committed now -- zero, as fresh ones are.) */
        if (!lazy && !mg_mem_commit(p, size, MG_PROT_RW)) {
            mg_set_errno(GE_NOMEM);
            return G_MAP_FAILED;
        }
    }
    if (!(flags & G_MAP_ANONYMOUS)) {
        /*
         * A private mapping of shared memory never written since it was made is all zero, as the pages here already are
         * (committed fresh, or zeroed over what was there): nothing read into them. ART maps each of its spaces so, a new
         * ashmem region mapped MAP_PRIVATE: its 256 MB heap was read in whole, twice, at every start -- 512 MB of the
         * section's and the copy's pages touched for zeros, most of ART's 1.9 s before its heap was made (TikTok Lite on
         * the HP Elite x3, 0.1.0.929).
         */
        size_t got = (private_shm && mg_fd_shm_zero(fd)) || lazy ? len : 0;
        while (got < len) {
            i32 n = mg_fd_pread(fd, p + got, (u32)(len - got), offset + got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        if ((flags & G_MAP_SHARED) && (flags & G_MAP_FIXED)) {
            if (!fixed_file_join(p, len, prot, fd, offset))
                mg_note_once("mmap: a shared file mapping over memory already mapped, elsewhere than where the region's copy of a file starts or "
                             "ends, is a copy of its own here: not kept in step with the file, and what is written into it does not reach the file");
        } else if ((flags & G_MAP_SHARED) && !(flags & G_MAP_FIXED)) {
            /* The file: to write back to (region.file) when the mapping is writable, and to keep the copy in step with as
               the file is written through a descriptor (mg_mem_file_written). Held before the mappings' lock is taken:
               holding it takes the descriptors' lock, which is never waited for under the mappings' (see write-backs). */
            void *held = mg_fd_hold(fd);
            mg_lock_acquire(&g_region_lock);
            r = region_of(p);
            if (r && !r->file) {
                r->file = held;
                held = NULL;
                r->file_offset = offset;
                r->file_bytes = len;
                r->write_back = (prot & G_PROT_WRITE) != 0;
                r->file_prot = host_prot(prot);
                if (r->file) with_file_add(r);
                if (r->file && r->write_back) mg_atomic_add(&g_write_backs, 1);
            }
            mg_lock_release(&g_region_lock);
            /* (Not the region's after all: another thread unmapped it meanwhile, or it had its file already.) */
            mg_fd_let_go(held);
            if (prot & G_PROT_WRITE) write_back_start();
        }
    }
    if ((prot & G_PROT_WRITE) && (prot & G_PROT_EXEC)) {
        bool rwx = rwx_on();
        mg_lock_acquire(&g_region_lock);
        r = region_of(p);
        if (r) r->wx = true;
        rwx = rwx && r && !r->view;
        mg_lock_release(&g_region_lock);
        if (rwx && mg_mem_protect(p, size, MG_PROT_RWX)) mg_icache_flush(p, size);
    } else if (lazy) {
        lazy_add(p, size, lazy, offset, lazy_size, prot);
        mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p, filled as touched", addr, (unsigned)len, prot, (unsigned)flags, fd, (void *)p);
        return p;
    } else if (host_prot(prot) != MG_PROT_RW && ((prot & 7) || !(flags & G_MAP_ANONYMOUS))) {
        mg_mem_protect(p, size, host_prot(prot));
        if (prot & G_PROT_EXEC) mg_icache_flush(p, size);
    }
    mg_trace("mmap(%p, %u, prot %d, flags 0x%x, fd %d) -> %p", addr, (unsigned)len, prot, (unsigned)flags, fd, (void *)p);
    return p;
}

/* (An off_t, a long: in 32-bit Android one past 2 GB is taken as unsigned, as it always was here.) */
static void *g_mmap(void *addr, size_t len, int prot, int flags, int fd, goff offset)
{
    return g_mmap_common(addr, len, prot, flags, fd, (u64)(gulong)offset, (mg_addr)CALLER());
}

static void *g_mmap64(void *addr, size_t len, int prot, int flags, int fd, i64 offset)
{
    return g_mmap_common(addr, len, prot, flags, fd, (u64)offset, (mg_addr)CALLER());
}

/* mmap2's offset is in pages. */
void *mg_g_mmap2(void *addr, size_t len, int prot, int flags, int fd, u32 pgoffset)
{
    return g_mmap_common(addr, len, prot, flags, fd, (u64)pgoffset * MG_PAGE, (mg_addr)CALLER());
}

static const char *owner_name(const mg_lib *lib, bool go);

/* A region's addresses back to the host: its view, its pieces, or its reservation. */
static void region_release(region *r)
{
    if (r->view) {
        /* (A view shared with other mappings goes with the last of them: view_again.) */
        if (!r->view_users || mg_atomic_add(r->view_users, -1) == 0) {
            mg_section_unmap(r->view, r->view_size);
            free((void *)r->view_users);
        }
    } else if (r->pieced) {
        pieces_release(r->base, r->size, 0, piece_count(r->size));
    } else {
        mg_mem_release(r->base, r->size);
    }
}

/* Whether the app has none of the pages of [offset, offset + size) of a region. */
static bool region_dead(const region *r, size_t offset, size_t size)
{
    size_t page = offset / MG_PAGE, end = (offset + size) / MG_PAGE;
    for (; page < end; page++)
        if (live_has(r, page)) return false;
    return true;
}

/* Pages [from, from + count) of a page bitmap, as one of their own (NULL for none); `*set`, how many of them are set. */
static u8 *bits_from(const u8 *bits, size_t from, size_t count, u32 *set)
{
    u8 *out;
    size_t i;
    if (set) *set = 0;
    if (!bits) return NULL;
    out = (u8 *)mg_alloc(count / 8 + 1);
    for (i = 0; i < count; i++)
        if (bits[(from + i) >> 3] & (1u << ((from + i) & 7))) {
            out[i >> 3] |= (u8)(1u << (i & 7));
            if (set) ++*set;
        }
    return out;
}

/*
 * The pieces of a pieced region that the app has unmapped [offset, offset + size) of (region_mark already said so) and
 * has no page of any more, given back to the host, and the region cut there (see "pieces"): those inside the range, and
 * the one at either end of it where the app had unmapped the rest of that piece before. They are one run: the region
 * then begins after it, ends before it, or ends before it with what follows a region of its own. Not the whole region,
 * which the caller gives back as a whole. Under the lock. The bytes given back.
 */
static size_t region_cut(region *r, size_t offset, size_t size)
{
    size_t n = piece_count(r->size), first = offset / PIECE, last = (offset + size + PIECE - 1) / PIECE, lo, hi, cut_lo, cut_hi;
    region *t;
    if (!r->pieced || r->view || r->file || !size) return 0;
    if (last > n) last = n;
    if (first >= last) return 0;
    lo = region_dead(r, first * PIECE, piece_size(r->size, first)) ? first : first + 1;
    hi = region_dead(r, (last - 1) * PIECE, piece_size(r->size, last - 1)) ? last : last - 1;
    if (lo >= hi || (lo == 0 && hi == n)) return 0;
    cut_lo = lo * PIECE;
    cut_hi = hi == n ? r->size : hi * PIECE;
    pieces_release(r->base, r->size, lo, hi);
    g_pieces_given += cut_hi - cut_lo;
    if (hi < n) {
        /* What follows the run: a region of its own, as Linux splits a mapping that loses pages in its middle -- or, the run at the
           region's start, the region itself, moved up. */
        size_t pages = (r->size - cut_hi) / MG_PAGE, from = cut_hi / MG_PAGE;
        u32 gone = 0;
        t = (region *)mg_alloc(sizeof(*t));
        *t = *r;
        t->base = r->base + cut_hi;
        t->size = r->size - cut_hi;
        t->live = bits_from(r->live, from, pages, &t->live_pages);
        t->gone = bits_from(r->gone, from, pages, &gone);
        t->gone_pages = gone;
        t->noaccess = bits_from(r->noaccess, from, pages, NULL);
        t->zero = bits_from(r->zero, from, pages, &gone);
        t->zero_pages = gone;
        t->path = r->path ? mg_strdup(r->path) : NULL;
        t->shm_name = r->shm_name ? mg_strdup(r->shm_name) : NULL;
        t->path_offset = r->path_offset + cut_hi;
        if (lo == 0) {
            /* (r is t from now on: its old bitmaps go, and t's record, its contents moved into r.) */
            free(r->live);
            free(r->gone);
            free(r->noaccess);
            free(r->zero);
            free(r->path);
            free(r->shm_name);
            t->next = r->next;
            t->serial = r->serial;
            *r = *t;
            free(t);
            return cut_hi - cut_lo;
        }
        r->live_pages -= t->live_pages;
        r->gone_pages -= t->gone_pages;
        r->zero_pages -= t->zero_pages;
        region_link(t);
    }
    r->size = cut_lo;
    return cut_hi - cut_lo;
}

u64 mg_mmap_pieces_given(void)
{
    u64 n;
    mg_lock_acquire(&g_region_lock);
    n = g_pieces_given;
    mg_lock_release(&g_region_lock);
    return n;
}

static int g_munmap(void *addr, size_t len)
{
    region *r, **link;
    size_t size = MG_ALIGN_UP(len, MG_PAGE);
    u8 *keep_lo, *keep_hi, *at, *end;
    mg_trace("munmap(%p, %u)", addr, (unsigned)len);
    lazy_forget(addr, size);
    /* (System calls of code the app wrote there, made the core's, are no longer: mg_patch_code_written.) */
    if (size) mg_patch_code_forget((const u8 *)addr, size);
    /*
     * What a library loaded into the app's own range occupies stays mapped (mg_ld_placed_overlap): its image, and the code
     * the patcher added right after it, which on Android is the free end of the range. Chromium's linker unmaps that end
     * once the library is in, and the stubs there went with it.
     */
    if (size && mg_ld_placed_overlap(addr, size, &keep_lo, &keep_hi)) {
        if ((u8 *)addr < keep_lo) g_munmap(addr, (size_t)(keep_lo - (u8 *)addr));
        if (keep_hi < (u8 *)addr + size) g_munmap(keep_hi, (size_t)((u8 *)addr + size - keep_hi));
        return 0;
    }
    /*
     * A writable shared file mapping's pages go to its file first, the mappings' lock let go while the file is read and
     * written (write_back_out). (What another thread writes into those pages meanwhile, as they are being unmapped, is lost,
     * as it may be on Linux, where the write and the unmapping race.)
     */
    at = (u8 *)MG_ALIGN_DOWN((mg_addr)addr, (mg_addr)MG_PAGE);
    end = at + size;
    write_back_range(at, size);
    /*
     * Each region the range meets, in turn from its start: as on Linux, every mapping in it goes. (One mapping of the app's may
     * be several regions here, cut where it lost pieces in its middle: region_cut.)
     */
    while (at < end) {
        u8 *next = end;
        size_t offset, n;
        mg_lock_acquire(&g_region_lock);
        for (link = &g_regions; (r = *link) != NULL; link = &r->next) {
            if (at >= r->base && at < r->base + r->size) break;
            if (r->base > at && r->base < next) next = r->base;
        }
        if (!r) {
            mg_lock_release(&g_region_lock);
            at = next;
            continue;
        }
        offset = (size_t)(at - r->base);
        n = (size_t)(end - at) < r->size - offset ? (size_t)(end - at) : r->size - offset;
        at += n;
        gone_mark(r, offset, n, false);
        region_mark(r, offset, n, false);
        if (!r->live_pages) {
            /* The last of it: the reservation goes back. (This thread's last answer, untouched: refused, see hint_followed.) */
            if (r->base == t_last_answer && !r->opened && !r->view) {
                t_answer_refused = true;
                if (r->size != t_refused_size) memset(t_refused, 0, sizeof(t_refused));
                t_refused_size = r->size;
                t_refused[t_refused_at++ % REFUSED_KEPT] = r->base;
            }
            *link = r->next;
            if (r->file && r->write_back) mg_atomic_add(&g_write_backs, -1);
            if (r->file) with_file_drop(r);
            mg_lock_release(&g_region_lock);
            mg_fd_let_go(r->file);
            region_release(r);
            free(r->live);
            free(r->gone);
            free(r->noaccess);
            free(r->zero);
            free(r->path);
            free(r->shm_name);
            free(r);
            continue;
        }
        /*
         * Part of a region: the host frees address space only whole, so the pages go and the addresses stay reserved until
         * the rest has gone too -- but for the pieces of a pieced region the app has no page of any more, which go back now
         * (region_cut). (Under the lock: once it is let go another thread may unmap the rest, and the addresses may be
         * someone else's the moment after.)
         */
        if (!r->view) mg_mem_decommit(r->base + offset, n);
        mem_note('U', r->base + offset, n);
        {
            /* (Said, the first times, where it is much: Chrome's linker's range, of which its library took half.) */
            static volatile i32 said;
            const char *whose = r->pieced ? owner_name(r->maker, r->go) : NULL;
            size_t cut = region_cut(r, offset, n);
            mg_lock_release(&g_region_lock);
            if (cut >= PIECED_MIN / 2 && mg_atomic_add(&said, 1) <= 16)
                mg_info("mmap: %u MB of a reservation (%s) that the app unmapped are the system's again, given back a megabyte at a time",
                        (unsigned)(cut >> 20), whose ? whose : "?");
        }
    }
    return 0;
}

/*
 * The mappings whose maker is one of `libs` -- an ended process's own copies of the libraries (mg_bionic_end_process) --
 * unmapped, all of each, as the kernel unmaps a dead process's: Chrome's renderer reserves 192 MB for its libchrome.so and
 * maps its heaps' super pages, its V8 heap and its shared memory's views from its copy. The bytes they spanned.
 */
u64 mg_mem_unmap_made_by(mg_lib *const *libs, int n)
{
    struct span { u8 *base; size_t size; } *spans = NULL;
    int count = 0, cap = 0, i, k;
    region *r;
    u64 bytes = 0;
    if (n <= 0) return 0;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next) {
        for (k = 0; k < n && r->maker != libs[k]; k++) { }
        if (k == n) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            spans = (struct span *)mg_realloc(spans, sizeof(*spans) * (size_t)cap);
        }
        spans[count].base = r->base;
        spans[count++].size = r->size;
    }
    mg_lock_release(&g_region_lock);
    /* (Outside the lock, which g_munmap takes: no thread of that process is left to map or unmap meanwhile.) */
    for (i = 0; i < count; i++) {
        g_munmap(spans[i].base, spans[i].size);
        bytes += spans[i].size;
    }
    free(spans);
    return bytes;
}

/* A region's pages the app has and may touch: not unmapped, not made no-access by the app, not given back by madvise since. */
static u32 open_pages(const region *r)
{
    size_t page, n = r->size / MG_PAGE;
    u32 count = 0;
    if (!r->noaccess && !r->gone_pages) return r->live_pages;
    for (page = 0; page < n; page++)
        if (live_has(r, page) && !noaccess_has(r, page) && !gone_has(r, page)) count++;
    return count;
}

void mg_mem_scope_usage(int scope, u64 *own, u64 *views)
{
    struct span { u8 *base; size_t size; u32 open; } *spans = NULL;
    int count = 0, cap = 0, i;
    region *r;
    *own = *views = 0;
    if (scope <= 0) return;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next) {
        if (!r->maker || mg_ld_lib_scope(r->maker) != scope) continue;
        if (r->view) {
            *views += (u64)r->live_pages * MG_PAGE;
            continue;
        }
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            spans = (struct span *)mg_realloc(spans, sizeof(*spans) * (size_t)cap);
        }
        spans[count].base = r->base;
        spans[count].size = r->size;
        spans[count++].open = open_pages(r);
    }
    mg_lock_release(&g_region_lock);
    /* (Windows asked outside the lock: a region unmapped meanwhile is free memory, which counts nothing.) */
    for (i = 0; i < count; i++) {
        const i64 committed = mg_mem_committed(spans[i].base, spans[i].size);
        *own += committed >= 0 ? (u64)committed : (u64)spans[i].open * MG_PAGE;
    }
    free(spans);
}

/*
 * mremap, as allocators use it to shrink or grow a block they mapped (NSS's arenas, Chromium's): shrinking unmaps the
 * tail; growing moves the block (MREMAP_MAYMOVE) to a new private anonymous mapping, readable and writable, with the old
 * bytes copied, since nothing here grows a mapping in place; without MREMAP_MAYMOVE growing fails with ENOMEM, which a
 * caller must expect on Linux too when the pages after are taken. MREMAP_FIXED is not done. A shared file mapping moved
 * so is a private copy from then on.
 */
static void *g_mremap(void *old, size_t old_size, size_t new_size, int flags)
{
    size_t o = MG_ALIGN_UP(old_size, MG_PAGE), n = MG_ALIGN_UP(new_size, MG_PAGE);
    void *p;
    if (((mg_addr)old & (MG_PAGE - 1)) || !o || !n || (flags & ~1)) {
        mg_set_errno(GE_INVAL);
        return G_MAP_FAILED;
    }
#ifdef MG_WP81
    if (o < old_size || n < new_size || (mg_addr)old > SIZE_MAX-o ||
        (n>o && (flags&1) && !mg_mmap_readable(old,o))) {
        mg_set_errno(GE_FAULT);
        return G_MAP_FAILED;
    }
#endif
    lazy_settle(old, o);
    if (n <= o) {
        if (n < o) g_munmap((u8 *)old + n, o - n);
        return old;
    }
    if (!(flags & 1)) {
        mg_set_errno(GE_NOMEM);
        return G_MAP_FAILED;
    }
    p = g_mmap_common(NULL, n, G_PROT_READ | G_PROT_WRITE, 0x02 | G_MAP_ANONYMOUS, -1, 0, (mg_addr)CALLER());   /* MAP_PRIVATE */
    if (p == G_MAP_FAILED) return p;
    memcpy(p, old, o);
    g_munmap(old, o);
    return p;
}

/*
 * Pages of the app's libraries (not mmap'd memory, so no region's) asked to be writable and executable at once: an inline
 * hook patching the app's own code. Few, and never given back: a hook stays as long as the library. Under g_region_lock.
 *
 * What the pages held when asked for so is kept (before) until they are made not writable again, and what the app changed
 * in them is said then, by library, function and offset: the patch of each hook, in the log.
 */
static struct { u8 *lo, *hi, *before; } g_wx_code[64];
static u32 g_wx_code_count;

static bool wx_code_has(const u8 *page)
{
    u32 i;
    for (i = 0; i < g_wx_code_count; i++)
        if (page >= g_wx_code[i].lo && page < g_wx_code[i].hi) return true;
    return false;
}

static bool wx_code_add(u8 *p, size_t size)
{
    u32 i;
    for (i = 0; i < g_wx_code_count; i++)
        if (p >= g_wx_code[i].lo && p + size <= g_wx_code[i].hi) break;
    if (i == g_wx_code_count) {
        if (g_wx_code_count == MG_COUNT(g_wx_code)) return false;
        g_wx_code[i].lo = p;
        g_wx_code[i].hi = p + size;
        g_wx_code[i].before = NULL;
        g_wx_code_count++;
    }
    if (!g_wx_code[i].before && (g_wx_code[i].before = malloc((size_t)(g_wx_code[i].hi - g_wx_code[i].lo))) != NULL)
        memcpy(g_wx_code[i].before, g_wx_code[i].lo, (size_t)(g_wx_code[i].hi - g_wx_code[i].lo));
    return true;
}

static void hex_of(char *out, const u8 *b, size_t n)
{
    static const char digits[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        *out++ = digits[b[i] >> 4];
        *out++ = digits[b[i] & 15];
        if ((i & 3) == 3 && i + 1 < n) *out++ = ' ';
    }
    *out = 0;
}

/*
 * The library and symbol of a changed place in the app's code, for what the log says of it. A walk of the library's symbols
 * (mg_ld_symbol_at), asked only for what is said: once for every halfword the app changed, as it was asked before, it
 * took minutes -- Ark ReCode's libil2cpp.so unpacks 51 MB of its code in place (its init function's packer, 0.1.0.844),
 * and each of some 25 million changed halfwords walked its 5400 symbols as the page went back to executable. Counted for
 * the tests (mg_mmap_code_change_lookups).
 */
static volatile i32 g_change_lookups;

static const char *change_symbol_at(const void *at, const char **lib, const void **sym_addr, const void **base)
{
    mg_atomic_add(&g_change_lookups, 1);
    return mg_ld_symbol_at(at, lib, sym_addr, base);
}

u32 mg_mmap_code_change_lookups(void) { return (u32)mg_atomic_add(&g_change_lookups, 0); }

/* Says the spans that differ between what the page held (before) and what it holds; changes fewer than 8 bytes apart are one span. */
static void wx_code_say(const u8 *lo, const u8 *before, size_t size)
{
    size_t i = 0;
    u32 said = 0;
    while (i < size && said < 8) {
        size_t start, end, k;
        char was[80], now[80];
        const char *lib = NULL, *sym;
        const void *sym_addr = NULL, *base = NULL;
        if (lo[i] == before[i]) {
            i++;
            continue;
        }
        start = i;
        end = i + 1;
        for (k = end; k < size && k < end + 8 && k - start < 32; k++)
            if (lo[k] != before[k]) end = k + 1;
        hex_of(was, before + start, end - start);
        hex_of(now, lo + start, end - start);
        sym = change_symbol_at(lo + start, &lib, &sym_addr, &base);
        mg_info("mprotect: the app changed %u bytes of its code at %p (%s+0x%x %s+0x%x): %s, was %s", (unsigned)(end - start),
                (void *)(lo + start), lib ? lib : "?", (unsigned)(lo + start - (const u8 *)base), sym ? sym : "?",
                sym ? (unsigned)(lo + start - (const u8 *)sym_addr) : 0u, now, was);
        said++;
        i = end;
    }
}

/*
 * Traps the app wrote into its code, for its SIGILL handler to be called there: an inline hook's (Facebook's libdistract
 * makes a hooked function's first instruction `udf #0xfa`, and its handler moves the pc to the hook). Told by what the app
 * changed when it makes the page not writable again: an undefined instruction, Thumb's (0xdeXX) or ARM's (0xe7fXXXfX),
 * written by itself, with what is on either side left as it was -- a hook's trap, not a part of other code.
 *
 * The phone's system takes Thumb's `udf #0xf8` to `#0xff` for its own: met in an app's code, `udf #0xfa` reached no fault
 * handler, and the thread went on at the next instruction with r0 to r2 changed (Instagram's hook on __cxa_throw: the
 * function got garbage for its arguments and wrote through it). Those are made `udf #0`, which is reported as any other
 * undefined instruction; the others are left as they are. A fault at a trap so recorded is the app's SIGILL
 * (mg_signal_fault).
 *
 * On x86 and x86_64 a trap is one byte of an instruction user code may not run -- cli (0xfa), sti (0xfb), hlt (0xf4),
 * which Linux answers with SIGSEGV -- or ud2 (0f 0b), SIGILL, written by itself, with the bytes on either side left as
 * they were. Facebook's Lyra hooks __cxa_init_primary_exception in the app's own libc++_shared.so so: sti over its first
 * byte (push rbp), its SIGSEGV handler sending the thread to the hook. The fault was taken for the app's crash, and
 * Facebook ended half a minute into its start (STATUS_PRIVILEGED_INSTRUCTION, 0.1.0.734 x64, issue #39).
 *
 * Kept for as long as the app runs: at most 256, under g_region_lock.
 */
#define APP_TRAP_THUMB 0xde00u
static struct { mg_addr at; u32 value; u8 size; } g_app_traps[256];
static u32 g_app_trap_count;

/* `size` bytes at `at`, `value` as they read in this processor's order. */
static bool app_trap_add(mg_addr at, u32 value, u8 size)
{
    u32 i;
    bool ok = true;
    mg_lock_acquire(&g_region_lock);
    for (i = 0; i < g_app_trap_count && g_app_traps[i].at != at; i++) {}
    if (i == g_app_trap_count) {
        if (i == MG_COUNT(g_app_traps)) ok = false;
        else g_app_trap_count++;
    }
    if (ok) {
        g_app_traps[i].at = at;
        g_app_traps[i].value = value;
        g_app_traps[i].size = size;
    }
    mg_lock_release(&g_region_lock);
    return ok;
}

/* For the fault handler: pc is a trap the app wrote, and still there. (Every fault asks: one in an app that wrote none takes no lock.) */
bool mg_mmap_app_trap(mg_addr pc)
{
    u32 i;
    bool found = false;
    if (!*(volatile u32 *)&g_app_trap_count) return false;
    mg_lock_acquire(&g_region_lock);
    for (i = 0; i < g_app_trap_count && !found; i++) {
        if (g_app_traps[i].at != pc) continue;
        if (g_app_traps[i].size == 4) found = mg_rd32((const void *)pc) == g_app_traps[i].value;
        else if (g_app_traps[i].size == 2) found = mg_rd16((const void *)pc) == g_app_traps[i].value;
        else found = *(const u8 *)pc == g_app_traps[i].value;
    }
    mg_lock_release(&g_region_lock);
    return found;
}

#if MG_ARCH_ARM32
static bool same16(const u8 *lo, const u8 *before, size_t i, size_t n) { return i >= n || (lo[i] == before[i] && lo[i + 1] == before[i + 1]); }
#endif

#if MG_ARCH_X86 || MG_ARCH_X86_64
/* Whether [lo + from, lo + to) is as it was (what lies outside [0, n) counts as so). */
static bool same_bytes(const u8 *lo, const u8 *before, size_t from, size_t to, size_t n)
{
    size_t k;
    for (k = from; k < to && k < n; k++)
        if (lo[k] != before[k]) return false;
    return true;
}
#endif

/*
 * The traps among what changed in [lo, lo + n): recorded, and the system's own made udf #0 (pages outside [p, p + size) put
 * back executable). Each processor's own: x86's bytes read as ARM's would be taken for traps, and the other way round.
 */
static void wx_code_traps(u8 *lo, const u8 *before, size_t n, const u8 *p, size_t size)
{
    size_t i;
#if MG_ARCH_X86 || MG_ARCH_X86_64
    (void)p;
    (void)size;
    for (i = 0; i < n; i++) {
        const char *lib = NULL;
        const void *base = NULL;
        size_t len;
        u8 b = lo[i];
        if (b == before[i] && !(b == 0x0F && i + 1 < n && lo[i + 1] != before[i + 1])) continue;
        if (b == 0xFA || b == 0xFB || b == 0xF4) len = 1;
        else if (b == 0x0F && i + 1 < n && lo[i + 1] == 0x0B) len = 2;
        else continue;
        if (!same_bytes(lo, before, i >= 4 ? i - 4 : 0, i, n) || !same_bytes(lo, before, i + len, i + len + 4, n)) continue;
        if (!app_trap_add((mg_addr)(lo + i), len == 1 ? b : mg_rd16(lo + i), (u8)len)) {
            mg_note_once("mprotect: more traps in the app's code than are kept; %p is left as it is", (void *)(lo + i));
            continue;
        }
        change_symbol_at(lo + i, &lib, NULL, &base);
        mg_info("mprotect: a trap the app wrote at %p (%s+0x%x), %s, is its %s", (void *)(lo + i), lib ? lib : "?",
                (unsigned)(lo + i - (const u8 *)base), len == 2 ? "ud2" : b == 0xFA ? "cli" : b == 0xFB ? "sti" : "hlt",
                len == 2 ? "SIGILL" : "SIGSEGV");
        i += len - 1;
    }
#elif MG_ARCH_ARM32
    for (i = 0; i + 2 <= n; i += 2) {
        u16 now = (u16)(lo[i] | lo[i + 1] << 8);
        u32 word;
        u8 *page = (u8 *)MG_ALIGN_DOWN((mg_addr)(lo + i), (mg_addr)MG_PAGE);
        const char *lib = NULL;
        const void *base = NULL;
        if (same16(lo, before, i, n)) continue;
        if ((now & 0xff00u) == 0xde00u && (i < 2 || same16(lo, before, i - 2, n)) && same16(lo, before, i + 2, n)) {
            u16 put = (now & 0xfff8u) == 0xdef8u ? (u16)APP_TRAP_THUMB : now;
            if (!app_trap_add((mg_addr)(lo + i), put, 2)) {
                mg_note_once("mprotect: more traps in the app's code than are kept; %p is left as it is", (void *)(lo + i));
                continue;
            }
            change_symbol_at(lo + i, &lib, NULL, &base);
            if (put != now) {
                mg_mem_protect(page, MG_PAGE, MG_PROT_RW);
                *(volatile u16 *)(lo + i) = put;
                if (page < p || page >= p + size) {
                    mg_mem_protect(page, MG_PAGE, MG_PROT_RX);
                    mg_icache_flush(page, MG_PAGE);
                }
            }
            mg_info("mprotect: a trap the app wrote at %p (%s+0x%x), udf #0x%x, is its SIGILL%s", (void *)(lo + i), lib ? lib : "?",
                    (unsigned)(lo + i - (const u8 *)base), now & 0xffu, put != now ? "; made udf #0, as the system keeps that one" : "");
            continue;
        }
        if (!(i & 2) && i + 4 <= n) {
            word = (u32)now | (u32)(lo[i + 2] | lo[i + 3] << 8) << 16;
            if ((word & 0xfff000f0u) == 0xe7f000f0u && (i < 4 || (same16(lo, before, i - 4, n) && same16(lo, before, i - 2, n))) &&
                same16(lo, before, i + 4, n) && same16(lo, before, i + 6, n) && app_trap_add((mg_addr)(lo + i), word, 4)) {
                change_symbol_at(lo + i, &lib, NULL, &base);
                mg_info("mprotect: a trap the app wrote at %p (%s+0x%x), an ARM udf, is its SIGILL", (void *)(lo + i), lib ? lib : "?",
                        (unsigned)(lo + i - (const u8 *)base));
                i += 2;
            }
        }
    }
#else
    (void)lo;
    (void)before;
    (void)n;
    (void)p;
    (void)size;
    (void)i;
    (void)app_trap_add;
#endif
}

/* Pages of g_wx_code made not writable: what the app changed in them is said, its traps found, and what they held let go. */
static void wx_code_written(u8 *p, size_t size)
{
    u32 i;
    for (i = 0;; i++) {
        u8 *lo, *before;
        size_t n;
        mg_lock_acquire(&g_region_lock);
        if (i >= g_wx_code_count) {
            mg_lock_release(&g_region_lock);
            return;
        }
        lo = g_wx_code[i].lo;
        n = (size_t)(g_wx_code[i].hi - lo);
        before = g_wx_code[i].before;
        if (before && lo < p + size && p < lo + n) g_wx_code[i].before = NULL;
        else before = NULL;
        mg_lock_release(&g_region_lock);
        if (before) {
            wx_code_say(lo, before, n);
            wx_code_traps(lo, before, n, p, size);
            free(before);
        }
    }
}

/*
 * The flag trace-hooks: the first bytes of memory the app mapped writable and executable at once, as it makes them
 * executable only (by mprotect) -- a hook's trampoline, and a JIT's code, which is why it is a flag.
 */
static void wx_region_say(const u8 *p)
{
    static int wanted = -1;
    static volatile i32 said;
    char hex[3 * 128];
    if (wanted < 0) wanted = mg_flag("trace-hooks") ? 1 : 0;
    if (!wanted || mg_atomic_add(&said, 1) > 32) return;
    hex_of(hex, p, 64);
    mg_info("mprotect: code the app wrote at %p: %s", (const void *)p, hex);
    hex_of(hex, p + 64, 64);
    mg_info("mprotect: code the app wrote at %p: %s", (const void *)(p + 64), hex);
}

/* Whether [p, p + size) is within the calling thread's own stack, its lowest 64 KB above its lowest page (g_mprotect). */
static bool own_stack_bottom(const u8 *p, size_t size)
{
    void *lo = NULL, *hi = NULL;
    mg_thread_stack_bounds(&lo, &hi);
    return lo && hi && size && p >= (const u8 *)lo + MG_PAGE && p + size <= (const u8 *)lo + 64 * 1024 && p + size <= (const u8 *)hi;
}

static int g_mprotect(void *addr, size_t len, int prot)
{
    size_t size = MG_ALIGN_UP(len, MG_PAGE);
    u8 *p = (u8 *)addr;
    bool owned;
    /*
     * An address inside a page is refused, as Linux refuses it. Rounding it down protected a page the caller did not name:
     * Gojek's protection library asks for a guard page at an address it has not aligned (a block's start plus its header and
     * 4096), goes on when that is refused, and writes to the page before it -- which was the page this made no-access.
     */
    if ((mg_addr)addr & (MG_PAGE - 1)) {
        mg_trace("mprotect(%p, %u, prot %d): not the start of a page, refused", addr, (unsigned)len, prot);
        mg_set_errno(GE_INVAL);
        return -1;
    }
    lazy_settle(p, size);
    mg_lock_acquire(&g_region_lock);
    owned = region_of(p) != NULL;
    mg_lock_release(&g_region_lock);
    if (!owned) {
        /*
         * A library's own pages (an inline hook's, an unpacker's), once it is linked: one another thread is still linking
         * is in maps already, and an app's thread that found it there is made to wait for that (mg_ld_wait_linked: Asphalt
         * 9's mod menu patches libAsphalt9.so so). What of them is in a text its copies share, or filled as touched
         * (ld/mg_ld_text.c), is filled now and the app's from now on; written, a page becomes a copy of its own.
         */
        owned = mg_ld_wait_linked(p);
        if (owned) mg_ld_text_settle(p, size);
    }
    mg_trace("mprotect(%p, %u, prot %d)%s", addr, (unsigned)len, prot, owned ? "" : " -- not the app's memory, left alone");
    if (!owned) {
        /* An inline hook may target a bionic export implemented in the host
         * executable. Do not promise executable access we cannot grant: the
         * caller would then patch read-only host code (WhatsApp's abort hook).
         * Keep the existing treatment of non-executable stack guard requests. */
        if (prot & G_PROT_EXEC) {
            mg_warn("mprotect(%p, %u, prot %d): host memory, executable access refused", addr, (unsigned)len, prot);
            mg_set_errno(GE_ACCES);
            return -1;
        }
        /*
         * The bottom of the calling thread's own stack, where ART puts the page that ends it for its compiled code
         * (Thread::InstallImplicitProtection, ProtectStack and UnprotectStack): a frame's entry loads 16 KB below sp, and
         * the fault on that page is a stack overflow ART's fault handler turns into StackOverflowError
         * (mg_libc_misc.c, mg_signal_runtime_fault). Done as asked, within the stack's lowest 64 KB and above its lowest
         * page; no access is the host's end of a stack (mg_mem_stack_end): on Windows a guard page, as the page above the
         * lowest one is already (a thread that runs Android code has its stack committed so, mg_thread_whole_stack), and
         * guarded again after ART's StackOverflowError. Where the host cannot, as before.
         */
        if (own_stack_bottom(p, size) && ((prot & 7) ? mg_mem_protect(p, size, host_prot(prot)) : mg_mem_stack_end(p, size))) {
            mg_trace("mprotect(%p, %u, prot %d): the bottom of the thread's own stack, as asked", addr, (unsigned)len, prot);
            return 0;
        }
        /*
         * Memory the app did not get from mmap and that is not one of its
         * libraries: a thread's stack, where Android code puts a guard page
         * of its own, or something found by reading the process's map. Those
         * are the host's -- a Windows stack has its own guard page, and
         * changing a page of it, or of anything else of the system's, breaks
         * whoever owns it. The app is told it worked.
         */
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 6)
            mg_warn("mprotect(%p, %u, prot %d): not memory this layer gave the app; left as it is", addr, (unsigned)len, prot);
        return 0;
    }
    {
        /* Memory of a region of the app's that may have been reserved alone (PROT_NONE, see mmap) is committed to be given access. */
        region *r;
        bool view;
        mg_lock_acquire(&g_region_lock);
        r = region_of(p);
        view = r && r->view;
        /*
         * A copy-on-write view of the runtime's (region.cow): read-only on the host, whatever is asked, a page written made a
         * copy at the write's fault (fix_fault_kind) where the access the app last gave allows it.
         */
        if (r && r->cow) {
            const int host = (prot & 7) ? MG_PROT_R : MG_PROT_NONE;
            const size_t off = (size_t)(p - r->base), n = size < r->size - off ? size : r->size - off;
            r->cow_write = (prot & G_PROT_WRITE) != 0;
            noaccess_mark(r, off, n, !(prot & 7));
            mg_lock_release(&g_region_lock);
            if (prot & G_PROT_EXEC) {
                mg_set_errno(GE_ACCES);
                return -1;
            }
            return mg_mem_protect(p, size, host) ? 0 : (mg_set_errno(GE_ACCES), -1);
        }
        /* (Pages madvise gave back are the app's to say the access of again: committed below if given some, zero.) */
        if (r) {
            size_t off = (size_t)(p - r->base), n = size < r->size - off ? size : r->size - off;
            if (r->gone_pages) gone_mark(r, off, n, false);
            noaccess_mark(r, off, n, !(prot & 7));
            if (prot & 7) r->opened = true;
            if (r->file) r->file_prot = host_prot(prot);
            mem_note((prot & 7) ? 'A' : 'P', p, n);
        }
        mg_lock_release(&g_region_lock);
        if (r && !view && (prot & 7) && !mg_mem_commit(p, size, MG_PROT_RW)) {
            mg_set_errno(GE_NOMEM);
            return -1;
        }
        if (r && !view && !(prot & 7)) {
            /* No access: for what is committed; what is not is no-access already. */
            return mg_mem_protect_committed(p, size, MG_PROT_NONE) ? 0 : (mg_set_errno(GE_ACCES), -1);
        }
    }
    if ((prot & G_PROT_WRITE) && (prot & G_PROT_EXEC)) {
        region *r;
        bool kept, rwx = rwx_on(), libc_code;
        /*
         * The system's libc.so's own pages and its linker's (tools/libc-so.py: stubs, nothing of them walked or patched), as Android's libc.so's
         * are once an app asks so: run while they are written. An app hooks its functions inline -- AppGuard, Ark ReCode's
         * protection, ___close and __openat -- and the stubs a page shares with the one hooked (__aeabi_memcpy with __openat on
         * 32-bit ARM) run on, in the hook's own thread and in others, while the page is writable. By turns, each was a fault
         * and a flip, and under qemu, whose faults do not say a write, the hook's write to a page flipped back to executable
         * ended the process.
         */
        libc_code = rwx && mg_ld_is_megler_runtime_lib(mg_ld_lib_of(p)) &&
                    mg_ld_lib_of(p + size - 1) == mg_ld_lib_of(p);
        mg_lock_acquire(&g_region_lock);
        r = region_of(p);
        if (r) r->wx = true;
        kept = r || wx_code_add(p, size);
        /* (Another library's pages, which an inline hook patches, are written and run by turns still: what the app writes
           into its code is looked at as the page goes back to executable, for the traps it sets, wx_code_written; and a page
           of code a library unpacked is walked as it first runs, mg_ld_code_unpacked.) */
        rwx = rwx && (r ? !r->view : libc_code);
        mg_lock_release(&g_region_lock);
        if (!kept) mg_note_once("mprotect: writable and executable at once, more library pages than are kept (%p); it stays as it is", addr);
        else if (rwx && mg_mem_protect(p, size, MG_PROT_RWX)) mg_icache_flush(p, size);
        else mg_mem_protect(p, size, MG_PROT_RW);
        return 0;
    }
    if (!(prot & G_PROT_WRITE)) {
        region *r;
        bool wx, code = false;
        size_t n = 0;
        wx_code_written(p, size);
        mg_lock_acquire(&g_region_lock);
        r = region_of(p);
        wx = r && r->wx;
        /*
         * Anonymous memory of the app's made executable: code it wrote there, whose system calls by number are made the
         * core's before it runs where the flag written-svc says so (arm/mg_patch.c, mg_patch_code_written, says why only
         * then), as a library's are as it is loaded -- T-Bank's and Mir Pay's protection unpacks its code so. Its pages are
         * writable still (committed so above); a view of shared memory is left as it is, its pages another mapping's too.
         */
        if (r && r->anon && !r->view && (prot & G_PROT_EXEC)) {
            n = (size_t)(r->base + r->size - p);
            if (n > size) n = size;
            code = true;
        }
        mg_lock_release(&g_region_lock);
        if (code) mg_patch_code_written(p, n);
        /* A library's own pages that it wrote (an unpacker's): what of them was packed when it was loaded, walked now (x86; 32-bit
           ARM: the code its init function unpacked, arm/mg_patch.c). */
        if (!r && (prot & G_PROT_EXEC)) mg_ld_code_unpacked(p, size);
        if (wx && (prot & G_PROT_EXEC)) wx_region_say(p);
    }
    if (!mg_mem_protect(p, size, host_prot(prot))) {
        mg_set_errno(GE_ACCES);
        return -1;
    }
    if (prot & G_PROT_EXEC) mg_icache_flush(p, size);
    return 0;
}

/* A write-or-execute fault in a region, or a library's page, that wants both: give the page what this access needs. */
/* A fault in a region of the app's that nothing here repaired: the page's state as this layer and the host see it, and its last changes. */
static void say_unrepaired(mg_addr address, bool write, bool exec)
{
    static volatile i32 said;
    u8 *page = (u8 *)MG_ALIGN_DOWN(address, (mg_addr)MG_PAGE);
    char state[300], events[600], host[80];
    bool committed = false;
    int prot = -2;
    region *r;
    mg_lock_acquire(&g_region_lock);
    r = region_of((const void *)address);
    if (!r) {
        mg_lock_release(&g_region_lock);
        return;
    }
    if (mg_atomic_add(&said, 1) > 6) {
        mg_lock_release(&g_region_lock);
        return;
    }
    {
        size_t index = (size_t)(page - r->base) / MG_PAGE;
        snprintf(state, sizeof(state), "region %08x+%u (%s%s%s%s), the page %s, %s, %s", (unsigned)(mg_addr)r->base, (unsigned)r->size,
                 r->anon ? "anonymous" : "not anonymous", r->view ? ", a view" : "", r->file ? ", a file's" : "", r->wx ? ", written and run" : "",
                 live_has(r, index) ? "the app's" : "unmapped", noaccess_has(r, index) ? "made no-access by the app" : "not made no-access",
                 gone_has(r, index) ? "given back" : "not given back");
    }
    mem_events_of(page, events, sizeof(events));
    mg_lock_release(&g_region_lock);
    if (mg_mem_page_state(page, &committed, &prot))
        snprintf(host, sizeof(host), "%s, access %d", committed ? "committed" : "not committed", prot);
    else
        snprintf(host, sizeof(host), "nothing (it cannot say)");
    mg_warn("mmap: a fault at %08x (%s) not repaired: %s; the host says %s; its last changes:%s", (unsigned)address,
            write ? "written" : exec ? "run" : "read", state, host, events[0] ? events : " none kept");
}

static bool fix_fault(mg_addr address, bool write, bool exec, mg_addr pc);

bool mg_mmap_fix_fault(mg_addr address, bool write, bool exec, mg_addr pc)
{
    if (fix_fault(address, write, exec, pc)) return true;
    say_unrepaired(address, write, exec);
    return false;
}

/*
 * The page already has the access the fault wanted: another thread repaired it meanwhile -- two threads touching the same
 * pages given back at once, the second's fault handled after the first had committed them again (Play Store's WebView ended
 * so, PartitionAlloc writing a slot span's free list on two threads) -- and the instruction is to run again. Three times
 * running at the same address on a thread is no race: the fault is then the app's. Running: each fault within 50 ms of the
 * one before, the instruction run again in between. Faults further apart are races of their own, each repaired, and were
 * counted together: Chrome's renderer writes the same word of a slot span each time its pages are given back and taken
 * again, about once a second, and the fourth such race in Speedometer was taken for the app's fault -- its page committed
 * and writable -- and ended the renderer (HP Elite x3, 0.1.0.798, at 4faf9bfc; the same address had been repaired so before).
 */
static MG_THREAD_LOCAL mg_addr t_retried_at;
static MG_THREAD_LOCAL u64 t_retried_ns;
static MG_THREAD_LOCAL int t_retries;
static bool now_accessible(const u8 *page, mg_addr address, bool write)
{
    bool committed = false;
    int prot = -2;
    u64 now;
    if (!mg_mem_page_state(page, &committed, &prot) || !committed) return false;
    if (!(prot == MG_PROT_RW || (!write && (prot == MG_PROT_R || prot == MG_PROT_RX)))) return false;
    now = mg_time_monotonic_ns();
    if (t_retried_at != address || now - t_retried_ns > 50000000ull) {
        t_retried_at = address;
        t_retries = 0;
    }
    t_retried_ns = now;
    return ++t_retries <= 3;
}

/*
 * Whether a region wanted writable and executable at once is made so on the host (mg_mem_rwx; the flag no-rwx: never).
 * Found out by mmap and mprotect, which ask first; the fault handler only reads what they found (rwx_known): asking reads
 * a flag file and, on Windows, runs a probe, neither of which a fault handler may do.
 */
static volatile i32 g_rwx = -1;

static bool rwx_on(void)
{
    if (g_rwx < 0) g_rwx = mg_flag("no-rwx") ? 0 : mg_mem_rwx() ? 1 : 0;
    return g_rwx > 0;
}

static bool rwx_known(void) { return g_rwx > 0; }

/* Whether `address` is on a page written and run by turns: a region asked writable and executable, or a library's page so. */
bool mg_mmap_wx_page(mg_addr address)
{
    region *r;
    bool wx;
    u8 *page = (u8 *)MG_ALIGN_DOWN(address, (mg_addr)MG_PAGE);
    mg_lock_acquire(&g_region_lock);
    r = region_of((const void *)address);
    wx = r ? r->wx : wx_code_has(page);
    mg_lock_release(&g_region_lock);
    return wx;
}

/*
 * The faults fix_fault repaired, by kind (mg_mmap_fault_kinds): a page madvise gave back, touched again; a page another
 * thread repaired meanwhile; a page of the app's this layer left decommitted, healed; a page written and run by turns,
 * flipped (or made writable and executable at once again). The exception line of run/mg_cpu.c says them apart.
 */
static volatile i32 g_fixed_back, g_fixed_race, g_fixed_heal, g_fixed_wx, g_fixed_lazy, g_fixed_cow;

void mg_mmap_fault_kinds(u32 *back, u32 *race, u32 *heal, u32 *wx, u32 *lazy)
{
    /* (And the pages of copy-on-write views made copies as written: region.cow.) */
    if (lazy) *lazy = (u32)g_fixed_lazy + (u32)g_fixed_cow;
    if (back) *back = (u32)g_fixed_back;
    if (race) *race = (u32)g_fixed_race;
    if (heal) *heal = (u32)g_fixed_heal;
    if (wx) *wx = (u32)g_fixed_wx;
}

static bool fix_fault_kind(mg_addr address, bool write, bool exec, mg_addr pc);

static bool fix_fault(mg_addr address, bool write, bool exec, mg_addr pc)
{
    return fix_fault_kind(address, write, exec, pc);
}

static bool fix_fault_kind(mg_addr address, bool write, bool exec, mg_addr pc)
{
    /* A page of a private file mapping filled as touched, touched first (lazy_fill). */
    if (lazy_fill(address, write)) {
        mg_atomic_add(&g_fixed_lazy, 1);
        return true;
    }
    region *r;
    bool wx, rwx, back = false;
    u8 *page = (u8 *)MG_ALIGN_DOWN(address, (mg_addr)MG_PAGE);
    if (!exec && g_cow_views) {
        /*
         * A page of a copy-on-write view the app may write (region.cow): made a copy of its own now, and the write goes on.
         * Any fault there that is not a run is a write -- the view is readable wherever the app may read it, no-access where
         * it may not (then cow_write is off) -- and a host that cannot tell a write from a read (Linux on ARM) says read.
         */
        bool cow;
        mg_lock_acquire(&g_region_lock);
        r = region_of((const void *)address);
        cow = r && r->cow && r->cow_write && live_has(r, (size_t)(page - r->base) / MG_PAGE) && !noaccess_has(r, (size_t)(page - r->base) / MG_PAGE);
        mg_lock_release(&g_region_lock);
        if (cow && mg_mem_protect(page, MG_PAGE, MG_PROT_RW)) {
            mg_atomic_add(&g_fixed_cow, 1);
            return true;
        }
    }
    if (g_gone) {
        /* A page madvise gave back, touched: committed again, zero, with the others given back of its 64 KB. */
        mg_lock_acquire(&g_region_lock);
        r = region_of((const void *)address);
        if (r && gone_has(r, (size_t)(page - r->base) / MG_PAGE)) {
            size_t block = (size_t)(page - r->base) & ~(size_t)0xFFFF;
            back = gone_back(r, block, 0x10000 < r->size - block ? 0x10000 : r->size - block) && !gone_has(r, (size_t)(page - r->base) / MG_PAGE);
        }
        mg_lock_release(&g_region_lock);
        if (back && !exec) {
            mg_atomic_add(&g_fixed_back, 1);
            return true;
        }
    }
    if (!back && !exec && now_accessible(page, address, write)) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 4)
            mg_info("mmap: a fault at %08x (%s) found its page there already, repaired by another thread: run again", (unsigned)address,
                    write ? "written" : "read");
        mg_atomic_add(&g_fixed_race, 1);
        return true;
    }
    if (!back && !exec) {
        /*
         * A page of the app's anonymous memory that it has and did not make no-access, which the host has no longer committed
         * and nothing marked as given back: one of this layer's decommits left it so. Committed again, zero, as a page
         * given back is, and said (the first few times) with what was last done to it, so that the way it got there is found.
         * (Not a page of a region written and run by turns, whose faults are flips: below.)
         */
        bool heal = false, committed = true, known = false;
        int prot = 0;
        char events[600];
        mg_lock_acquire(&g_region_lock);
        r = region_of((const void *)address);
        if (r && r->anon && !r->view && !r->file && !r->wx) {
            size_t index = (size_t)(page - r->base) / MG_PAGE;
            known = mg_mem_page_state(page, &committed, &prot);
            if (live_has(r, index) && !noaccess_has(r, index)) {
                /* Not committed: committed again, zero. Committed with no access, which the app did not ask for: given it back. */
                if (!known || !committed) heal = mg_mem_commit(page, MG_PAGE, MG_PROT_RW);
                else if (prot == MG_PROT_NONE) heal = mg_mem_protect(page, MG_PAGE, MG_PROT_RW);
                if (heal) mem_note('F', page, MG_PAGE);
            }
        }
        if (heal) mem_events_of(page, events, sizeof(events));
        mg_lock_release(&g_region_lock);
        if (heal) {
            static volatile i32 said;
            if (mg_atomic_add(&said, 1) <= 8)
                mg_warn("mmap: a page of the app's at %08x was %s and not marked given back (%s), %s; its last changes:%s", (unsigned)(mg_addr)page,
                        known && committed ? "committed with no access" : "not committed", write ? "written" : "read",
                        known && committed ? "given access again" : "committed again", events[0] ? events : " none kept");
            mg_atomic_add(&g_fixed_heal, 1);
            return true;
        }
    }
    if (!write && !exec) return false;
    rwx = rwx_known();
    mg_lock_acquire(&g_region_lock);
    r = region_of((const void *)address);
    wx = r ? r->wx : wx_code_has(page);
    rwx = rwx && r && !r->view;
    mg_lock_release(&g_region_lock);
    if (!wx) return false;
    /*
     * A page of a library's that writes itself: the instruction that writes is on the page it writes, which flipped to
     * writable for the write and back to executable for the instruction would go round and round -- Titanium Backup's
     * libtitanium.so decrypts its code so, from the page it decrypts (xor byte ptr [edx], al, both at its start), and the
     * app stood still at its first screen. Writable and executable at once where the host allows it (as the app asked by
     * mprotect); its traps are still looked for when the app makes the page executable alone again (wx_code_written).
     */
    if (write && !r && rwx_known() && pc && MG_ALIGN_DOWN(pc, (mg_addr)MG_PAGE) == (mg_addr)page && mg_mem_protect(page, MG_PAGE, MG_PROT_RWX)) {
        static volatile i32 said;
        mg_icache_flush(page, MG_PAGE);
        if (!mg_atomic_xchg(&said, 1)) mg_info("mmap: library code at %p writes its own page: writable and executable at once", (void *)pc);
        mg_atomic_add(&g_fixed_wx, 1);
        return true;
    }
    /* A page of a region that is writable and executable at once where the phone allows it, committed again (madvise) or
       made otherwise since: so again, no flip from then on. */
    if (rwx && mg_mem_protect(page, MG_PAGE, MG_PROT_RWX)) {
        mg_icache_flush(page, MG_PAGE);
        mg_atomic_add(&g_fixed_wx, 1);
        return true;
    }
    if (exec) {
        /*
         * (A library's page of the code its init function unpacked, run without an mprotect back to executable: walked now,
         * while it is still writable, as that mprotect would have had it. libAppGuard.so's stub, Ark ReCode's, asks for its
         * code read-write-execute twice and never for read-execute; a library's page asked for so is writable here until it
         * runs.)
         */
        if (!r) mg_ld_code_unpacked(page, MG_PAGE);
        if (!mg_mem_protect(page, MG_PAGE, MG_PROT_RX)) return false;
        mg_icache_flush(page, MG_PAGE);
        mg_atomic_add(&g_fixed_wx, 1);
        return true;
    }
    if (!mg_mem_protect(page, MG_PAGE, MG_PROT_RW)) return false;
    mg_atomic_add(&g_fixed_wx, 1);
    return true;
}

/*
 * Whether the app may write [p, p + n), as the kernel finds out before it copies a system call's answer there
 * (copy_to_user): where the app made a page read-only the call says EFAULT, where the app's own store would fault. A page
 * this layer took the access from -- given back after madvise, flipped to executable, decommitted by it -- is repaired
 * first, as the app's own write would have it (fix_fault) -- where the host can say a page's access: elsewhere (POSIX) this
 * layer leaves the app's pages as the app asked. Chromium checks that its protected memory is read-only so, getrlimit into
 * it to fail with EFAULT (base::AssertMemoryIsReadOnly): Megler wrote the limit there and Chrome 158 ended as it opened its
 * first tab (0.1.0.756).
 */
bool mg_mmap_writable(void *p, size_t n)
{
    u8 *page, *end = (u8 *)p + (n ? n : 1);
    bool committed;
    int prot;
    for (page = (u8 *)MG_ALIGN_DOWN((mg_addr)p, (mg_addr)MG_PAGE); page < end; page += MG_PAGE)
        if (mg_mem_writable(page < (u8 *)p ? p : page) == 0 && !(mg_mem_page_state(page, &committed, &prot) && fix_fault((mg_addr)page, true, false, 0)))
            return false;
    return true;
}

/*
 * Whether the app may read [p, p + n), as the kernel finds out before it copies a system call's argument from there
 * (copy_from_user): EFAULT where the app's own load would fault. Pages this layer took the access from are repaired first,
 * as mg_mmap_writable does. TikTok's libart_sym.so tells good pointers from bad so (art::IsValidPtr writes them to
 * /dev/random); where every write there came back whole, it took 0x400 for a pointer and ended (Starkka15's Anuwp 0.1.0.246).
 */
bool mg_mmap_readable(const void *p, size_t n)
{
    const u8 *page, *end = (const u8 *)p + (n ? n : 1);
    bool committed;
    int prot;
    if (end < (const u8 *)p) return false;
    for (page = (const u8 *)MG_ALIGN_DOWN((mg_addr)p, (mg_addr)MG_PAGE); page < end; page += MG_PAGE) {
        if (!mg_mem_page_state(page, &committed, &prot)) return true;   /* the host cannot say (POSIX) */
        if (committed && (prot < 0 || (prot & MG_PROT_R))) continue;   /* (-1: copy-on-write or a guard page) */
        if (!fix_fault((mg_addr)page, false, false, 0)) return false;
    }
    return true;
}

void mg_mmap_given_back(u64 *given, u64 *again)
{
    mg_lock_acquire(&g_region_lock);
    if (given) *given = g_given_back;
    if (again) *again = g_taken_again;
    mg_lock_release(&g_region_lock);
}

/*
 * The census of the addresses (mg_host_address_census) asks whose an allocation is: an app's mapping is said by the
 * library that made it -- Go's runtime in one, by number -- or as the app's, where none is known. The names are kept, one
 * for each library and kind, since the census tells owners apart by their names' pointers. Under g_region_lock.
 */
static struct { const mg_lib *lib; bool go; char name[80]; } g_owner_names[24];
static u32 g_nowner_names;

static const char *owner_name(const mg_lib *lib, bool go)
{
    u32 i;
    if (!lib) return "the app's mappings";
    for (i = 0; i < g_nowner_names; i++)
        if (g_owner_names[i].lib == lib && g_owner_names[i].go == go) return g_owner_names[i].name;
    if (g_nowner_names == MG_COUNT(g_owner_names)) return "the app's mappings";
    g_owner_names[i].lib = lib;
    g_owner_names[i].go = go;
    snprintf(g_owner_names[i].name, sizeof(g_owner_names[i].name), go ? "Go's runtime in %s" : "%s's mappings", mg_ld_lib_name(lib));
    g_nowner_names++;
    return g_owner_names[i].name;
}

bool mg_mmap_holds(const void *p)
{
    region *r;
    bool held = false;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r && !held; r = r->next) held = (const u8 *)p >= r->base && (const u8 *)p < r->base + r->size;
    mg_lock_release(&g_region_lock);
    return held;
}

#if defined(MG_WP81) && MG_ARCH_ARM32
/* A reservation can include holes. The translator separately verifies
   that the host has committed this page with execute permission. */
bool mg_mmap_live_page(const void *p)
{
    bool live = false;
    mg_lock_acquire(&g_region_lock);
    region *r = region_of(p);
    if (r) {
        size_t page = (size_t)((const u8 *)p - r->base) / MG_PAGE;
        live = live_has(r, page) && !noaccess_has(r, page) && !gone_has(r, page);
    }
    mg_lock_release(&g_region_lock);
    return live;
}
#endif

mg_mmap_file *mg_mmap_files(u32 *count)
{
    region *r;
    mg_mmap_file *out = NULL;
    u32 n = 0, cap = 0;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next) {
        size_t page = 0, pages = r->size / MG_PAGE;
        const region *before;
        if (!r->path) continue;
        /* (A view shared with mappings listed already is said once: view_again.) */
        for (before = g_regions; before != r && !(r->view_users && before->view == r->view); before = before->next) {}
        if (before != r) continue;
        /* (Each run of the pages it still has is a mapping of its own, as munmap splits one in two on Linux.) */
        while (page < pages) {
            size_t first;
            if (!live_has(r, page)) {
                page++;
                continue;
            }
            for (first = page; page < pages && live_has(r, page); page++) {}
            if (n == cap) {
                cap = cap ? cap * 2 : 32;
                out = (mg_mmap_file *)mg_realloc(out, cap * sizeof(*out));
            }
            out[n].lo = (mg_addr)(r->base + first * MG_PAGE);
            out[n].hi = (mg_addr)(r->base + page * MG_PAGE);
            out[n].offset = r->path_offset + (u64)first * MG_PAGE;
            out[n].ino = r->path_ino;
            out[n].prot = r->path_prot;
            out[n].shared = r->path_shared;
            out[n].path = mg_strdup(r->path);
            n++;
        }
    }
    mg_lock_release(&g_region_lock);
    *count = n;
    return out;
}

void mg_mmap_files_free(mg_mmap_file *files, u32 count)
{
    u32 i;
    for (i = 0; i < count; i++) free(files[i].path);
    free(files);
}

const char *mg_mmap_whose(const void *base)
{
    region *r;
    const char *name = NULL;
    mg_lock_acquire(&g_region_lock);
    /* (Each piece of a pieced region is an allocation of its own to the census.) */
    for (r = g_regions; r; r = r->next)
        if (!r->view && (r->base == (const u8 *)base || (r->pieced && (const u8 *)base > r->base && (const u8 *)base < r->base + r->size &&
                                                         !((size_t)((const u8 *)base - r->base) % PIECE)))) {
            name = owner_name(r->maker, r->go);
            break;
        }
    mg_lock_release(&g_region_lock);
    return name;
}

/* Whose a view of the app's is (its region's view, at `base`): the library that mapped it, "...'s views" (the address map). */
const char *mg_mmap_view_whose(const void *base)
{
    static struct { const char *owner; char name[80]; } names[24];
    static u32 nnames;
    region *r;
    const char *owner = NULL;
    u32 i;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r && !owner; r = r->next)
        if (r->view == base) owner = owner_name(r->maker, r->go);
    mg_lock_release(&g_region_lock);
    if (!owner) return NULL;
    for (i = 0; i < nnames && names[i].owner != owner; i++) {}
    if (i == nnames) {
        size_t n;
        if (i == MG_COUNT(names)) return "the app's views";
        names[i].owner = owner;
        snprintf(names[i].name, sizeof(names[i].name), "%s", owner);
        /* ("libchrome.so's mappings" -> "libchrome.so's views") */
        n = strlen(names[i].name);
        if (n > 8 && !strcmp(names[i].name + n - 8, "mappings")) snprintf(names[i].name + n - 8, sizeof(names[i].name) - (n - 8), "views");
        nnames++;
    }
    return names[i].name;
}

void mg_mmap_usage(u64 *anon, u64 *files)
{
    region *r;
    u64 a = 0, f = 0;
    size_t page, pages;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next) {
        u64 n = 0;
        if (r->view) continue;
        pages = r->size / MG_PAGE;
        for (page = 0; page < pages; page++)
            if (live_has(r, page) && !noaccess_has(r, page) && !gone_has(r, page)) n++;
        if (r->anon) a += n * MG_PAGE;
        else f += n * MG_PAGE;
    }
    mg_lock_release(&g_region_lock);
    if (anon) *anon = a;
    if (files) *files = f;
}

/*
 * The app's mappings by what they are, the largest first, said in `out`: a file's (by its name, a copy of its bytes or a
 * view of the file) and anonymous memory by the library whose code mapped it. What holds the addresses of a 32-bit process
 * where the census by kind says only "libart.so's mappings" (Facebook under ART on 0.1.0.938: 816 MB of them, out of
 * addresses at 3.5 minutes where Megler's own runtime kept 385 MB free).
 */
void mg_mmap_census(char *out, size_t cap)
{
    enum { KEYS = 96, SAY = 14 };
    struct { const char *name; const char *maker; u8 kind; u64 bytes, closed, reserved; u32 count; } k[KEYS];
    int nk = 0, i, j, said;
    size_t used = 0;
    region *r;
    out[0] = 0;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next) {
        const char *name = NULL, *maker = r->maker ? mg_ld_lib_name(r->maker) : "the layer";
        u8 kind;
        size_t page, pages = r->size / MG_PAGE;
        u64 n = 0, closed = 0, reserved, gone = 0;
        for (page = 0; page < pages; page++)
            if (live_has(r, page)) {
                if (!noaccess_has(r, page)) n++;
                else closed++;
                if (gone_has(r, page)) gone++;
            }
        /*
         * (A view other mappings share, view_again, counted a part each: Android's ICU data is mapped by libjavacore and by
         * ICU4J, one view of 23 MB that the line said as 45, on 0.1.0.950.)
         */
        if (r->view && r->view_users && *r->view_users > 1) n /= (u64)*r->view_users;
        /* (And of a mapping of the app's own, what of it is reserved and not committed: what it spans that nothing uses -- at
           least its pages given back or never touched (gone_mark), where the host says nothing of it, as POSIX's does not.) */
        reserved = r->view ? 0 : mg_host_reserved_in(r->base, r->size);
        if (gone * MG_PAGE > reserved) reserved = gone * MG_PAGE;
        if (!n && !closed && reserved < ((u64)1 << 20)) continue;
        if (r->path) {
            name = strrchr(r->path, '/');
            name = name ? name + 1 : r->path;
            kind = r->view ? 1 : 2;          /* a view of the file; a copy of its bytes */
        } else {
            kind = r->view ? 3 : r->anon ? 0 : 4;    /* shared memory; anonymous; a file mapped over another mapping */
            /* (A private mapping of shared memory by its name: each of ART's spaces is one, "dalvik-main space" and the rest.) */
            name = r->shm_name;
        }
        for (i = 0; i < nk; i++)
            if (k[i].kind == kind && (name ? k[i].name && !strcmp(k[i].name, name) : !k[i].name && !strcmp(k[i].maker, maker))) break;
        if (i == nk) {
            if (nk == KEYS) continue;
            k[nk].name = name;
            k[nk].maker = maker;
            k[nk].kind = kind;
            k[nk].bytes = 0;
            k[nk].closed = 0;
            k[nk].reserved = 0;
            k[nk].count = 0;
            nk++;
        }
        k[i].bytes += n * MG_PAGE;
        k[i].closed += closed * MG_PAGE;
        k[i].reserved += reserved;
        k[i].count++;
    }
    /* (Said while the lock is held: the names are the regions' own.) */
    for (said = 0; said < SAY && said < nk; said++) {
        static const char *const kinds[] = { "anonymous", "a view", "a copy", "shared memory", "over another mapping" };
        int best = said;
        /* (By what they span with the app's pages, no-access ones too.) */
        for (j = said + 1; j < nk; j++) if (k[j].bytes + k[j].closed > k[best].bytes + k[best].closed) best = j;
        if (best != said) {
            char t[sizeof(k[0])];
            memcpy(t, &k[said], sizeof(t));
            memcpy(&k[said], &k[best], sizeof(t));
            memcpy(&k[best], t, sizeof(t));
        }
        if (k[said].bytes < ((u64)1 << 20) && k[said].closed < ((u64)1 << 20) && k[said].reserved < ((u64)1 << 20)) break;
        used += (size_t)snprintf(out + used, cap > used ? cap - used : 0, "%s%s %u MB (%s, %s%s%u", said ? "; " : "",
                                 k[said].name ? k[said].name : k[said].maker, (unsigned)(k[said].bytes >> 20), kinds[k[said].kind],
                                 k[said].name ? k[said].maker : "", k[said].name ? ", " : "", (unsigned)k[said].count);
        /* (And what of them the app made no-access -- the part of a reservation not opened yet -- and what is reserved and not
           committed: no-access and never given access, or given back by madvise and not touched since.) */
        if (used < cap && k[said].closed >= ((u64)1 << 20))
            used += (size_t)snprintf(out + used, cap - used, "; %u MB no access", (unsigned)(k[said].closed >> 20));
        if (used < cap && k[said].reserved >= ((u64)1 << 20))
            used += (size_t)snprintf(out + used, cap - used, "; %u MB not committed", (unsigned)(k[said].reserved >> 20));
        if (used < cap) used += (size_t)snprintf(out + used, cap - used, ")");
        if (used >= cap) break;
    }
    mg_lock_release(&g_region_lock);
}

/*
 * The addresses of the app's views: of shared memory, and of files mapped read-only (a font of Windows's, a resource file),
 * each view once however many mappings share it (view_again: each of them counts its part). The memory census's views by kind.
 */
void mg_mmap_view_usage(u64 *shm, u64 *files)
{
    region *r;
    u64 s = 0, f = 0;
    mg_lock_acquire(&g_region_lock);
    for (r = g_regions; r; r = r->next) {
        u64 n;
        if (!r->view) continue;
        n = MG_ALIGN_UP((u64)r->view_size, (u64)65536);
        if (r->view_users && *r->view_users > 1) n /= (u64)*r->view_users;
        if (r->path) f += n;
        else s += n;
    }
    mg_lock_release(&g_region_lock);
    if (shm) *shm = s;
    if (files) *files = f;
}

/* madvise: anonymous memory given back (see the top); any other advice is taken and nothing done. */
#define G_MADV_DONTNEED 4
#define G_MADV_FREE 8
static MG_HOSTCB void given_back(u8 *at, size_t n, void *user)
{
    region *r = (region *)user;
    gone_mark(r, (size_t)(at - r->base), n, true);
    mem_note('D', at, n);
}

/* Whether madvise is Go's runtime giving pages of its heap back (see the top): a system call by number of a library of Go's. */
static bool go_gives_back(void)
{
    mg_addr site = mg_bionic_syscall_site();
    return site && mg_ld_lib_is_go(mg_ld_lib_of((const void *)MG_CODE_ADDR(site)));
}

/*
 * Go's pages just given back in [offset, offset + size) of a region committed again at once (see the top), zero; what
 * could not be (the system out of memory) is added to *failed and stays given back. Under the lock.
 */
static u64 g_kept;
static size_t gone_kept(region *r, size_t offset, size_t size, size_t *failed)
{
    size_t page = offset / MG_PAGE, end = (offset + size) / MG_PAGE, first, kept = 0;
    if (end > r->size / MG_PAGE) end = r->size / MG_PAGE;
    while (page < end) {
        if (!gone_has(r, page) || noaccess_has(r, page)) {
            page++;
            continue;
        }
        for (first = page; page < end && gone_has(r, page) && !noaccess_has(r, page); page++) {}
        if (!mg_mem_commit(r->base + first * MG_PAGE, (page - first) * MG_PAGE, MG_PROT_RW)) {
            *failed += (page - first) * MG_PAGE;
            continue;
        }
        gone_mark(r, first * MG_PAGE, (page - first) * MG_PAGE, false);
        mem_note('K', r->base + first * MG_PAGE, (page - first) * MG_PAGE);
        kept += (page - first) * MG_PAGE;
    }
    return kept;
}

static int g_madvise(void *addr, size_t len, int advice)
{
    u8 *p = (u8 *)addr, *end;
    size_t given = 0, kept = 0, failed = 0;
    u64 total = 0, again = 0, go_kept = 0;
    bool say = false, go;
    if ((mg_addr)p & (MG_PAGE - 1)) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    if ((advice != G_MADV_DONTNEED && advice != G_MADV_FREE) || !len) return 0;
    lazy_settle(p, MG_ALIGN_UP(len, MG_PAGE));
    go = go_gives_back();
    end = p + MG_ALIGN_UP(len, MG_PAGE);
    mg_lock_acquire(&g_region_lock);
    while (p < end) {
        region *r = region_of(p), *n;
        u8 *stop = end;
        if (!r) {
            /* Not the app's mapping: on to the next region that is, if any is in the range. */
            for (n = g_regions; n; n = n->next)
                if (n->base > p && n->base < stop) stop = n->base;
            p = stop;
            continue;
        }
        if (r->base + r->size < stop) stop = r->base + r->size;
        if (r->anon && !r->view && !r->file) {
            size_t discarded = mg_mem_discard(p, (size_t)(stop - p), given_back, r);
            given += discarded;
            if (go && discarded) kept += gone_kept(r, (size_t)(p - r->base), (size_t)(stop - p), &failed);
        }
        p = stop;
    }
    if (given) {
        /* (Said at each 64 MB more given back: how much has been, how much of it was touched again, how much was Go's.) */
        say = (g_given_back >> 26) != ((g_given_back + given) >> 26);
        g_given_back += given;
        g_kept += kept;
        total = g_given_back;
        again = g_taken_again;
        go_kept = g_kept;
    }
    mg_lock_release(&g_region_lock);
    if (given) mg_mem_set_before_system_write(before_system_write);
    if (failed) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 4)
            mg_warn("mmap: %u KB of Go's heap given back could not be committed again (out of memory): a goroutine put on them ends the process",
                    (unsigned)(failed >> 10));
    }
    if (say && go_kept)
        mg_info("mmap: %u MB given back to the system with madvise so far, %u MB of it touched again, %u MB of it Go's heap, kept committed",
                (unsigned)(total >> 20), (unsigned)(again >> 20), (unsigned)(go_kept >> 20));
    else if (say)
        mg_info("mmap: %u MB given back to the system with madvise so far, %u MB of it touched again", (unsigned)(total >> 20), (unsigned)(again >> 20));
    return 0;
}
static int g_mlock(const void *addr, size_t len) { (void)addr; (void)len; return 0; }
/* msync: what was written into a shared file mapping goes to the file now (the mappings' lock let go while it does). */
static int g_msync(void *addr, size_t len, int flags)
{
#ifdef MG_WP81
    if (((mg_addr)addr & (MG_PAGE-1)) || len > SIZE_MAX-(mg_addr)addr ||
        (flags & ~7) || (flags & 5)==5) { mg_set_errno(GE_INVAL); return -1; }
#endif
    (void)flags;
    write_back_range(addr, len);
    return 0;
}
static int g_mincore(void *addr, size_t len, u8 *vec)
{
    size_t i, n = MG_ALIGN_UP(len, MG_PAGE) / MG_PAGE;
#ifdef MG_WP81
    if ((mg_addr)addr & (MG_PAGE-1)) { mg_set_errno(GE_INVAL); return -1; }
    if (len > SIZE_MAX-(MG_PAGE-1) || len > SIZE_MAX-(mg_addr)addr) { mg_set_errno(GE_NOMEM); return -1; }
    if (n && ((mg_addr)vec > SIZE_MAX-n || !mg_mmap_writable(vec,n))) { mg_set_errno(GE_FAULT); return -1; }
#endif
    (void)addr;
    for (i = 0; i < n; i++) vec[i] = 1;
    return 0;
}

const mg_sym mg_tab_mem[] = {
    MG_WRAP("malloc", mg_g_malloc),
    MG_WRAP("calloc", mg_g_calloc),
    MG_WRAP("realloc", mg_g_realloc),
    MG_WRAP("free", mg_g_free),
    MG_WRAP("memalign", g_memalign),
    MG_WRAP("posix_memalign", g_posix_memalign),
    MG_WRAP("aligned_alloc", g_aligned_alloc),
    MG_WRAP("valloc", g_valloc),
    MG_WRAP("pvalloc", g_pvalloc),
    MG_WRAP("malloc_usable_size", g_malloc_usable_size),
    MG_WRAP("mallopt", g_mallopt),
    MG_WRAP("malloc_trim", g_malloc_trim),
    MG_WRAP("mallinfo", g_mallinfo),
    MG_WRAP("reallocarray", g_reallocarray),
    MG_WRAP("_Znw" CXX_SIZE, g_new),
    MG_WRAP("_Zna" CXX_SIZE, g_new),
    MG_WRAP("_Znw" CXX_SIZE "RKSt9nothrow_t", g_new_nothrow),
    MG_WRAP("_Zna" CXX_SIZE "RKSt9nothrow_t", g_new_nothrow),
    MG_WRAP("_ZdlPv", g_delete),
    MG_WRAP("_ZdaPv", g_delete),
    MG_WRAP("_ZdlPvRKSt9nothrow_t", g_delete_nothrow),
    MG_WRAP("_ZdaPvRKSt9nothrow_t", g_delete_nothrow),
    MG_WRAP("_ZdlPv" CXX_SIZE, g_delete_sized),
    MG_WRAP("_ZdaPv" CXX_SIZE, g_delete_sized),
    MG_WRAP("mmap", g_mmap), MG_WRAP("__mmap2", mg_g_mmap2),
    MG_WRAP("mmap64", g_mmap64),
    MG_WRAP("munmap", g_munmap), MG_WRAP("mremap", g_mremap),
    MG_WRAP("mprotect", g_mprotect),
    MG_WRAP("madvise", g_madvise),
    MG_WRAP("posix_madvise", g_madvise),
    MG_WRAP("mlock", g_mlock),
    MG_WRAP("munlock", g_mlock),
    MG_WRAP("msync", g_msync),
    MG_WRAP("mincore", g_mincore),
    MG_END
};
