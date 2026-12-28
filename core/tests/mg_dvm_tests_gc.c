/*
 * The collector (docs/JAVA.md, "The collector"), from the heap up: what an address inside an object is found to be.
 */
#include <stdio.h>

#include "../src/dvm/mg_dvm_internal.h"
#include "mg_dvm_tests.h"

/* A thread that holds an object only in a C local while it waits: what its stack keeps, found while it is stopped. */
typedef struct held {
    mg_jobj *volatile object;
    volatile i32 stage;                /* 1 it holds it, 2 it may let go */
} held;

static MG_NOINLINE void hold_in_a_local(held *h)
{
    mg_jobj *volatile mine = mg_dvm_new_array("[I", 7);
    h->object = mine;
    mg_atomic_xchg(&h->stage, 1);
    while (h->stage == 1) mg_thread_yield();
    /* Still used after the census: kept to here by the stack. */
    h->object = mine;
}

static MG_HOSTCB void holder_main(void *p)
{
    held *h = (held *)p;
    mg_dvm_self();
    hold_in_a_local(h);
}

/*
 * A census: a collection that marks and frees nothing. Every object that something holds is found, through each kind of root,
 * and garbage is not: an array only a C local of another thread holds, while that thread is stopped; a global reference; a
 * static field (a fixture's); a chain through an object array; an interior pointer to an array's elements.
 */
static void test_gc_census(void)
{
    static held h;
    mg_dvm_gc_result r;
    mg_jobj *global, *outer, *inner, *interior_of;
    /* The garbage's addresses where no scan looks: the C library's heap. */
    mg_addr *garbage = (mg_addr *)malloc(sizeof(mg_addr) * 100);
    volatile mg_addr interior;
    mg_thread *t;
    mg_jobj *volatile kept;
    int i, unmarked = 0;
    say("the collector: a census (marks only)");
    if (!garbage) return;
    /*
     * (No collection of the tests' own budget among these, as in test_gc_collect: one alongside the app, asked by the
     * allocations below, swept the garbage before the census counted it, which then found every object reachable, 20320
     * of 20320, in a Windows run of 2026-11-07.)
     */
    mg_dvm_gc_alongside_wait();
    mg_dvm_gc_set_min_budget(64u << 20);
    for (i = 0; i < 100; i++) garbage[i] = (mg_addr)mg_dvm_new_array("[B", 40 + i);
    global = mg_dvm_new_string("held by a global reference");
    mg_dvm_add_root(&global);
    outer = mg_dvm_new_array("[Ljava/lang/Object;", 3);
    inner = mg_dvm_new_string("inside an array");
    outer->u.oarr.v[1] = inner;
    kept = outer;
    interior_of = mg_dvm_new_array("[C", 50);
    interior = (mg_addr)interior_of->u.arr.data + 20;
    interior_of = NULL;
    memset((void *)&h, 0, sizeof(h));
    t = mg_thread_start(holder_main, (void *)&h, 0, "gc-holder");
    CHECK(t != NULL);
    while (t && h.stage != 1) mg_thread_yield();
    CHECK(mg_dvm_gc_census(&r));
    say("  %u objects, %u reachable (%u KB), %u of them found first by a conservative root; %u threads stopped; %.1f ms to stop, %.1f to mark",
        (unsigned)r.objects, (unsigned)r.live_objects, (unsigned)(r.live_bytes >> 10), (unsigned)r.conservative, (unsigned)r.threads_stopped,
        (double)r.stop_ns / 1e6, (double)r.mark_ns / 1e6);
    CHECK(r.live_objects > 0 && r.live_objects < r.objects);
    CHECK(r.threads_stopped >= 1);
    CHECK(mg_dvm_gc_marked(h.object));
    CHECK(mg_dvm_gc_marked(global));
    CHECK(mg_dvm_gc_marked(kept) && mg_dvm_gc_marked(inner));
    mg_dvm_heap_lock();
    CHECK(mg_dvm_heap_find(interior) && mg_dvm_heap_is_marked(mg_dvm_heap_find(interior)));
    mg_dvm_heap_unlock();
    /* The garbage is not reachable. (A word that happens to look like one of them could keep it: nearly all, not all.) */
    for (i = 0; i < 100; i++) unmarked += !mg_dvm_gc_marked((mg_jobj *)garbage[i]);
    say("  %d of the 100 arrays nothing holds were found unreachable", unmarked);
    CHECK(unmarked >= 95);
    mg_dvm_gc_set_min_budget(1u << 20);
    free(garbage);
    mg_atomic_xchg(&h.stage, 2);
    if (t) mg_thread_join(t);
}

/*
 * A thread in wait() is held there by a collection's stop, not stopped (mg_dvm_thread.parked, as ART leaves a suspended
 * thread alone): what only its C locals and registers hold is found all the same, through what it kept as it parked, and
 * it is woken by its notify as before, after the stop. Spotify's 215 threads, most of them idle in wait(), were each
 * stopped by Windows at both stops of every collection: 21 to 46 ms of each pause (0.1.0.886, HP Elite x3).
 */
typedef struct parked_probe {
    mg_dvm_thread *volatile self;
    mg_jobj *volatile waited_on, *volatile other;
    volatile i32 stage;                /* 1 it is about to wait, 2 its wait is over and both still read as made */
    volatile i32 woke_fine;
} parked_probe;

static MG_NOINLINE void wait_parked(parked_probe *p)
{
    mg_jobj *volatile waited = mg_dvm_new_array("[I", 5);
    mg_jobj *volatile other = mg_dvm_new_string("held by a parked thread's local");
    ((i32 *)waited->u.arr.data)[3] = 1234;
    p->waited_on = waited;
    mg_dvm_monitor_enter(waited);
    mg_atomic_xchg(&p->stage, 1);
    mg_dvm_monitor_wait(waited, 20000);
    mg_dvm_monitor_exit(waited);
    p->woke_fine = ((i32 *)waited->u.arr.data)[3] == 1234 && !strcmp(mg_dvm_string_utf8(other), "held by a parked thread's local");
    p->other = other;
    mg_atomic_xchg(&p->stage, 2);
}

static MG_HOSTCB void parked_main(void *arg)
{
    parked_probe *p = (parked_probe *)arg;
    p->self = mg_dvm_self();
    wait_parked(p);
}

static void test_gc_parked_held(void)
{
    static parked_probe p;
    mg_dvm_gc_result r;
    mg_thread *t;
    u64 until;
    int i;
    say("the collector: a thread in wait() is held there by the stop, not stopped, and what its locals hold is kept");
    memset((void *)&p, 0, sizeof(p));
    t = mg_thread_start(parked_main, (void *)&p, (size_t)256 << 10, "gc-parked");
    CHECK(t != NULL);
    if (!t) return;
    until = mg_time_monotonic_ns() + 10000000000ull;
    while ((p.stage != 1 || !p.self || p.self->parked != 1) && mg_time_monotonic_ns() < until) mg_sleep_ns(1000000ull);
    CHECK(p.self && p.self->parked == 1);
    /* Garbage between, so that the collections free something; the waiter's two objects are held only by it. */
    for (i = 0; i < 500; i++) mg_dvm_new_array("[B", 64);
    CHECK(mg_dvm_gc("a thread parked", &r));
    say("  %u threads stopped, %u of them held where they wait; %.1f ms to stop", (unsigned)r.threads_stopped, (unsigned)r.threads_held,
        (double)r.stop_ns / 1e6);
    CHECK(r.threads_held >= 1);
    CHECK(p.self && p.self->parked == 1 && p.stage == 1);
    CHECK(mg_dvm_gc_census(&r));
    CHECK(mg_dvm_gc_marked(p.waited_on));
    CHECK(r.threads_held >= 1);
    /* Woken by its notify, after the stops: its objects read as made. */
    mg_dvm_monitor_enter(p.waited_on);
    mg_dvm_monitor_notify(p.waited_on, true);
    mg_dvm_monitor_exit(p.waited_on);
    until = mg_time_monotonic_ns() + 10000000000ull;
    while (p.stage != 2 && mg_time_monotonic_ns() < until) mg_sleep_ns(1000000ull);
    CHECK(p.stage == 2 && p.woke_fine);
    CHECK(p.self && p.self->parked == 0);
    mg_thread_join(t);
}

/*
 * A collection: what nothing holds is freed, what something holds is not -- a string only a C local holds, one a registered
 * root holds -- and both read as they were. (The tests run with the collector's poison on: freed memory is filled with 0xDB
 * and never used again, so an object freed too early would read as that.)
 */
static mg_jobj *g_rooted;
static mg_jobj *g_many_rooted[150];

static void test_gc_collect(void)
{
    mg_dvm_gc_result r;
    mg_jobj *volatile kept = mg_dvm_new_string("kept on the stack");
    int i, unmarked;
    say("the collector: a collection frees what nothing holds");
    g_rooted = mg_dvm_new_string("kept by a root");
    mg_dvm_add_root(&g_rooted);
    /* (No collection of the tests' own budget among these: the one below is to find them all.) */
    mg_dvm_gc_set_min_budget(64u << 20);
    for (i = 0; i < 2000; i++) mg_dvm_new_array("[B", 100);
    CHECK(mg_dvm_gc("test", &r));
    mg_dvm_gc_set_min_budget(1u << 20);
    say("  freed %u objects (%u KB), %u live (%u KB), %u found first through a conservative root; %.1f ms in all",
        (unsigned)r.freed_objects, (unsigned)(r.freed_bytes >> 10), (unsigned)r.live_objects, (unsigned)(r.live_bytes >> 10), (unsigned)r.conservative,
        (double)(r.stop_ns + r.mark_ns + r.sweep_ns) / 1e6);
    CHECK(r.freed_objects >= 1900);
    CHECK(!strcmp(mg_dvm_string_utf8(kept), "kept on the stack"));
    CHECK(!strcmp(mg_dvm_string_utf8(g_rooted), "kept by a root"));
    /* As many C roots as a Java app's GL threads, its window's layers and native code's windows take together, each held. */
    for (i = 0; i < (int)MG_COUNT(g_many_rooted); i++) {
        g_many_rooted[i] = mg_dvm_new_array("[B", 16);
        mg_dvm_add_root(&g_many_rooted[i]);
    }
    CHECK(mg_dvm_gc_census(&r));
    for (i = 0, unmarked = 0; i < (int)MG_COUNT(g_many_rooted); i++) unmarked += !mg_dvm_gc_marked(g_many_rooted[i]);
    CHECK(unmarked == 0);
    /* Nothing more to free a moment later, and what is held is still there. */
    CHECK(mg_dvm_gc("test again", &r));
    CHECK(r.freed_objects < 100);
    CHECK(!strcmp(mg_dvm_string_utf8(kept), "kept on the stack"));
}

/*
 * The mark shared among threads (mg_dvm_gc.c, "marking in parallel"): a graph of some 160,000 objects -- 400 arrays of 300
 * arrays of ints, and a chain 20,000 long of two-element arrays, each with an int[] of its place -- held by one root, made
 * among garbage, and collected three times. Every int still reads as it was written (the tests' poison would show an object
 * freed too early), and the chain is whole.
 */
static mg_jobj *g_graph;

static u32 graph_damage(void)
{
    u32 bad = 0, i, k, n;
    mg_jobj *node;
    for (i = 0; i < 400; i++) {
        mg_jobj *row = g_graph->u.oarr.v[i];
        for (k = 0; k < 300; k++) {
            const i32 *v = (const i32 *)row->u.oarr.v[k]->u.arr.data;
            bad += v[0] != (i32)i || v[1] != (i32)k || v[2] != (i32)(i * k);
        }
    }
    for (node = g_graph->u.oarr.v[400], n = 0; node && n <= 20000; node = node->u.oarr.v[0], n++)
        bad += ((const i32 *)node->u.oarr.v[1]->u.arr.data)[0] != (i32)n;
    return bad + (n != 20000);
}

static void test_gc_parallel(void)
{
    mg_dvm_gc_result r;
    mg_jobj *volatile chain = NULL;
    u32 i, k, round;
    say("the collector: the mark shared among threads, over a graph of 160,000 objects");
    g_graph = mg_dvm_new_array("[Ljava/lang/Object;", 401);
    mg_dvm_add_root(&g_graph);
    for (i = 0; i < 400; i++) {
        mg_jobj *row = mg_dvm_new_array("[Ljava/lang/Object;", 300);
        g_graph->u.oarr.v[i] = row;
        for (k = 0; k < 300; k++) {
            mg_jobj *v = mg_dvm_new_array("[I", 3);
            ((i32 *)v->u.arr.data)[0] = (i32)i;
            ((i32 *)v->u.arr.data)[1] = (i32)k;
            ((i32 *)v->u.arr.data)[2] = (i32)(i * k);
            row->u.oarr.v[k] = v;
            if (!(k & 7)) mg_dvm_new_array("[B", 24);           /* garbage among them */
        }
    }
    for (i = 20000; i-- > 0;) {
        mg_jobj *node = mg_dvm_new_array("[Ljava/lang/Object;", 2), *place;
        node->u.oarr.v[0] = chain;
        chain = node;
        place = mg_dvm_new_array("[I", 1);
        ((i32 *)place->u.arr.data)[0] = (i32)i;
        node->u.oarr.v[1] = place;
    }
    g_graph->u.oarr.v[400] = chain;
    chain = NULL;
    for (round = 0; round < 3; round++) {
        CHECK(mg_dvm_gc("the parallel test", &r));
        CHECK_INT((i32)graph_damage(), 0);
    }
    say("  marked by %u threads: %u live objects in %.1f ms (the exact roots %.1f, the stacks %.1f); swept by %u in %.1f ms", (unsigned)r.markers,
        (unsigned)r.live_objects, (double)r.mark_ns / 1e6, (double)r.roots_ns / 1e6, (double)r.stacks_ns / 1e6, (unsigned)r.sweepers,
        (double)r.sweep_ns / 1e6);
    CHECK(r.live_objects >= 160000);
    g_graph = NULL;
}

/*
 * Marking alongside the app (mg_dvm_gc.c): collections asked for by allocation while three threads move arrays about a
 * graph that one root holds -- swapping two of its rows' elements, putting a new array where one was -- and make garbage.
 * Every array still held reads as it was written at the end (the tests' poison would show one freed while held). No page is
 * watched here, and the second stop looks at every marked object again: what this checks is that nothing a thread moved
 * while the collector marked is lost, and that the collections did run alongside, not that the host's watch sees writes.
 */
#define ALONG_ROWS 64
#define ALONG_COLS 64
static mg_jobj *g_along;
static volatile i32 g_along_stop, g_along_done;

static mg_jobj *along_new(u32 tag)
{
    mg_jobj *v = mg_dvm_new_array("[I", 4);
    i32 *d = (i32 *)v->u.arr.data;
    d[0] = (i32)tag;
    d[1] = (i32)~tag;
    d[2] = (i32)(tag * 7u);
    d[3] = 0x5A5A5A5A;
    return v;
}

static u32 along_damage(void)
{
    u32 bad = 0, i, k;
    for (i = 0; i < ALONG_ROWS; i++) {
        mg_jobj *row = g_along->u.oarr.v[i];
        for (k = 0; k < ALONG_COLS; k++) {
            mg_jobj *v = row->u.oarr.v[k];
            const i32 *d;
            if (!v || v->kind != MG_J_PRIM_ARRAY || v->u.arr.len != 4) {
                bad++;
                continue;
            }
            d = (const i32 *)v->u.arr.data;
            bad += d[1] != (i32)~(u32)d[0] || d[2] != (i32)((u32)d[0] * 7u) || d[3] != 0x5A5A5A5A;
        }
    }
    return bad;
}

static MG_HOSTCB void along_main(void *p)
{
    u32 seed = (u32)(mg_addr)p * 2654435761u + 1u, n = 0;
    mg_dvm_self();
    while (!g_along_stop) {
        u32 ra, ca, rb, cb;
        mg_jobj *rowa, *rowb, *va, *vb;
        seed = seed * 1103515245u + 12345u;
        ra = (seed >> 4) % ALONG_ROWS;
        ca = (seed >> 12) % ALONG_COLS;
        seed = seed * 1103515245u + 12345u;
        rb = (seed >> 4) % ALONG_ROWS;
        cb = (seed >> 12) % ALONG_COLS;
        rowa = g_along->u.oarr.v[ra];
        rowb = g_along->u.oarr.v[rb];
        /* Read from one, the other let go of, then written into the first: an array held a moment by this thread alone. */
        va = rowa->u.oarr.v[ca];
        rowa->u.oarr.v[ca] = NULL;
        vb = rowb->u.oarr.v[cb];
        rowb->u.oarr.v[cb] = NULL;
        mg_dvm_new_array("[B", 200);                      /* garbage, and a collection asked for now and then */
        rowb->u.oarr.v[cb] = va ? va : along_new(n);
        rowa->u.oarr.v[ca] = vb ? vb : along_new(n);
        if (!(++n & 7)) rowa->u.oarr.v[ca] = along_new(n);
    }
    mg_atomic_add(&g_along_done, 1);
}

static void test_gc_alongside(void)
{
    u64 before = 0, after = 0, pause = 0;
    u32 i, k;
    int t;
    say("the collector: marking alongside threads that move objects about");
    g_along = mg_dvm_new_array("[Ljava/lang/Object;", ALONG_ROWS);
    mg_dvm_add_root(&g_along);
    for (i = 0; i < ALONG_ROWS; i++) {
        mg_jobj *row = mg_dvm_new_array("[Ljava/lang/Object;", ALONG_COLS);
        g_along->u.oarr.v[i] = row;
        for (k = 0; k < ALONG_COLS; k++) row->u.oarr.v[k] = along_new(i * ALONG_COLS + k);
    }
    mg_dvm_gc_totals(&before, &pause);
    mg_dvm_gc_set_alongside(true);
    g_along_stop = g_along_done = 0;
    for (t = 0; t < 3; t++) {
        mg_thread *th = mg_thread_start(along_main, (void *)(mg_addr)(t + 1), (size_t)256 << 10, "along");
        CHECK(th != NULL);
        if (th) mg_thread_detach(th);
        else mg_atomic_add(&g_along_done, 1);
    }
    for (i = 0; i < 3000; i++) mg_dvm_new_array("[B", 2000);
    mg_sleep_ns(300000000ull);
    g_along_stop = 1;
    while (g_along_done < 3) mg_thread_yield();
    mg_dvm_gc_alongside_wait();
    mg_dvm_gc_totals(&after, &pause);
    say("  %u collections alongside while the threads moved arrays", (unsigned)(after - before));
#if defined(__QNXNTO__)
    /* (QNX's write watch is page protection: each page the threads write after a watch is started again faults once,
       about 55 us on the Leap (probe/watchbench.c), where Windows' costs nothing -- fewer collections in the time.) */
    CHECK(after >= before + 1);
#else
    CHECK(after >= before + 3);
#endif
    CHECK_INT((i32)along_damage(), 0);
    mg_dvm_gc_set_alongside(false);
    g_along = NULL;
}

/*
 * Short of addresses (under 128 MB of the process's free), collections due to allocation still mark alongside the app, an
 * allocating thread waiting for each as ART's waits at the heap's limit: they stopped every thread while they marked, and
 * Subway Surfers' game threads, which allocated nothing, stood still 170 to 280 ms every second (0.1.0.887).
 */
static u64 g_short_addresses;
static u64 short_addresses(void) { return g_short_addresses; }

static void test_gc_alongside_short_of_addresses(void)
{
    u64 before, after, n0 = 0, n1 = 0, pause = 0;
    u32 i;
    say("the collector: short of addresses, marking alongside the app all the same");
    g_short_addresses = 100ull << 20;
    mg_dvm_gc_set_address_probe(short_addresses);
    mg_dvm_gc_set_alongside(true);
    before = mg_dvm_gc_alongside_count();
    mg_dvm_gc_totals(&n0, &pause);
    for (i = 0; i < 3000; i++) mg_dvm_new_array("[B", 2000);
    mg_dvm_gc_alongside_wait();
    after = mg_dvm_gc_alongside_count();
    mg_dvm_gc_totals(&n1, &pause);
    say("  %u collections, %u of them alongside, with 100 MB of addresses free", (unsigned)(n1 - n0), (unsigned)(after - before));
    CHECK(after >= before + 2);
    mg_dvm_gc_set_alongside(false);
    mg_dvm_gc_set_address_probe(NULL);
}

/*
 * A stop and the locks its stopped threads hold (mg_dvm_gc.c, "marking in parallel" and "the stop's watch"). Messenger's
 * first collection never ended on a Lumia 950 (0.1.0.696): its threads were stopped, one of them inside Windows where a
 * lock of the process's is held, while the collector's helper threads, made an instant before, had yet to start running
 * -- which takes that lock -- and the stop waited for every helper. Windows' locks are not to be had here; the lock is the
 * tests' own, and a thread of the runtime's holds it while it is stopped:
 *  - the helpers ask for it as they wake for a round: the collection is complete without them, on the one thread, and
 *    they mark again once they have had it;
 *  - the collecting thread asks for it inside a stop -- one that stops the app throughout, then each of the two of a
 *    collection alongside the app, threads moving arrays about meanwhile: the holder would give it as soon as it saw it
 *    asked for, and it does not run. The watch gives the stop up, the threads go on, the collection says that it did not
 *    happen, nothing is freed or lost, and the next collection frees what there is to free;
 *  - a thread puts objects on the list of those with fields by name and takes them off it (mg_dvm_gc_has_fields, under
 *    the list's lock) while collections run alongside: the list's lock is the collection's from before each stop, where
 *    the second stop asked for it with that thread stopped inside. No stop is given up.
 */
#define WIDE_ROWS 256
#define WIDE_COLS 256
static mg_jobj *g_wide;
static mg_lock g_held_lock = MG_LOCK_INIT;
static volatile i32 g_held_stage;      /* 1 the thread holds the lock, 2 it is to let go, 3 it has */
static volatile i32 g_helpers_kept, g_stop_blocks, g_stop_armed, g_stop_asked;
static volatile i32 g_fields_stop, g_fields_done, g_fields_turns;

static MG_HOSTCB void lock_holder_main(void *p)
{
    mg_dvm_self();
    mg_lock_acquire(&g_held_lock);
    mg_atomic_xchg(&g_held_stage, 1);
    /* (`p`: it gives the lock as soon as it sees the collecting thread ask for it, which is when it runs again.) */
    while (g_held_stage == 1 && !(p && g_stop_asked)) mg_thread_yield();
    mg_lock_release(&g_held_lock);
    mg_atomic_xchg(&g_held_stage, 3);
}

/* Whether the lock's holder comes to `stage` within ten seconds. */
static bool held_comes_to(i32 stage)
{
    const u64 until = mg_time_monotonic_ns() + 10000000000ull;
    while (g_held_stage != stage && mg_time_monotonic_ns() < until) mg_sleep_ns(1000000ull);
    return g_held_stage == stage;
}

static bool holder_started(bool gives_when_asked)
{
    mg_thread *th;
    mg_atomic_xchg(&g_held_stage, 0);
    th = mg_thread_start(lock_holder_main, (void *)(mg_addr)(gives_when_asked ? 1 : 0), (size_t)256 << 10, "holder");
    if (!th) return false;
    mg_thread_detach(th);
    return held_comes_to(1);
}

/* A helper of the collector's, woken for a round. */
static void helper_asks_for_lock(void)
{
    mg_atomic_add(&g_helpers_kept, 1);
    mg_lock_acquire(&g_held_lock);
    mg_lock_release(&g_held_lock);
}

/* The collecting thread, the threads stopped: at the stop told (0 one that stops the app throughout, 1 and 2 those alongside), once. */
static void stop_asks_for_lock(int stop)
{
    if (stop != g_stop_blocks || !mg_atomic_xchg(&g_stop_armed, 0)) return;
    mg_atomic_xchg(&g_stop_asked, 1);
    mg_lock_acquire(&g_held_lock);
    mg_lock_release(&g_held_lock);
}

static MG_HOSTCB void fields_main(void *p)
{
    u32 n = 0;
    (void)p;
    mg_dvm_self();
    while (!g_fields_stop) {
        mg_jobj *o = g_along->u.oarr.v[0]->u.oarr.v[n++ % ALONG_COLS];
        mg_dvm_gc_has_fields(o);
        mg_dvm_gc_fields_gone(o);
        mg_atomic_add(&g_fields_turns, 1);
    }
    mg_atomic_xchg(&g_fields_done, 1);
}

static void test_gc_stops_and_locks(void)
{
    mg_dvm_gc_result r;
    u64 before = 0, after = 0, pause = 0, until;
    u32 i, k, given_up, most = 0;
    i32 kept;
    int stop, t;
    mg_thread *th;
    say("the collector: a stop and the locks its stopped threads hold");
    mg_dvm_gc_alongside_wait();
    mg_dvm_gc_set_min_budget(64u << 20);
    g_along = mg_dvm_new_array("[Ljava/lang/Object;", ALONG_ROWS);
    mg_dvm_add_root(&g_along);
    for (i = 0; i < ALONG_ROWS; i++) {
        mg_jobj *row = mg_dvm_new_array("[Ljava/lang/Object;", ALONG_COLS);
        g_along->u.oarr.v[i] = row;
        for (k = 0; k < ALONG_COLS; k++) row->u.oarr.v[k] = along_new(i * ALONG_COLS + k);
    }
    /* (Enough to mark for the helpers to come to it: a round is theirs to join, and a short one is over before they wake.) */
    g_wide = mg_dvm_new_array("[Ljava/lang/Object;", WIDE_ROWS);
    mg_dvm_add_root(&g_wide);
    for (i = 0; i < WIDE_ROWS; i++) {
        mg_jobj *row = mg_dvm_new_array("[Ljava/lang/Object;", WIDE_COLS);
        g_wide->u.oarr.v[i] = row;
        for (k = 0; k < WIDE_COLS; k++) row->u.oarr.v[k] = mg_dvm_new_array("[I", 1);
    }
    CHECK(mg_dvm_gc("before the stops' tests", &r));
    given_up = mg_dvm_gc_stops_given_up();

    /* The helpers, kept by a lock that a stopped thread holds. */
    g_helpers_kept = 0;
    CHECK(holder_started(false));
    mg_dvm_gc_set_helper_wakes(helper_asks_for_lock);
    for (i = 0; i < 2000; i++) mg_dvm_new_array("[B", 100);
    CHECK(mg_dvm_gc("the helpers kept by a lock", &r));
    CHECK(r.freed_objects >= 1900);
    CHECK_INT((i32)r.markers, 1);
    CHECK(r.live_objects >= (u32)(WIDE_ROWS * WIDE_COLS));
    CHECK_INT((i32)along_damage(), 0);
    kept = g_helpers_kept;
    mg_dvm_gc_set_helper_wakes(NULL);
    mg_atomic_xchg(&g_held_stage, 2);
    CHECK(held_comes_to(3));
    for (i = 0; i < 10 && most < 2; i++) {
        mg_sleep_ns(20000000ull);
        CHECK(mg_dvm_gc("the helpers back", &r));
        if (r.markers > most) most = r.markers;
    }
    say("  %d helpers kept by a lock that a stopped thread held: marked on the one thread; the lock theirs, by %u threads", (int)kept, (unsigned)most);
    CHECK(!kept || most >= 2);
    CHECK_INT((i32)(mg_dvm_gc_stops_given_up() - given_up), 0);

    /* The collecting thread, kept by one inside a stop: the watch lets the threads go after two looks (half a second). */
    mg_dvm_gc_set_in_stop(stop_asks_for_lock);
    for (stop = 0; stop <= 2; stop++) {
        given_up = mg_dvm_gc_stops_given_up();
        mg_atomic_xchg(&g_stop_asked, 0);
        mg_atomic_xchg(&g_stop_blocks, stop);
        CHECK(holder_started(true));
        mg_dvm_gc_set_stop_watch(2);
        for (i = 0; i < 2000; i++) mg_dvm_new_array("[B", 100);
        if (!stop) {
            mg_atomic_xchg(&g_stop_armed, 1);
            CHECK(!mg_dvm_gc("a lock asked for in the stop", &r));
            CHECK(strstr(r.not_collected, "they were let go") != NULL);
            CHECK(strstr(r.not_collected, "the tests' call") != NULL);
            CHECK_INT((i32)r.freed_objects, 0);
        } else {
            g_along_stop = g_along_done = 0;
            for (t = 0; t < 2; t++) {
                th = mg_thread_start(along_main, (void *)(mg_addr)(t + 1), (size_t)256 << 10, "along");
                CHECK(th != NULL);
                if (th) mg_thread_detach(th);
                else mg_atomic_add(&g_along_done, 1);
            }
            mg_dvm_gc_totals(&before, &pause);
            mg_dvm_gc_set_alongside(true);
            mg_dvm_gc_set_min_budget(1u << 20);
            mg_atomic_xchg(&g_stop_armed, 1);
            until = mg_time_monotonic_ns() + 30000000000ull;
            for (i = 0; i < 40000 && mg_dvm_gc_stops_given_up() == given_up && mg_time_monotonic_ns() < until; i++) mg_dvm_new_array("[B", 2000);
            g_along_stop = 1;
            while (g_along_done < 2) mg_thread_yield();
            mg_dvm_gc_alongside_wait();
            mg_dvm_gc_set_alongside(false);
            mg_dvm_gc_set_min_budget(64u << 20);
            mg_dvm_gc_alongside_wait();
            mg_dvm_gc_totals(&after, &pause);
            say("  a collection alongside given up at its stop %d (%u collections were complete meanwhile)", stop, (unsigned)(after - before));
            for (i = 0; i < 2000; i++) mg_dvm_new_array("[B", 100);
        }
        mg_dvm_gc_set_stop_watch(0);
        CHECK_INT((i32)(mg_dvm_gc_stops_given_up() - given_up), 1);
        CHECK_INT(g_stop_asked, 1);
        CHECK(held_comes_to(3));
        CHECK_INT((i32)along_damage(), 0);
        CHECK(mg_dvm_gc("after a stop given up", &r));
        CHECK(r.freed_objects >= 1900);
        CHECK(r.live_objects >= (u32)(WIDE_ROWS * WIDE_COLS));
        CHECK_INT((i32)along_damage(), 0);
    }
    mg_dvm_gc_set_in_stop(NULL);

    /* The list of the objects with fields by name, changed by a thread while collections run alongside. */
    given_up = mg_dvm_gc_stops_given_up();
    for (k = 0; k < ALONG_COLS; k++) mg_dvm_gc_has_fields(g_along->u.oarr.v[1]->u.oarr.v[k]);
    g_fields_stop = g_fields_done = g_fields_turns = 0;
    th = mg_thread_start(fields_main, NULL, (size_t)256 << 10, "fields");
    CHECK(th != NULL);
    if (th) mg_thread_detach(th);
    else g_fields_done = 1;
    mg_dvm_gc_totals(&before, &pause);
    mg_dvm_gc_set_alongside(true);
    mg_dvm_gc_set_min_budget(1u << 20);
    for (i = 0; i < 3000; i++) mg_dvm_new_array("[B", 2000);
    /* (At least three of them while the thread works: more made until they have come, for twenty seconds at the most -- in
       the emulator, beside the other tests, two had come by the time the first 6 MB were made.) */
    until = mg_time_monotonic_ns() + 20000000000ull;
    for (;;) {
        mg_dvm_gc_totals(&after, &pause);
        if (after >= before + 3 || mg_time_monotonic_ns() >= until) break;
        for (i = 0; i < 300; i++) mg_dvm_new_array("[B", 2000);
        mg_sleep_ns(20000000ull);
    }
    mg_sleep_ns(300000000ull);
    g_fields_stop = 1;
    while (!g_fields_done) mg_thread_yield();
    mg_dvm_gc_alongside_wait();
    mg_dvm_gc_set_alongside(false);
    mg_dvm_gc_set_min_budget(64u << 20);
    mg_dvm_gc_alongside_wait();
    mg_dvm_gc_totals(&after, &pause);
    for (k = 0; k < ALONG_COLS; k++) mg_dvm_gc_fields_gone(g_along->u.oarr.v[1]->u.oarr.v[k]);
    say("  %u collections alongside while a thread changed the list of the objects with fields by name %d times", (unsigned)(after - before),
        (int)g_fields_turns);
    CHECK(after >= before + 3);
    CHECK_INT((i32)(mg_dvm_gc_stops_given_up() - given_up), 0);
    CHECK_INT((i32)along_damage(), 0);
    g_along = NULL;
    g_wide = NULL;
}

/*
 * Blocks a collection leaves empty go back to the host past the first 8 MB of them (mg_dvm_heap.c): 40 MB of small arrays
 * made and let go, then collected without the tests' poison (which keeps every freed cell from use), leave the heap's
 * memory at most 20 MB above where it was; and what is made after is made in blocks committed again, as zero memory.
 */
static void test_gc_gives_back(void)
{
    mg_dvm_gc_result r;
    mg_dvm_heap_info before, made, after;
    mg_jobj *volatile late;
    int i;
    say("the collector: empty blocks past a few go back to the host");
    mg_dvm_gc_set_poison(false);
    mg_dvm_gc_set_min_budget(64u << 20);
    CHECK(mg_dvm_gc("test before", &r));
    mg_dvm_heap_stats(&before);
    for (i = 0; i < 40 * 1024; i++) mg_dvm_new_array("[B", 1000);
    mg_dvm_heap_stats(&made);
    CHECK(mg_dvm_gc("test after", &r));
    mg_dvm_heap_stats(&after);
    say("  the blocks' memory: %u MB before, %u MB with 40 MB made, %u MB once collected", (unsigned)(before.reserved >> 20), (unsigned)(made.reserved >> 20),
        (unsigned)(after.reserved >> 20));
    CHECK(made.reserved >= before.reserved + (36u << 20));
    CHECK(after.reserved <= before.reserved + (20u << 20));
    for (i = 0; i < 20 * 1024; i++) mg_dvm_new_array("[B", 1000);
    late = mg_dvm_new_array("[B", 1000);
    CHECK(late && mg_dvm_array_length(late) == 1000);
    /* And what the large objects are, by class, once they take more than 32 MB: 36 arrays of 1 MB held come first. */
    {
        static mg_jobj *held[36];
        static bool rooted;
        char report[600];
        bool said;
        for (i = 0; i < (int)MG_COUNT(held); i++) {
            held[i] = mg_dvm_new_array("[B", 1 << 20);
            if (!rooted) mg_dvm_add_root(&held[i]);
        }
        rooted = true;
        mg_dvm_heap_lock();
        said = mg_dvm_heap_large_report(report, sizeof(report), 6);
        mg_dvm_heap_unlock();
        say("  the large objects by class: %s", said ? report : "(not said)");
        CHECK(said && !strncmp(report, "[B ", 3) && atof(report + 3) >= 36.0);
        /* (The roots stay, holding nothing.) */
        for (i = 0; i < (int)MG_COUNT(held); i++) held[i] = NULL;
    }
    mg_dvm_gc_set_min_budget(1u << 20);
    mg_dvm_gc_set_poison(true);
}

/*
 * The heap's new arenas go into the smallest free stretch that holds them, the largest left out (mg_dvm_heap.c,
 * arena_fitted; mg_mem_alloc_fit), counted as such, and given back as any: in a window of addresses with free stretches of
 * 1 MB and 64 KB, 2 MB and 32 MB between reserved megabytes, the first three new arenas are the three megabytes of the two
 * smaller ones, and none is in the largest. Where the host does not walk its space (POSIX) none is so.
 */
static mg_jobj *g_fit_held;

static void test_gc_arenas_fit(void)
{
#if MG_HOST_WINDOWS
    const size_t mb = (size_t)1 << 20, span = 4 * mb + (mb + 65536) + 2 * mb + 32 * mb;
    u8 *base, *walls[4];
    const size_t at[4] = { 0, mb + (mb + 65536), 2 * mb + (mb + 65536) + 2 * mb, 3 * mb + (mb + 65536) + 2 * mb + 32 * mb };
    mg_dvm_heap_info before, made, after;
    mg_dvm_gc_result r;
    bool placed = true, in_first, in_second, in_largest = false;
    u32 i, k, empty, still;
    say("the heap: new arenas go into the smallest free stretch, the largest left out");
    mg_dvm_gc_set_poison(false);
    /* The spare blocks there are now taken first: none kept past the collection, so that what is made next wants new arenas. */
    CHECK(mg_dvm_gc("arenas fit, before", &r));
    mg_dvm_heap_lock();
    mg_dvm_heap_trim(0);
    mg_dvm_heap_unlock();
    base = (u8 *)mg_mem_reserve(span);
    if (!base) return;
    mg_mem_release(base, span);
    for (i = 0; i < 4; i++) {
        walls[i] = (u8 *)mg_mem_reserve_at(base + at[i], mb);
        placed = placed && walls[i] == base + at[i];
    }
    if (placed) {
        mg_dvm_heap_stats(&before);
        mg_mem_fit_window(base, base + span);
        mg_dvm_gc_set_min_budget(256u << 20);
        g_fit_held = mg_dvm_new_array("[Ljava/lang/Object;", 32768);
        mg_dvm_add_root(&g_fit_held);
        /* Small arrays held until three arenas more are made (some 48 MB at most, past the spare blocks kept committed). */
        for (k = 0; g_fit_held && k < 32768; k++) {
            g_fit_held->u.oarr.v[k] = mg_dvm_new_array("[B", 1500);
            if ((k & 255) == 0) {
                mg_dvm_heap_stats(&made);
                if (made.arenas >= before.arenas + 3) break;
            }
        }
        mg_dvm_heap_stats(&made);
        mg_mem_fit_window(NULL, NULL);
        in_first = mg_dvm_heap_arena_at(base + mb);
        in_second = mg_dvm_heap_arena_at(base + at[1] + mb) && mg_dvm_heap_arena_at(base + at[1] + 2 * mb);
        for (i = 0; i < 32; i++) in_largest = in_largest || mg_dvm_heap_arena_at(base + at[2] + mb + (size_t)i * mb);
        say("  %u arenas more for %u arrays, %u of them in the smaller free stretches; the stretch of 1 MB %s, of 2 MB %s, the largest %s",
            (unsigned)(made.arenas - before.arenas), (unsigned)k, (unsigned)(made.fitted - before.fitted), in_first ? "taken" : "free",
            in_second ? "taken" : "not whole", in_largest ? "taken" : "free");
        CHECK(made.arenas >= before.arenas + 3);
        CHECK(made.fitted >= before.fitted + 3);
        CHECK(in_first && in_second && !in_largest);
        /* Let go and collected: the arenas left empty go back, those of the smaller stretches no longer counted. */
        g_fit_held = NULL;
        CHECK(mg_dvm_gc("arenas fit, after", &r));
        mg_dvm_heap_lock();
        empty = mg_dvm_heap_trim(0);
        mg_dvm_heap_unlock();
        mg_dvm_heap_stats(&after);
        /* (The highest go first, wherever the window is: those of the stretches still there are what the count says.) */
        still = (u32)mg_dvm_heap_arena_at(base + mb) + (u32)mg_dvm_heap_arena_at(base + at[1] + mb) + (u32)mg_dvm_heap_arena_at(base + at[1] + 2 * mb);
        say("  once let go: %u arenas (%u in the smaller stretches, %u of them in the window's), %u given back at the trim", (unsigned)after.arenas,
            (unsigned)after.fitted, (unsigned)still, (unsigned)empty);
        CHECK_INT(after.fitted, before.fitted + still);
        mg_dvm_gc_set_min_budget(1u << 20);
    } else {
        say("  (the range was taken meanwhile: not tried)");
    }
    for (i = 0; i < 4; i++)
        if (walls[i]) mg_mem_release(walls[i], mb);
    mg_dvm_gc_set_poison(true);
#else
    say("the heap: new arenas where the host puts them (it does not walk its space)");
    CHECK(mg_mem_alloc_fit((size_t)1 << 20, true) == NULL);
#endif
}

/*
 * The runtime's tables in chunks of its own on a 32-bit host (mg_dvm_dex.c): a class linked has its methods, its vtable
 * and its DEX file's caches there, side by side with no heap's header between; what is given back of them stays the
 * chunk's, and what is given back of the heap's is freed; a pool of class names is never laid there. On a 64-bit host
 * there are none and all of it is the heap's.
 */
static void test_gc_meta_chunks(void)
{
    mg_dvm_class *c = mg_dvm_find_class("java/lang/String");
    const bool chunks = sizeof(void *) == 4;
    mg_dvm_stats s;
    void *a, *b, *pool, *big;
    mg_dvm_get_stats(&s);
    say("the runtime's tables: %u chunks of 1 MB of its own (%u in the smaller free stretches) for %u MB of them", (unsigned)s.meta_chunks,
        (unsigned)s.meta_chunks_fitted, (unsigned)(s.meta_bytes >> 20));
    CHECK(c != NULL);
    if (!c) return;
    CHECK(chunks ? s.meta_chunks > 0 : s.meta_chunks == 0);
    CHECK(mg_dvm_meta_chunk_at(c) == chunks);
    CHECK(!c->virt || mg_dvm_meta_chunk_at(c->virt) == chunks);
    CHECK(!c->dex || !c->dex->mcache || mg_dvm_meta_chunk_at((const void *)c->dex->mcache) == chunks);
    /* Small ones there, zero, on 16 bytes; given back, left as they are. */
    a = mg_dvm_meta_alloc(9);
    b = mg_dvm_meta_alloc(40000);
    CHECK(a && b && ((const u8 *)a)[0] == 0 && ((const u8 *)a)[8] == 0 && ((const u8 *)b)[39999] == 0);
    CHECK(mg_dvm_meta_chunk_at(a) == chunks && mg_dvm_meta_chunk_at(b) == chunks);
    CHECK(((mg_addr)a & 15) == 0 && ((mg_addr)b & 15) == 0);
    pool = mg_dvm_meta_alloc_kind(100, DVM_META_POOL);
    big = mg_dvm_meta_alloc((size_t)600 << 10);
    CHECK(pool && !mg_dvm_meta_chunk_at(pool));
    CHECK(big && !mg_dvm_meta_chunk_at(big));
    mg_dvm_meta_free_kind(a, 9, DVM_META_OTHER);
    mg_dvm_meta_free_kind(b, 40000, DVM_META_OTHER);
    mg_dvm_meta_free_kind(pool, 100, DVM_META_POOL);
    mg_dvm_meta_free_kind(big, (size_t)600 << 10, DVM_META_OTHER);
    mg_dvm_meta_release(NULL);
}

/*
 * A DEX file's caches in pages (mg_dvm_internal.h, "in pages"): a page is made when the first of its slots is filled, and
 * what was resolved is found there; the pages made are a small part of what tables of every slot would be.
 */
static void test_dex_caches_paged(void)
{
    mg_dvm_class *c = mg_dvm_find_class("java/lang/String");
    mg_dvm_dex *d = c ? c->dex : NULL, *o;
    u64 whole = 0, made = mg_dvm_dex_cache_bytes();
    u32 i, tried = 0, candidates = 0;
    for (i = 0; (o = mg_dvm_dex_at(i)) != NULL; i++)
        if (o->tcache) whole += sizeof(void *) * ((u64)o->ntype + o->nmeth + o->nfield + o->nstr + o->nproto + 5);
    say("the DEX files' caches: %u KB in pages, where tables of every slot would be %u KB", (unsigned)(made >> 10), (unsigned)(whole >> 10));
    /* (Less than whole tables where the files are libcore's; a fixture of a few dozen names fills a page or two of each.) */
    CHECK(made > 0 && whole > 0 && (whole < ((u64)256 << 10) || made < whole));
    CHECK(d != NULL && d->tcache != NULL);
    if (!d || !d->tcache) return;
    /* A class of the file in a page not made yet: resolved, it is there, and the page's other slots are as they were. */
    for (i = 0; i < d->ncls && !tried; i++) {
        const u32 t = mg_dvm_rd32(d->b + d->cls_off + 32 * i), first = t & ~(DVM_CACHE_PAGE - 1);
        mg_dvm_class *k;
        u32 j, filled = 0;
        if (d->tcache[t >> DVM_CACHE_SHIFT]) continue;
        candidates++;
        for (j = first; j < first + DVM_CACHE_PAGE && j < d->ntype; j++) filled += mg_dvm_cached_type(d, j) != NULL;
        CHECK(filled == 0);
        /* (One that does not link, for want of what it names, is passed over.) */
        k = mg_dvm_resolve_type(d, t);
        if (!k) {
            mg_dvm_clear_pending();
            continue;
        }
        tried = 1;
        CHECK(d->tcache[t >> DVM_CACHE_SHIFT] != NULL && mg_dvm_cached_type(d, t) == k);
        /* (Linking it may have resolved its superclass or interfaces in the same page: at most those beside it.) */
        for (j = first, filled = 0; j < first + DVM_CACHE_PAGE && j < d->ntype; j++) filled += mg_dvm_cached_type(d, j) != NULL;
        CHECK(filled >= 1 && filled <= 1 + 1 + (u32)k->nifaces);
    }
    /* (A file of a few classes may have every page of them made already: then there is none to try.) */
    if (!candidates) say("  (every class of %s is in a page made already: nothing to try)", d->name);
    CHECK(tried == 1 || candidates == 0);
    /* Past the end: nothing, as before. */
    CHECK(mg_dvm_cached_type(d, d->ntype) == NULL && mg_dvm_cached_method(d, d->nmeth + 100) == NULL);
}

/*
 * What all the live objects are, by class (mg_dvm_heap_class_report), as a collection's marks say it after its sweep: 36
 * arrays of 1 MB and 40,000 small int arrays, held by one root, the byte arrays first and the int arrays named too; nothing
 * said below the least it is asked for. (TikTok Lite's live objects grew to 105 MB on a Lumia 650, and only its large ones
 * were named, 0.1.0.675.)
 */
static mg_jobj *g_classes_held;
static void test_gc_class_report(void)
{
    mg_dvm_gc_result r;
    char report[900], none[64];
    bool said, below;
    int i;
    say("the collector: the live objects by class");
    g_classes_held = mg_dvm_new_array("[Ljava/lang/Object;", 36 + 40000);
    mg_dvm_add_root(&g_classes_held);
    for (i = 0; i < 36; i++) g_classes_held->u.oarr.v[i] = mg_dvm_new_array("[B", 1 << 20);
    for (i = 0; i < 40000; i++) g_classes_held->u.oarr.v[36 + i] = mg_dvm_new_array("[I", 16);
    CHECK(mg_dvm_gc("test classes", &r));
    mg_dvm_heap_lock();
    said = mg_dvm_heap_class_report(report, sizeof(report), 10, 0);
    below = mg_dvm_heap_class_report(none, sizeof(none), 10, (u64)1 << 40);
    mg_dvm_heap_unlock();
    say("  the live objects by class: %s", said ? report : "(not said)");
    CHECK(said && !strncmp(report, "[B ", 3) && atof(report + 3) >= 36.0);
    CHECK(strstr(report, ", [I ") != NULL);
    CHECK(!below && !none[0]);
    /* (The root stays, holding nothing.) */
    g_classes_held = NULL;
}

/*
 * The budget a collection leaves (budget_after): half of what lived, at least the least; with the machine's free memory known,
 * no more than half of what it has beyond 96 MB, and the least when it has less. TikTok Lite on a Lumia 650 was given the
 * least by the app's limit, which Windows let it pass, and collected every 0.8 s (package 619). And with the process's free
 * addresses known, no more than a quarter of them beyond 192 MB.
 */
static u64 g_test_available, g_test_addresses;
static MG_HOSTCB u64 test_available(void) { return g_test_available; }
static u64 test_addresses(void) { return g_test_addresses; }

#ifdef MG_WP81
static u64 phone_used;
static MG_HOSTCB u64 phone_gc_limit(void) { return 390ull << 20; }
static MG_HOSTCB u64 phone_gc_usage(void) { return phone_used; }
#endif

static void test_gc_budget_by_free_memory(void)
{
    static mg_jobj *held[24];
    static bool rooted;
    mg_dvm_gc_result r;
    int i;
    say("the collector: the budget within the machine's free memory");
#ifdef MG_WP81
    mg_dvm_gc_set_min_budget(8u << 20);
    mg_mem_set_probe(phone_gc_limit, phone_gc_usage);
    phone_used = 379ull << 20;
    CHECK(mg_dvm_gc("test burst", &r) && mg_dvm_gc_budget() == (4u << 20));
    phone_used = 310ull << 20;
    CHECK(mg_dvm_gc("test recovered", &r) && mg_dvm_gc_budget() >= (8u << 20));
    mg_mem_set_probe(NULL, NULL);
#endif
    mg_dvm_gc_set_min_budget(1u << 20);
    for (i = 0; i < (int)MG_COUNT(held); i++) {
        held[i] = mg_dvm_new_array("[B", 1 << 20);
        if (!rooted) mg_dvm_add_root(&held[i]);
    }
    rooted = true;
    mg_mem_set_available_probe(test_available);
    /* Unknown, and no limit either: half of what lived. */
    g_test_available = 0;
    CHECK(mg_dvm_gc("test budget", &r));
    say("  %u MB live: the budget %u MB with the free memory unknown", (unsigned)(r.live_bytes >> 20), (unsigned)(mg_dvm_gc_budget() >> 20));
    CHECK(r.live_bytes >= (24u << 20) && mg_dvm_gc_budget() == r.live_bytes / 2);
    /* Plenty: half of what lived. */
    g_test_available = 1ull << 30;
    CHECK(mg_dvm_gc("test budget", &r));
    CHECK(mg_dvm_gc_budget() == r.live_bytes / 2);
    /*
     * The process's free addresses known, as a 32-bit host knows them: no more than a quarter of what is free beyond 192 MB,
     * 10 MB of 232; the least when there are fewer.
     */
    mg_dvm_gc_set_address_probe(test_addresses);
    g_test_addresses = (192ull + 40) << 20;
    CHECK(mg_dvm_gc("test budget", &r));
    CHECK(mg_dvm_gc_budget() == (10u << 20));
    g_test_addresses = 150ull << 20;
    CHECK(mg_dvm_gc("test budget", &r));
    CHECK(mg_dvm_gc_budget() == (1u << 20));
    mg_dvm_gc_set_address_probe(NULL);
    /* 10 MB beyond the 96 kept free: 5. */
    g_test_available = (96ull + 10) << 20;
    CHECK(mg_dvm_gc("test budget", &r));
    CHECK(mg_dvm_gc_budget() == (5u << 20));
    /* Less than what is kept free: the least. */
    g_test_available = 64ull << 20;
    CHECK(mg_dvm_gc("test budget", &r));
    CHECK(mg_dvm_gc_budget() == (1u << 20));
    mg_mem_set_available_probe(NULL);
    for (i = 0; i < (int)MG_COUNT(held); i++) held[i] = NULL;
    CHECK(mg_dvm_gc("test budget", &r));
}

/*
 * The heap near what lives while threads make garbage fast (docs/JAVA.md, "When it runs"): four threads make 480 MB of
 * arrays nothing keeps, small ones and now and then one over 2 KB, and now and then put a new array in place of one of a
 * live set of some 130,000 arrays, 30 MB, which one root holds -- what lives stays the same. Collections are asked for by
 * allocation and mark alongside the threads, as on the phone. The heap's blocks, sampled every 10 ms meanwhile, and what is
 * in use, are said against what lived at the end (a collection that stops the threads, with nothing made). Twice: as the
 * host's scheduler has it, and with the markers at the lowest priority starved as a phone's busy cores starve them
 * (mg_dvm_gc_set_marker_pace: 32 objects a millisecond each). WhatsApp's heap on an HP Elite x3 grew to 565 MB of blocks
 * for some 95 MB that lived while its collections marked alongside it for up to 16 s, and its process ran out of addresses
 * (0.1.0.671). All of it runs on a thread of its own, which ends before what lived is let go: a word of the live set's
 * left on this thread's stack kept all of it (a conservative root).
 */
#define NEAR_ROWS 128
#define NEAR_COLS 1024
#define NEAR_THREADS 4
#define NEAR_PACE 32u
/* (Less in the phone's Self-test, whose processors are slower: a phone's own run is what the qemu runs measure.) */
#define NEAR_GARBAGE ((MG_ARCH_ARM32 && MG_HOST_WINDOWS ? 192u : 480u) << 20)
static mg_jobj *g_near;
static volatile i32 g_near_made_kb, g_near_done;

/* The live set's array at (row, col): its size, and a pattern its bytes are kept with. */
static i32 near_size(u32 row, u32 col) { return (col & 63) == 7 ? 3000 : 24 + (i32)((row * 131u + col * 7u) % 177u); }

static mg_jobj *near_new(u32 row, u32 col)
{
    i32 n = near_size(row, col), i;
    mg_jobj *a = mg_dvm_new_array("[B", n);
    u8 *d = (u8 *)a->u.arr.data;
    for (i = 0; i < n; i += 61) d[i] = (u8)(row ^ col);
    return a;
}

static u32 near_damage(void)
{
    u32 bad = 0, row, col;
    for (row = 0; row < NEAR_ROWS; row++) {
        mg_jobj *r = g_near->u.oarr.v[row];
        for (col = 0; col < NEAR_COLS; col++) {
            mg_jobj *a = r->u.oarr.v[col];
            i32 i;
            if (!a || a->kind != MG_J_PRIM_ARRAY || a->u.arr.len != near_size(row, col)) {
                bad++;
                continue;
            }
            for (i = 0; i < a->u.arr.len; i += 61)
                if (((const u8 *)a->u.arr.data)[i] != (u8)(row ^ col)) {
                    bad++;
                    break;
                }
        }
    }
    return bad;
}

static MG_HOSTCB void near_main(void *p)
{
    u32 seed = (u32)(mg_addr)p * 2246822519u + 7u, n = 0, made = 0;
    mg_dvm_self();
    while ((u32)g_near_made_kb < (NEAR_GARBAGE >> 10)) {
        i32 size;
        seed = seed * 1103515245u + 12345u;
        size = (n & 15) == 15 ? 3000 + (i32)((seed >> 8) % 9000u) : 16 + (i32)((seed >> 8) % 1500u);
        mg_dvm_new_array("[B", size);
        made += (u32)size + 32;
        if (!(++n & 7)) {
            u32 row = (seed >> 4) % NEAR_ROWS, col = (seed >> 13) % NEAR_COLS;
            g_near->u.oarr.v[row]->u.oarr.v[col] = near_new(row, col);
        }
        if (made >= 64u << 10) {
            mg_atomic_add(&g_near_made_kb, (i32)(made >> 10));
            made &= 1023;
        }
    }
    mg_atomic_add(&g_near_done, 1);
}

/* One run, on a thread of its own (near_driver), and what came of it. */
typedef struct near_run {
    u32 pace, started, damage;
    u64 before, collections, most_blocks, most_used, most_addresses, live0, live, ns;
    bool collected;
    mg_dvm_heap_info after;
} near_run;

static MG_HOSTCB void near_driver(void *p)
{
    near_run *n = (near_run *)p;
    mg_dvm_gc_result r;
    mg_dvm_heap_info s;
    mg_thread *threads[NEAR_THREADS];
    u64 pause = 0, t0;
    u32 row, col;
    int t;
    mg_dvm_self();
    /* (What lives before the live set: the other tests' objects.) */
    n->collected = mg_dvm_gc("test near live, before it", &r);
    n->live0 = r.live_bytes;
    g_near = mg_dvm_new_array("[Ljava/lang/Object;", NEAR_ROWS);
    mg_dvm_add_root(&g_near);
    for (row = 0; row < NEAR_ROWS; row++) {
        mg_jobj *rw = mg_dvm_new_array("[Ljava/lang/Object;", NEAR_COLS);
        g_near->u.oarr.v[row] = rw;
        for (col = 0; col < NEAR_COLS; col++) rw->u.oarr.v[col] = near_new(row, col);
    }
    n->collected = mg_dvm_gc("test near live, before", &r) && n->collected;
    mg_dvm_gc_totals(&n->before, &pause);
    mg_dvm_gc_set_marker_pace(n->pace);
    mg_dvm_gc_set_alongside(true);
    g_near_made_kb = g_near_done = 0;
    t0 = mg_time_monotonic_ns();
    for (t = 0; t < NEAR_THREADS; t++) {
        threads[n->started] = mg_thread_start(near_main, (void *)(mg_addr)(t + 1), (size_t)256 << 10, "near");
        if (threads[n->started]) n->started++;
    }
    while (g_near_done < (i32)n->started) {
        mg_dvm_heap_stats(&s);
        if (s.reserved > n->most_blocks) n->most_blocks = s.reserved;
        if (s.addresses > n->most_addresses) n->most_addresses = s.addresses;
        if (s.small_bytes + s.large_bytes > n->most_used) n->most_used = s.small_bytes + s.large_bytes;
        mg_sleep_ns(10000000ull);
    }
    n->ns = mg_time_monotonic_ns() - t0;
    /*
     * The threads ended, and so no longer the runtime's, before what lived is let go: one that had said it was done but had
     * yet to end was still stopped and scanned, and a row of the live set left in its registers kept that row's arrays --
     * spread over every arena by the replacements -- and no arena was given back (qemu-arm, 2026-11-29: "5.5 MB live (5.3
     * before it), the arenas' addresses 47 MB, 0 more given back").
     */
    for (t = 0; t < (int)n->started; t++) mg_thread_join(threads[t]);
    mg_dvm_gc_alongside_wait();
    mg_dvm_gc_set_marker_pace(0);
    mg_dvm_gc_totals(&n->collections, &pause);
    n->collected = mg_dvm_gc("test near live, after", &r) && n->collected;
    n->live = r.live_bytes;
    mg_dvm_heap_stats(&n->after);
    n->damage = near_damage();
    mg_dvm_gc_set_alongside(false);
    g_near = NULL;
}

static void near_test(u32 pace)
{
    near_run n;
    mg_dvm_gc_result r;
    mg_dvm_heap_info gone;
    mg_thread *th;
    memset(&n, 0, sizeof(n));
    n.pace = pace;
    th = mg_thread_start(near_driver, &n, (size_t)256 << 10, "near driver");
    CHECK(th != NULL);
    if (!th) return;
    mg_thread_join(th);
    say("  %s: %u MB made in %.1f s by %u threads, %u collections; %.1f MB lived at the end: the heap's blocks at most %.1f MB (%.1f times "
        "that), in use at most %.1f MB, the blocks %.1f MB once collected; the arenas' addresses at most %u MB, %u MB once collected (%u "
        "given back so far)",
        pace ? "the markers starved" : "as the scheduler has it", (unsigned)((u32)g_near_made_kb >> 10), (double)n.ns / 1e9, (unsigned)n.started,
        (unsigned)(n.collections - n.before), (double)n.live / 1048576.0, (double)n.most_blocks / 1048576.0,
        n.live ? (double)n.most_blocks / (double)n.live : 0.0, (double)n.most_used / 1048576.0, (double)n.after.reserved / 1048576.0,
        (unsigned)(n.most_addresses >> 20), (unsigned)(n.after.addresses >> 20), (unsigned)n.after.released);
    CHECK(n.collected && n.started == NEAR_THREADS);
    CHECK_INT((i32)n.damage, 0);
    CHECK(n.collections > n.before);
    /*
     * The heap near what lives: what is in use at most what lives, two budgets (a budget is half of what lives) and what a
     * thread makes before it sees one due; the blocks a little more, the cells' rounding and the blocks half used; the
     * arenas' addresses as much again as two budgets of spare blocks (mg_dvm_heap_trim).
     */
    CHECK(n.most_used <= n.live * 5 / 2 + (24u << 20));
    CHECK(n.most_blocks <= n.live * 3 + (24u << 20));
    CHECK(n.most_addresses <= n.live * 3 + (32u << 20));
    /*
     * What lived let go, its thread gone: the arenas left empty past what the budget keeps (two budgets of spare blocks, 16 MB
     * at the least here, and 8 MB more) go back to the host, their addresses too.
     */
    CHECK(mg_dvm_gc("test near live, let go", &r));
    mg_dvm_heap_stats(&gone);
    say("  the live set let go: %.1f MB live (%.1f before it), the arenas' addresses %u MB, %u more given back", (double)r.live_bytes / 1048576.0,
        (double)n.live0 / 1048576.0, (unsigned)(gone.addresses >> 20), (unsigned)(gone.released - n.after.released));
    CHECK(n.live > n.live0 && r.live_bytes < n.live && n.live - r.live_bytes > (n.live - n.live0) / 4 * 3);
    CHECK(gone.addresses <= n.after.addresses);
    CHECK(gone.released > n.after.released || n.after.addresses <= (40u << 20));
}

/*
 * The compaction (mg_dvm_gc.c, "the compaction"). 200,000 objects of four kinds -- int arrays, strings, two-element object
 * arrays holding an int array and a string of their own, byte arrays -- made into one object array (a large object, which
 * never moves), and seven in eight let go: each arena keeps an eighth of what it had. A collection without the compaction
 * gives back no arena (each has something in it). With it, the arenas least in use are emptied and given back, and what
 * lived in them reads as it did, wherever it is now:
 *  - every object's contents, and the references between them (the object arrays' elements moved too);
 *  - the identity hash of each object it was asked for before it moved, after one move and after a second;
 *  - an object only a C local holds, one native code holds a global reference to, an array whose elements native code
 *    holds (GetPrimitiveArrayCritical), a string whose characters it holds (GetStringChars), a string JNI made for native
 *    code that keeps it in its own memory (a local reference), an object whose monitor another thread holds: each where it
 *    was (pinned), and the array and the string writable and readable through what was handed out;
 *  - an object whose monitor was made and let go of: moved with it, the same monitor, entered and left again;
 *  - with libcore, a WeakReference's referent: moved, and get() gives the object at its new place.
 */
#define FRAG_N 200000u
#define FRAG_KEEP 8u
static mg_jobj *g_frag;
static volatile i32 g_frag_stage;      /* the monitor's holder: 1 it holds it, 2 it may let go, 3 it has */

typedef void *FENV;
#define FE ((FENV)mg_jni_env())
#define FJ(n, type) ((type)(*(void ***)mg_jni_env())[n])

static mg_jobj *frag_new(u32 i)
{
    char text[32];
    mg_jobj *o = NULL;
    u32 k;
    switch ((i / FRAG_KEEP) % 4) {
    case 0:
        o = mg_dvm_new_array("[I", 40);
        for (k = 0; o && k < 40; k++) ((i32 *)o->u.arr.data)[k] = (i32)(i * 131u + k);
        break;
    case 1:
        snprintf(text, sizeof(text), "frag %u", (unsigned)i);
        o = mg_dvm_new_string(text);
        break;
    case 2: {
        mg_jobj *n = mg_dvm_new_array("[I", 1), *s;
        snprintf(text, sizeof(text), "inner %u", (unsigned)i);
        s = mg_dvm_new_string(text);
        o = mg_dvm_new_array("[Ljava/lang/Object;", 2);
        if (n) ((i32 *)n->u.arr.data)[0] = (i32)i;
        if (o) {
            o->u.oarr.v[0] = n;
            o->u.oarr.v[1] = s;
        }
        break;
    }
    default:
        o = mg_dvm_new_array("[B", 100);
        for (k = 0; o && k < 100; k++) ((u8 *)o->u.arr.data)[k] = (u8)(i + k);
        break;
    }
    return o;
}

static bool frag_ok(u32 i, mg_jobj *o)
{
    char text[32];
    u32 k;
    if (!o) return false;
    switch ((i / FRAG_KEEP) % 4) {
    case 0:
        if (o->kind != MG_J_PRIM_ARRAY || o->u.arr.len != 40 || o->u.arr.data != (void *)mg_dvm_slots(o)) return false;
        for (k = 0; k < 40; k++)
            if (((const i32 *)o->u.arr.data)[k] != (i32)(i * 131u + k)) return false;
        return true;
    case 1:
        snprintf(text, sizeof(text), "frag %u", (unsigned)i);
        return o->kind == MG_J_STRING && mg_dvm_string_utf8(o) && !strcmp(mg_dvm_string_utf8(o), text);
    case 2: {
        mg_jobj *n, *s;
        if (o->kind != MG_J_OBJ_ARRAY || o->u.oarr.len != 2 || o->u.oarr.v != (mg_jobj **)(void *)mg_dvm_slots(o)) return false;
        n = o->u.oarr.v[0];
        s = o->u.oarr.v[1];
        snprintf(text, sizeof(text), "inner %u", (unsigned)i);
        return n && n->kind == MG_J_PRIM_ARRAY && ((const i32 *)n->u.arr.data)[0] == (i32)i && s && s->kind == MG_J_STRING
               && mg_dvm_string_utf8(s) && !strcmp(mg_dvm_string_utf8(s), text);
    }
    default:
        if (o->kind != MG_J_PRIM_ARRAY || o->u.arr.len != 100) return false;
        for (k = 0; k < 100; k++)
            if (((const u8 *)o->u.arr.data)[k] != (u8)(i + k)) return false;
        return true;
    }
}

/* What lived, all of it as it was made: how many objects are not. */
static u32 frag_damage(u32 step)
{
    u32 i, bad = 0;
    for (i = 0; i < FRAG_N; i += step)
        if (g_frag->u.oarr.v[i] && !frag_ok(i, g_frag->u.oarr.v[i])) bad++;
    return bad;
}

static MG_HOSTCB void frag_holder_main(void *p)
{
    mg_jobj *volatile o;
    mg_dvm_self();
    o = g_frag->u.oarr.v[(u32)(mg_addr)p];
    mg_dvm_monitor_enter(o);
    mg_atomic_xchg(&g_frag_stage, 1);
    while (g_frag_stage == 1) mg_thread_yield();
    mg_dvm_monitor_exit(o);
    mg_atomic_xchg(&g_frag_stage, 3);
}

/* Indices of the objects with something special about them (each one kept: a multiple of FRAG_KEEP). */
#define FRAG_GLOBAL (FRAG_KEEP * 1001u)     /* kind 1: a string, native code's global reference */
#define FRAG_CRITICAL (FRAG_KEEP * 2000u)   /* kind 0: an int array, its elements held */
#define FRAG_CHARS (FRAG_KEEP * 3001u)      /* kind 1: a string, its characters held */
#define FRAG_HELD (FRAG_KEEP * 4002u)       /* kind 2: its monitor held by another thread */
#define FRAG_MONITOR (FRAG_KEEP * 5003u)    /* kind 3: its monitor made and let go of */
#define FRAG_LOCAL (FRAG_KEEP * 6000u)      /* kind 0: a C local holds it */
#define FRAG_WEAK (FRAG_KEEP * 7002u)       /* kind 2: a WeakReference's referent */
#define FRAG_HANDED (FRAG_KEEP * 8003u + 1) /* (not one of the kept) a string JNI's NewStringUTF handed this thread */
/* (What only the test keeps of them, where no scan of the collector's looks: a stack would pin them.) */
static mg_jobj *g_frag_global, *g_frag_critical, *g_frag_chars, *g_frag_held, *g_frag_handed;
static i32 *g_frag_elems;
static const u16 *g_frag_text;
static void *g_frag_monitor;

static void test_gc_compact(void)
{
    mg_dvm_gc_result r;
    mg_dvm_heap_info made, still, after;
    mg_dvm_gc_compaction c0, c1, c2;
    const int mode = mg_dvm_gc_compact_mode();
    mg_addr *was = (mg_addr *)malloc(sizeof(mg_addr) * (FRAG_N / FRAG_KEEP));
    u32 *hash = (u32 *)malloc(sizeof(u32) * (FRAG_N / FRAG_KEEP));
    mg_jobj *volatile local;
    mg_jobj *monitored, *weak = NULL, *got;
    mg_thread *holder;
    mg_jvalue v;
    u32 i, moved = 0, kept = 0, same_hash = 0, hashed = 0, empty0, empty1;
    say("the collector: the compaction empties the arenas least in use, and what lived there is as it was");
    if (!was || !hash) {
        free(was);
        free(hash);
        return;
    }
    mg_dvm_gc_alongside_wait();
    mg_dvm_gc_set_poison(false);
    mg_dvm_gc_set_compact(0);
    /* (Nothing collected while they are made: what is let go then leaves its holes all over.) */
    mg_dvm_gc_set_min_budget(256u << 20);
    CHECK(mg_dvm_gc("compaction test, before", &r));
    g_frag = mg_dvm_new_array("[Ljava/lang/Object;", (i32)FRAG_N);
    mg_dvm_add_root(&g_frag);
    for (i = 0; g_frag && i < FRAG_N; i++) g_frag->u.oarr.v[i] = frag_new(i);
    if (!g_frag) return;
    for (i = 0; i < FRAG_N; i++)
        if (i % FRAG_KEEP) g_frag->u.oarr.v[i] = NULL;
    mg_dvm_heap_stats(&made);
    mg_dvm_gc_set_min_budget(1u << 20);
    /* The special ones. */
    local = g_frag->u.oarr.v[FRAG_LOCAL];
    g_frag_global = FJ(21, mg_jobj *(*)(FENV, mg_jobj *))(FE, g_frag->u.oarr.v[FRAG_GLOBAL]);                     /* NewGlobalRef */
    g_frag_critical = g_frag->u.oarr.v[FRAG_CRITICAL];
    g_frag_elems = (i32 *)FJ(222, void *(*)(FENV, mg_jobj *, u8 *))(FE, g_frag_critical, NULL);                         /* GetPrimitiveArrayCritical */
    g_frag_chars = g_frag->u.oarr.v[FRAG_CHARS];
    g_frag_text = FJ(165, const u16 *(*)(FENV, mg_jobj *, u8 *))(FE, g_frag_chars, NULL);                               /* GetStringChars */
    monitored = g_frag->u.oarr.v[FRAG_MONITOR];
    mg_dvm_monitor_enter(monitored);
    mg_dvm_monitor_exit(monitored);
    g_frag_monitor = MG_DVM_OBJ(monitored)->monitor;
    monitored = NULL;
    mg_atomic_xchg(&g_frag_stage, 0);
    holder = mg_thread_start(frag_holder_main, (void *)(mg_addr)FRAG_HELD, (size_t)256 << 10, "frag holder");
    CHECK(holder != NULL);
    while (holder && g_frag_stage != 1) mg_thread_yield();
    g_frag_held = g_frag->u.oarr.v[FRAG_HELD];
    /* (As native code that keeps a local reference in its own memory has it: made among the others, and kept by Java too.) */
    g_frag_handed = FJ(167, mg_jobj *(*)(FENV, const char *))(FE, "handed to native code");                      /* NewStringUTF */
    g_frag->u.oarr.v[FRAG_HANDED] = g_frag_handed;
    if (mg_dvm_class_exists("java/lang/ref/WeakReference")) {
        v.j = 0;
        v.l = g_frag->u.oarr.v[FRAG_WEAK];
        weak = mg_dvm_new("java/lang/ref/WeakReference", "(Ljava/lang/Object;)V", &v);
        g_frag->u.oarr.v[FRAG_WEAK + 1] = weak;
    }
    weak = NULL;
    /* Where each lived, and the identity hash of every other one. */
    for (i = 0; i < FRAG_N; i += FRAG_KEEP) {
        was[i / FRAG_KEEP] = (mg_addr)g_frag->u.oarr.v[i];
        if ((i / FRAG_KEEP) & 1) hash[i / FRAG_KEEP] = mg_dvm_identity_hash(g_frag->u.oarr.v[i]);
    }
    /*
     * Without the compaction: seven in eight freed, and every arena keeps an eighth of what it had. Every arena left empty
     * goes back here past the spare blocks kept committed (mg_dvm_heap_trim with nothing kept for a budget: what a
     * collection gives back depends on its budget, which depends on what the earlier tests left), the earlier tests' too.
     */
    CHECK(mg_dvm_gc("compaction test, the holes", &r));
    mg_dvm_heap_lock();
    empty0 = mg_dvm_heap_trim(0);
    mg_dvm_heap_unlock();
    mg_dvm_heap_stats(&still);
    mg_dvm_gc_last_compaction(&c0);
    /* With it: the arenas least in use emptied, their blocks' memory back to the host, and the arenas too past the budget. */
    mg_dvm_gc_set_compact(2);
    CHECK(mg_dvm_gc("compaction test", &r));
    mg_dvm_heap_stats(&after);
    mg_dvm_gc_last_compaction(&c1);
    mg_dvm_heap_lock();
    empty1 = mg_dvm_heap_trim(0);
    mg_dvm_heap_unlock();
    say("  %u objects, an eighth of them kept: the arenas %u with them made, %u once the rest was collected (%u given back, %u more empty), "
        "%u once compacted (%u more given back, %u more empty); the blocks' memory %u MB before, %u MB after",
        (unsigned)FRAG_N, (unsigned)made.arenas, (unsigned)still.arenas, (unsigned)(still.released - made.released), (unsigned)empty0,
        (unsigned)after.arenas, (unsigned)(after.released - still.released), (unsigned)empty1, (unsigned)(still.reserved >> 20),
        (unsigned)(after.reserved >> 20));
    say("  %s", r.compacted[0] ? r.compacted : "(no compaction said)");
    CHECK(c1.count > c0.count);
    CHECK(c1.objects >= FRAG_N / FRAG_KEEP / 4);
    CHECK(after.reserved + (8u << 20) <= still.reserved);
    /* (Arenas the earlier tests left empty went at the first trim: what is empty now the compaction emptied.) */
    CHECK((after.released - still.released) + empty1 >= 3);
    CHECK_INT((i32)frag_damage(FRAG_KEEP), 0);
    for (i = 0; i < FRAG_N; i += FRAG_KEEP) {
        mg_jobj *o = g_frag->u.oarr.v[i];
        kept++;
        moved += (mg_addr)o != was[i / FRAG_KEEP];
        if ((i / FRAG_KEEP) & 1) {
            hashed++;
            same_hash += mg_dvm_identity_hash(o) == hash[i / FRAG_KEEP];
        }
    }
    say("  %u of the %u kept moved; %u of %u identity hashes asked for before are the same after", (unsigned)moved, (unsigned)kept, (unsigned)same_hash,
        (unsigned)hashed);
    CHECK(moved >= kept / 4);
    CHECK_INT((i32)same_hash, (i32)hashed);
    /* Pinned: each where it was, and the held storage is the object's own still. */
    CHECK(g_frag->u.oarr.v[FRAG_LOCAL] == local && frag_ok(FRAG_LOCAL, local));
    CHECK(g_frag->u.oarr.v[FRAG_GLOBAL] == g_frag_global && frag_ok(FRAG_GLOBAL, g_frag_global));
    CHECK(g_frag->u.oarr.v[FRAG_CRITICAL] == g_frag_critical && g_frag_elems == (i32 *)g_frag_critical->u.arr.data);
    if (g_frag_elems) g_frag_elems[39] = 4242;
    CHECK_INT(((const i32 *)g_frag->u.oarr.v[FRAG_CRITICAL]->u.arr.data)[39], 4242);
    if (g_frag_elems) g_frag_elems[39] = (i32)(FRAG_CRITICAL * 131u + 39);
    FJ(223, void (*)(FENV, mg_jobj *, void *, i32))(FE, g_frag_critical, g_frag_elems, 0);               /* ReleasePrimitiveArrayCritical */
    CHECK(g_frag->u.oarr.v[FRAG_CHARS] == g_frag_chars && g_frag_text == g_frag_chars->u.str.u16 && g_frag_text[0] == 'f');
    FJ(166, void (*)(FENV, mg_jobj *, const u16 *))(FE, g_frag_chars, g_frag_text);                      /* ReleaseStringChars */
    CHECK(g_frag->u.oarr.v[FRAG_HELD] == g_frag_held);
    CHECK(g_frag->u.oarr.v[FRAG_HANDED] == g_frag_handed && !strcmp(mg_dvm_string_utf8(g_frag_handed), "handed to native code"));
    FJ(23, void (*)(FENV, mg_jobj *))(FE, g_frag_handed);                                                 /* DeleteLocalRef */
    mg_atomic_xchg(&g_frag_stage, 2);
    if (holder) mg_thread_join(holder);
    CHECK_INT(g_frag_stage, 3);
    /* The monitor made before it moved: the same one, and it is entered and left as before. */
    monitored = g_frag->u.oarr.v[FRAG_MONITOR];
    CHECK(MG_DVM_OBJ(monitored)->monitor == g_frag_monitor && frag_ok(FRAG_MONITOR, monitored));
    mg_dvm_monitor_enter(monitored);
    CHECK(mg_dvm_monitor_exit(monitored));
    mg_dvm_monitor_enter(g_frag->u.oarr.v[FRAG_HELD]);
    CHECK(mg_dvm_monitor_exit(g_frag->u.oarr.v[FRAG_HELD]));
    if (g_frag->u.oarr.v[FRAG_WEAK + 1]) {
        got = NULL;
        CHECK(mg_dvm_call_virtual(g_frag->u.oarr.v[FRAG_WEAK + 1], "get", "()Ljava/lang/Object;", NULL, &v));
        got = v.l;
        say("  a WeakReference's referent %s, and get() gives it where it is", got && (mg_addr)got != was[FRAG_WEAK / FRAG_KEEP] ? "moved" : "stayed");
        CHECK(got == g_frag->u.oarr.v[FRAG_WEAK] && frag_ok(FRAG_WEAK, got));
        got = NULL;
    }
    FJ(22, void (*)(FENV, mg_jobj *))(FE, g_frag_global);                                                        /* DeleteGlobalRef */
    /* Half of what is left let go, and compacted again: what moves twice keeps the hash it had before the first move. */
    for (i = 0; i < FRAG_N; i += FRAG_KEEP)
        if (((i / FRAG_KEEP) & 3) == 2 && i != FRAG_WEAK && i != FRAG_HELD && i != FRAG_MONITOR) g_frag->u.oarr.v[i] = NULL;
    for (i = 0; i < FRAG_N; i += FRAG_KEEP) was[i / FRAG_KEEP] = (mg_addr)g_frag->u.oarr.v[i];
    CHECK(mg_dvm_gc("compaction test, again", &r));
    mg_dvm_gc_last_compaction(&c2);
    say("  %s", r.compacted[0] ? r.compacted : "(not compacted again)");
    CHECK_INT((i32)frag_damage(FRAG_KEEP), 0);
    for (i = 0, moved = same_hash = hashed = 0; i < FRAG_N; i += FRAG_KEEP) {
        mg_jobj *o = g_frag->u.oarr.v[i];
        if (!o) continue;
        moved += (mg_addr)o != was[i / FRAG_KEEP];
        if ((i / FRAG_KEEP) & 1) {
            hashed++;
            same_hash += mg_dvm_identity_hash(o) == hash[i / FRAG_KEEP];
        }
    }
    say("  again: %u moved, %u of %u identity hashes the same", (unsigned)moved, (unsigned)same_hash, (unsigned)hashed);
    CHECK_INT((i32)same_hash, (i32)hashed);
    /* (The root stays, holding nothing.) */
    g_frag = NULL;
    local = NULL;
    monitored = NULL;
    g_frag_global = g_frag_critical = g_frag_chars = g_frag_held = g_frag_handed = NULL;
    g_frag_elems = NULL;
    g_frag_text = NULL;
    free(was);
    free(hash);
    mg_dvm_gc_set_compact(mode);
    mg_dvm_gc_set_min_budget(1u << 20);
    mg_dvm_gc_set_poison(true);
}

static void test_gc_heap_near_live(void)
{
    say("the collector: the heap near what lives while four threads make garbage fast");
    mg_dvm_gc_set_poison(false);
    mg_dvm_gc_set_min_budget(8u << 20);
    near_test(0);
    near_test(NEAR_PACE);
    mg_dvm_gc_set_min_budget(1u << 20);
    mg_dvm_gc_set_poison(true);
}

/*
 * The stops of collections alongside the app over a heap as large as Facebook's on the HP Elite x3 (package 881: 160 to
 * 190 MB that lived, 107,000 strings; stops of 20 to 40 ms and 40 to 110 ms): MEGLER_GC_STOPS_MB of int arrays (200 when
 * not said; in a 32-bit process only when said) in rows that one root holds, 120,000 interned strings, and three threads
 * that move the arrays about the rows, put new ones in, make garbage, weak references (where WeakReference is) and
 * interned strings of their own meanwhile -- what the second stop looks at again. What each stop took, part by part, is said
 * (mg_dvm_gc_stops), as the stops were before and as they are now (mg_dvm_gc_set_stop_ways); every array still held must
 * read as it was written, every weak reference's referent be cleared or read so, and every string interned still be the
 * table's, as it was written (the tests' poison would show one freed while held).
 */
#define STOPS_COLS 128                 /* a row under 2 KB: a large object is followed whole at every second stop */
#define STOPS_INTS 24
#define STOPS_STRINGS 120000u
#define STOPS_NEW_STRINGS 60000u      /* interned by the threads while collections run: the table grows meanwhile */
#define STOPS_WEAK 40000u             /* weak references to arrays held and let go of, where WeakReference is */
static mg_jobj *g_stops_rows, *g_stops_weak;
static u32 g_stops_nrows;
static volatile i32 g_stops_stop, g_stops_done, g_stops_new;

static mg_jobj *stops_new(u32 tag)
{
    mg_jobj *v = mg_dvm_new_array("[I", STOPS_INTS);
    i32 *d;
    if (!v) return NULL;
    d = (i32 *)v->u.arr.data;
    d[0] = (i32)tag;
    d[1] = (i32)~tag;
    d[STOPS_INTS - 1] = (i32)(tag * 7u);
    return v;
}

static u32 stops_damage(void)
{
    u32 bad = 0, i, k;
    for (i = 0; i < g_stops_nrows; i++) {
        mg_jobj *row = g_stops_rows->u.oarr.v[i];
        for (k = 0; k < STOPS_COLS; k++) {
            mg_jobj *v = row->u.oarr.v[k];
            const i32 *d;
            if (!v || v->kind != MG_J_PRIM_ARRAY || v->u.arr.len != STOPS_INTS) {
                if (bad < 4) {
                    if (v) say("  row %u, column %u: %p, kind %d, length %d, its first words %08x %08x %08x %08x", (unsigned)i, (unsigned)k, (void *)v, (int)v->kind, (int)v->u.arr.len,
                               ((u32 *)v)[0], ((u32 *)v)[1], ((u32 *)v)[2], ((u32 *)v)[3]);
                    else say("  row %u, column %u: null", (unsigned)i, (unsigned)k);
                }
                bad++;
                continue;
            }
            d = (const i32 *)v->u.arr.data;
            if ((d[1] != (i32)~(u32)d[0] || d[STOPS_INTS - 1] != (i32)((u32)d[0] * 7u)) && bad < 4)
                say("  row %u, column %u: %p reads %08x %08x %08x", (unsigned)i, (unsigned)k, (void *)v, (u32)d[0], (u32)d[1], (u32)d[STOPS_INTS - 1]);
            bad += d[1] != (i32)~(u32)d[0] || d[STOPS_INTS - 1] != (i32)((u32)d[0] * 7u);
        }
    }
    return bad;
}

/* The interned string of "<prefix><n>": the table's own, which must read as its name. */
static bool stops_string_kept(const char *prefix, u32 n)
{
    char name[40];
    mg_jobj *s, *kept;
    i32 i, len;
    snprintf(name, sizeof(name), "%s%u", prefix, (unsigned)n);
    s = mg_dvm_new_string(name);
    kept = s ? mg_dvm_intern_string(s) : NULL;
    len = (i32)strlen(name);
    if (!kept || kept->kind != MG_J_STRING || kept->u.str.len16 != len) return false;
    for (i = 0; i < len; i++)
        if (kept->u.str.u16[i] != (u16)(u8)name[i]) return false;
    return true;
}

/* A weak reference to `v` (NULL where there is no WeakReference). */
static mg_jobj *stops_weak(mg_jobj *v)
{
    mg_jvalue a;
    a.j = 0;
    a.l = v;
    return g_stops_weak ? mg_dvm_new("java/lang/ref/WeakReference", "(Ljava/lang/Object;)V", &a) : NULL;
}

/* Every weak reference's referent cleared, or an array as it was written (one freed while still referred to would not be). */
static u32 stops_weak_damage(void)
{
    u32 bad = 0, i;
    for (i = 0; g_stops_weak && i < STOPS_WEAK; i++) {
        mg_jobj *w = g_stops_weak->u.oarr.v[i], *v;
        const i32 *d;
        mg_jvalue got;
        if (!w) continue;
        if (!mg_dvm_call_virtual(w, "get", "()Ljava/lang/Object;", NULL, &got)) {
            bad++;
            continue;
        }
        v = got.l;
        if (!v) continue;
        if (v->kind != MG_J_PRIM_ARRAY || v->u.arr.len != STOPS_INTS) {
            bad++;
            continue;
        }
        d = (const i32 *)v->u.arr.data;
        bad += d[1] != (i32)~(u32)d[0] || d[STOPS_INTS - 1] != (i32)((u32)d[0] * 7u);
    }
    return bad;
}

/*
 * A thread of the app's: garbage made each turn, and every eighth an array moved from one row to another (a new one in place
 * of one now and then), a weak reference made every sixteenth, a string interned every 64th. At an app's pace, some 10 MB
 * a second each (a turn makes about 400 bytes; Facebook's threads made 10 to 20 MB a second in all while its collections
 * marked, package 881, and wrote 5 to 10 pages of its heap a millisecond): unpaced, the three made 1 GB a second on the
 * PC and wrote every row's page every few milliseconds, faster than any collector looks at pages, where the phone's
 * collector looks at its written pages fifty times faster than the app writes them. (Yielding, not sleeping: Windows
 * sleeps 15 ms at least.)
 */
static MG_HOSTCB void stops_main(void *p)
{
    u32 seed = (u32)(mg_addr)p * 2654435761u + 7u, n = 0;
    const u64 t0 = mg_time_monotonic_ns();
    mg_dvm_self();
    while (!g_stops_stop) {
        mg_dvm_new_array("[I", STOPS_INTS);              /* garbage, and the collections asked for */
        mg_dvm_new_array("[B", 120);
        seed = seed * 1103515245u + 12345u;
        if (!(++n & 7)) {
            u32 ra, ca, rb, cb;
            mg_jobj *rowa, *rowb, *va, *vb;
            ra = (seed >> 4) % g_stops_nrows;
            ca = (seed >> 20) % STOPS_COLS;
            seed = seed * 1103515245u + 12345u;
            rb = (seed >> 4) % g_stops_nrows;
            cb = (seed >> 20) % STOPS_COLS;
            rowa = g_stops_rows->u.oarr.v[ra];
            rowb = g_stops_rows->u.oarr.v[rb];
            /* Read from one, the other let go of, then written into the first: an array held a moment by this thread alone. */
            va = rowa->u.oarr.v[ca];
            rowa->u.oarr.v[ca] = NULL;
            vb = rowb->u.oarr.v[cb];
            rowb->u.oarr.v[cb] = NULL;
            mg_dvm_new_array("[B", 120);
            rowb->u.oarr.v[cb] = va ? va : stops_new(n);
            rowa->u.oarr.v[ca] = vb ? vb : stops_new(n);
            if (!(n & 63)) rowa->u.oarr.v[ca] = stops_new(n);
            /* A weak reference to one held, or to one let go of at once, in place of another. */
            if (g_stops_weak && !(n & 15)) {
                mg_jobj *w = stops_weak(n & 16 ? rowb->u.oarr.v[cb] : stops_new(n));
                g_stops_weak->u.oarr.v[(seed >> 8) % STOPS_WEAK] = w;
            }
        }
        if (!(n & 63)) {
            i32 k = mg_atomic_add(&g_stops_new, 1) - 1;
            if ((u32)k < STOPS_NEW_STRINGS) {
                char name[40];
                mg_jobj *s;
                snprintf(name, sizeof(name), "gc stops, new %u", (unsigned)k);
                s = mg_dvm_new_string(name);
                if (s) mg_dvm_intern_string(s);
            }
        }
        if (!(n & 15))
            while ((u64)n * 400u > (mg_time_monotonic_ns() - t0) / 1000u * 10u && !g_stops_stop) mg_thread_yield();
    }
    mg_atomic_add(&g_stops_done, 1);
}

/* Collections alongside the threads, one way (mg_dvm_gc_set_stop_ways): five of them, or a minute (qemu), said. */
static void stops_run(const char *how, int roots_alongside, int preclean)
{
    mg_dvm_gc_stops s0, s1;
    u64 t0;
    u32 c;
    int t;
    mg_dvm_gc_alongside_wait();
    mg_dvm_gc_set_stop_ways(roots_alongside, preclean);
    mg_dvm_gc_stops_sum(&s0);
    s0.first_most_ns = s0.second_most_ns = 0;
    g_stops_stop = g_stops_done = 0;
    for (t = 0; t < 3; t++) {
        mg_thread *th = mg_thread_start(stops_main, (void *)(mg_addr)(t + 1), (size_t)256 << 10, "gc stops");
        CHECK(th != NULL);
        if (th) mg_thread_detach(th);
        else mg_atomic_add(&g_stops_done, 1);
    }
    t0 = mg_time_monotonic_ns();
    do {
        mg_sleep_ns(50000000ull);
        mg_dvm_gc_stops_sum(&s1);
        s0.first_most_ns = s1.first_most_ns > s0.first_most_ns ? s1.first_most_ns : s0.first_most_ns;
        s0.second_most_ns = s1.second_most_ns > s0.second_most_ns ? s1.second_most_ns : s0.second_most_ns;
    } while (s1.collections < s0.collections + 5 && mg_time_monotonic_ns() - t0 < 60000000000ull);
    g_stops_stop = 1;
    while (g_stops_done < 3) mg_thread_yield();
    mg_dvm_gc_alongside_wait();
    {
        const u64 first_most = s0.first_most_ns, second_most = s0.second_most_ns;
        mg_dvm_gc_stops_sum(&s1);
        s1.first_most_ns = s1.first_most_ns > first_most ? s1.first_most_ns : first_most;
        s1.second_most_ns = s1.second_most_ns > second_most ? s1.second_most_ns : second_most;
    }
    c = s1.collections - s0.collections;
    if (c) {
        const double n = (double)c;
        say("  %s: %u collections in %.1f s, stopped %.1f and %.1f ms each (the longest %.1f and %.1f); at the first the classes and strings "
            "%.1f; alongside the classes and strings %.1f, %.0f written pages looked at again in %.1f passes, %.1f ms; at the second the classes "
            "%.1f, %.0f written pages' objects %.1f, the references %.1f (%.0f decided ahead); the stacks %.1f at both",
            how, (unsigned)c, (double)(mg_time_monotonic_ns() - t0) / 1e9, (double)(s1.first_ns - s0.first_ns) / n / 1e6,
            (double)(s1.second_ns - s0.second_ns) / n / 1e6, (double)s1.first_most_ns / 1e6, (double)s1.second_most_ns / 1e6,
            (double)(s1.first_roots_ns - s0.first_roots_ns) / n / 1e6, (double)(s1.alongside_roots_ns - s0.alongside_roots_ns) / n / 1e6,
            (double)(s1.precleaned_pages - s0.precleaned_pages) / n, (double)(s1.preclean_passes - s0.preclean_passes) / n,
            (double)(s1.preclean_ns - s0.preclean_ns) / n / 1e6, (double)(s1.second_roots_ns - s0.second_roots_ns) / n / 1e6,
            (double)(s1.written_pages - s0.written_pages) / n, (double)(s1.written_ns - s0.written_ns) / n / 1e6,
            (double)(s1.references_ns - s0.references_ns) / n / 1e6, (double)(s1.references_ahead - s0.references_ahead) / n,
            (double)(s1.stacks_ns - s0.stacks_ns) / n / 1e6);
    }
    CHECK(c >= 2);
    CHECK_INT((i32)stops_damage(), 0);
    CHECK_INT((i32)stops_weak_damage(), 0);
    mg_dvm_gc_set_stop_ways(-1, -1);
}

static void test_gc_stops_heap(void)
{
    const char *said = getenv("MEGLER_GC_STOPS_MB");
    const u32 mb = said && atoi(said) > 0 ? (u32)atoi(said) : 200;
    const int mode = mg_dvm_gc_compact_mode();
    const u32 each = (u32)MG_ALIGN_UP(MG_DVM_HEADER + STOPS_INTS * 4, (size_t)16);
    u32 i, k, strings_bad = 0, made;
    /*
     * (In a 32-bit process only when MEGLER_GC_STOPS_MB says how much: what it leaves of the process's addresses -- the
     * strings' fixed arenas, the table -- so placed qemu-arm's that the later tests' mappings at random addresses spread
     * over 700 MB to 2 GB instead of 170 MB, mg_tests.c's t_mmap_scatter, at 48 MB as at 200.)
     */
    if (sizeof(void *) == 4 && !(said && atoi(said) > 0)) {
        say("the collector: the stops over a large heap are measured in a 32-bit process when MEGLER_GC_STOPS_MB says how large");
        return;
    }
    say("the collector: the stops of collections alongside three threads over %u MB of arrays and %u interned strings", (unsigned)mb,
        (unsigned)STOPS_STRINGS);
    mg_dvm_gc_alongside_wait();
    /* (Not compacted after each, as the tests' other collections are: what is measured is the stops of the marking.) */
    mg_dvm_gc_set_compact(0);
    g_stops_nrows = (u32)(((u64)mb << 20) / each / STOPS_COLS);
    g_stops_rows = mg_dvm_new_array("[Ljava/lang/Object;", (i32)g_stops_nrows);
    CHECK(g_stops_rows != NULL);
    if (!g_stops_rows) return;
    mg_dvm_add_root(&g_stops_rows);
    for (i = 0; i < g_stops_nrows; i++) {
        mg_jobj *row = mg_dvm_new_array("[Ljava/lang/Object;", STOPS_COLS);
        g_stops_rows->u.oarr.v[i] = row;
        for (k = 0; row && k < STOPS_COLS; k++) row->u.oarr.v[k] = stops_new(i * STOPS_COLS + k);
    }
    for (i = 0; i < STOPS_STRINGS; i++) {
        char name[40];
        mg_jobj *s;
        snprintf(name, sizeof(name), "gc stops %u", (unsigned)i);
        s = mg_dvm_new_string(name);
        if (s) mg_dvm_intern_string(s);
    }
    if (mg_dvm_class_exists("java/lang/ref/WeakReference")) {
        g_stops_weak = mg_dvm_new_array("[Ljava/lang/Object;", (i32)STOPS_WEAK);
        mg_dvm_add_root(&g_stops_weak);
        for (i = 0; g_stops_weak && i < STOPS_WEAK; i++)
            g_stops_weak->u.oarr.v[i] = stops_weak(g_stops_rows->u.oarr.v[i % g_stops_nrows]->u.oarr.v[i % STOPS_COLS]);
    }
    mg_dvm_gc_set_alongside(true);
    g_stops_new = 0;
    /* As before (package 881): the classes and strings read at the first stop, every written page at the second. */
    stops_run("read at the stops", 0, 0);
    stops_run("read alongside", 1, 1);
    made = (u32)g_stops_new < STOPS_NEW_STRINGS ? (u32)g_stops_new : STOPS_NEW_STRINGS;
    for (i = 0; i < STOPS_STRINGS; i += 7) strings_bad += !stops_string_kept("gc stops ", i);
    for (i = 0; i < made; i++) strings_bad += !stops_string_kept("gc stops, new ", i);
    say("  %u strings interned while they ran, every one the table's as it was written", (unsigned)made);
    CHECK_INT((i32)strings_bad, 0);
    mg_dvm_gc_set_alongside(false);
    g_stops_rows = g_stops_weak = NULL;
    mg_dvm_gc_alongside_wait();
    /* (Compacted, as the other tests' collections are, so that the arenas it took are given back.) */
    mg_dvm_gc_set_compact(mode);
    CHECK(mg_dvm_gc("the stops' test, after", NULL));
}

/*
 * The heap's arenas found while the heap grows (mg_dvm_heap.c, block_of): a thread looks up, without a lock as the
 * collector's threads do while they mark alongside the app, the held array at the highest address, again and again, while
 * this one makes arrays enough for some forty arenas more, wherever the host puts them. A 64-bit host searched the sorted
 * list of arenas, which a new one shifts up, and the highest was past the list's end meanwhile: its arrays were no
 * objects, left unmarked and freed while held (the stops' test, now and then, on the Windows and x64 suites).
 */
#define GROW_EACH 12                   /* ints: a cell of 64 bytes */
static mg_jobj *g_grow_held;
static mg_jobj *volatile g_grow_probe;
static volatile i32 g_grow_stop, g_grow_misses, g_grow_looks;

static MG_HOSTCB void grow_looker(void *p)
{
    (void)p;
    while (!g_grow_stop) {
        mg_jobj *o = g_grow_probe;
        if (!o) continue;
        if (!mg_dvm_heap_in_block(o)) mg_atomic_add(&g_grow_misses, 1);
        mg_atomic_add(&g_grow_looks, 1);
    }
}

static void test_gc_arenas_grow(void)
{
    const u32 n = (sizeof(void *) == 8 ? 40u : 8u) << 20 >> 6;
    const int mode = mg_dvm_gc_compact_mode();
    mg_dvm_heap_info before, after;
    mg_thread *t;
    u32 i, below = 0, arenas;
    say("the heap: its arenas found without a lock while new ones are put in among them");
    mg_dvm_gc_alongside_wait();
    /* (Nothing moved or collected meanwhile: the arrays stay where they were made.) */
    mg_dvm_gc_set_compact(0);
    mg_dvm_gc_set_min_budget(256u << 20);
    g_grow_held = mg_dvm_new_array("[Ljava/lang/Object;", (i32)n);
    CHECK(g_grow_held != NULL);
    if (!g_grow_held) return;
    mg_dvm_add_root(&g_grow_held);
    mg_dvm_heap_stats(&before);
    arenas = before.arenas;
    g_grow_stop = g_grow_misses = g_grow_looks = 0;
    g_grow_probe = NULL;
    t = mg_thread_start(grow_looker, NULL, (size_t)64 << 10, "arenas grow");
    CHECK(t != NULL);
    for (i = 0; t && i < n; i++) {
        mg_jobj *v = mg_dvm_new_array("[I", GROW_EACH);
        mg_jobj *top = g_grow_probe;
        if (!v) break;
        g_grow_held->u.oarr.v[i] = v;
        if (!top || (mg_addr)v > (mg_addr)top) g_grow_probe = v;
        if (!(i & 1023)) {
            mg_dvm_heap_info now;
            mg_dvm_heap_stats(&now);
            /* (A new arena below the highest: v is in one of those made since the last look, or the probe is.) */
            if (now.arenas > arenas && top && (mg_addr)v < (mg_addr)top) below++;
            arenas = now.arenas;
        }
    }
    g_grow_stop = 1;
    if (t) mg_thread_join(t);
    mg_dvm_heap_stats(&after);
    say("  %u arenas made, some %u of them below the highest; %d lookups of the highest array, %d of them not found", (unsigned)(after.arenas - before.arenas),
        (unsigned)below, (int)g_grow_looks, (int)g_grow_misses);
    CHECK_INT(g_grow_misses, 0);
    g_grow_held = NULL;
    g_grow_probe = NULL;
    mg_dvm_gc_set_min_budget(1u << 20);
    mg_dvm_gc_set_compact(mode);
    CHECK(mg_dvm_gc("the arenas' test, after", NULL));
}

void test_gc(void)
{
    mg_jobj *small = mg_dvm_new_array("[B", 10), *mid = mg_dvm_new_array("[I", 300), *big = mg_dvm_new_array("[J", 2000);
    int local = 0;
    say("the heap: an address inside an object is that object's");
    CHECK(small && mid && big);
    if (!small || !mid || !big) return;
    mg_dvm_heap_lock();
    CHECK(mg_dvm_heap_find((mg_addr)small) == (void *)small);
    /* Inside the elements: the array they belong to, which is what keeps them when a C local holds only them. */
    CHECK(mg_dvm_heap_find((mg_addr)small->u.arr.data + 9) == (void *)small);
    CHECK(mg_dvm_heap_find((mg_addr)mid->u.arr.data + 1199) == (void *)mid);
    /* A large one (over 2 KB), from its own allocation. */
    CHECK(mg_dvm_heap_find((mg_addr)big) == (void *)big);
    CHECK(mg_dvm_heap_find((mg_addr)big->u.arr.data + 15999) == (void *)big);
#if defined(MG_WP81) && UINTPTR_MAX == 0xffffffffu
    static mg_heap_regions regions;
    mg_dvm_heap_regions(&regions);
    CHECK(mg_heap_candidate(&regions, (mg_addr)small));
    CHECK(mg_heap_candidate(&regions, (mg_addr)mid->u.arr.data + 1199));
    CHECK(mg_heap_candidate(&regions, (mg_addr)big->u.arr.data + 15999));
    mg_dvm_heap_unlock();
    mg_jobj *spanning = mg_dvm_new_array("[B", 200001);
    mg_dvm_heap_lock();
    mg_dvm_heap_regions(&regions);
    CHECK(spanning != NULL);
    if (spanning) {
        for (u32 off = 0; off <= 200000; off += 10000) {
            mg_addr ptr = (mg_addr)spanning->u.arr.data + off;
            CHECK(mg_heap_candidate(&regions, ptr) && mg_dvm_heap_find(ptr) == (void *)spanning);
        }
    }
#endif
    /* Not the heap's: an address on the stack, and none. */
    CHECK(mg_dvm_heap_find((mg_addr)&local) == NULL);
    CHECK(mg_dvm_heap_find(0) == NULL);
    mg_dvm_heap_unlock();
    test_gc_census();
    test_gc_parked_held();
    test_gc_collect();
    test_gc_parallel();
    test_gc_alongside();
    test_gc_alongside_short_of_addresses();
    test_gc_stops_and_locks();
    /* Where the objects so far were made (the samples of every 256 KB a thread makes), said and forgotten: and so said again with nothing new. */
    mg_dvm_made_say();
    mg_dvm_made_say();
    test_gc_gives_back();
    test_gc_arenas_fit();
    test_gc_arenas_grow();
    test_gc_meta_chunks();
    test_dex_caches_paged();
    test_gc_class_report();
    test_gc_budget_by_free_memory();
    test_gc_heap_near_live();
    test_gc_compact();
    test_gc_stops_heap();
}
