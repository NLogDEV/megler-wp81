/*
 * The core's tests.
 *
 *   mg_tests <guest library dir> <scratch dir>
 *
 * Everything that needs no guest code runs anywhere (MSVC's x64 build on this
 * PC). The rest loads the guest test libraries of the build's own ABI
 * (tools/build-guest.sh <abi>) and calls into them, which needs a build that
 * runs guest code (MG_GUEST_CODE): the 32-bit ARM one under qemu-arm
 * (tools/build-tests.sh arm) and, linked into the app, on the phone itself;
 * Linux on x86_64 (tools/build-tests.sh linux64); the core's ELF on desktop
 * Windows (tools/build-desktop.sh). What is 32-bit ARM's alone -- Thumb and ARM
 * mode, rewritten PLT entries, svc, the kernel's helpers -- is tested on ARM.
 *
 * A guest function with floating-point parameters is called here through a
 * pointer typed with gfloat/gdouble (mg_base.h): their bits on 32-bit ARM, the
 * softfp convention spelled out, and the values themselves elsewhere.
 */
#include "mg_camera_standin.h"
#include "mg_codec_standin.h"
#include "mg_gl_standin.h"
#include "mg_gfx_tests.h"
#include "mg_net_tests.h"
#include "mg_adbd_tests.h"
#include "mg_sensor_tests.h"
#include "mg_bluetooth_tests.h"
#include "mg_wifi_tests.h"
#include "mg_stack_tests.h"
#include "mg_storage_tests.h"
#include "mg_tests.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <time.h>
#ifdef _WIN32
#include <process.h>
#endif

#include "../src/arm/mg_kuser.h"
#include "../src/artvm/mg_aot.h"
#include "../src/arm/mg_stubs.h"
#ifdef MG_WP81
#include "../src/arm/mg_wp81_context.h"
#endif
#include "../src/bionic/mg_bionic.h"
#include "../src/bionic/mg_fd.h"
#include "../src/drivers/mg_agsl.h"
#include "../src/drivers/mg_java.h"
#include "../src/drivers/mg_yuv420.h"
#include "../src/dvm/mg_dvm.h"
#include "../src/mg_core.h"
#include "../src/host/mg_host.h"
#include "../include/megler.h"
#include "../src/jni/mg_jni.h"
#include "../src/jni/mg_jni_loop.h"
#include "../src/ld/mg_ld.h"
#include "../src/ld/mg_ld_internal.h"
#include "../src/ndk/mg_egl.h"
#include "../src/ndk/mg_gpuname.h"
#include "../src/ndk/mg_audio.h"
#include "../src/ndk/mg_media.h"
#include "../src/sqlite/mg_sqlite.h"
#if defined(MG_HAVE_SQLITE) && MG_HAVE_SQLITE
#include "sqlite3.h"
#endif
#include "../src/ndk/mg_ndk.h"
#include "../src/run/mg_run.h"
#include "../src/run/mg_ipc.h"
#include "../src/appx/mg_appx.h"
#include "../src/apk/mg_arsc.h"
#include "zlib.h"
#include "../src/zip/mg_zip.h"
#include "../src/xaac/mg_xaac.h"

static int g_checks, g_failed;
static mg_test_sink g_sink;
static void *g_sink_user;

static void say(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (g_sink) g_sink(line, g_sink_user);
    else {
        fputs(line, stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
}

#define CHECK(cond)                                                    \
    do {                                                               \
        g_checks++;                                                    \
        if (!(cond)) {                                                 \
            g_failed++;                                                \
            say("  FAIL %s:%d: %s", __FILE__, __LINE__, #cond);        \
        }                                                              \
    } while (0)

#define CHECK_INT(expr, want)                                                              \
    do {                                                                                   \
        long got_ = (long)(expr), want_ = (long)(want);                                    \
        g_checks++;                                                                        \
        if (got_ != want_) {                                                               \
            g_failed++;                                                                    \
            say("  FAIL %s:%d: %s = %ld, expected %ld", __FILE__, __LINE__, #expr, got_, want_); \
        }                                                                                  \
    } while (0)

static bool near(double a, double b) { return fabs(a - b) <= 1e-9 * (1.0 + fabs(b)); }

/* ------------------------------------------------------------------- host */

static volatile i32 g_futex_word;
static MG_HOSTCB void futex_waker(void *arg)
{
    (void)arg;
    mg_sleep_ns(20000000ull);
    mg_atomic_xchg(&g_futex_word, 1);
    mg_futex_wake(&g_futex_word, true);
}

typedef struct list_seen {
    int count, files;
    char last[64];
} list_seen;

static MG_HOSTCB void list_one(const char *name, bool is_dir, void *user)
{
    list_seen *s = (list_seen *)user;
    s->count++;
    if (!is_dir) s->files++;
    mg_strlcpy(s->last, name, sizeof(s->last));
}

/*
 * Positioned reads of one file from two threads at once, each at offsets of its own: every word of the file is its own
 * offset, and each read has to see its own (mg_file_pread's offset goes with the call; seeking first, the two took each
 * other's offsets).
 */
typedef struct pread_race {
    mg_file *f;
    u32 seed, bad, done;
} pread_race;

static MG_HOSTCB void pread_racer(void *arg)
{
    pread_race *r = (pread_race *)arg;
    u32 i, x = r->seed, word = 0;
    int err = 0;
    for (i = 0; i < 3000; i++) {
        u32 at;
        x = x * 1103515245u + 12345u;
        at = ((x >> 8) % (256u * 1024u)) * 4u;
        if (mg_file_pread(r->f, &word, 4, at, &err) != 4 || word != at) r->bad++;
        r->done++;
    }
}

/*
 * The host's write watch (mg_mem_alloc_watched), where it has one -- Windows' own, QNX's and Android's made of page
 * protection: none written once the watch is started again; then the pages stored into and
 * the page a read of a file filled (the system's write, opened first), and nothing else. Elsewhere nothing to watch.
 */
/*
 * A thread stopped by the collector while it holds the write watch's lock: one that writes a watched page and starts the
 * watch again, over and over, is stopped and let go many times, and each time another thread asks for the written pages
 * while it is stopped. 32-bit bionic's sigset_t held back none of the real-time signals, the stop's among them: stopped
 * holding the lock, it kept the asker waiting until it was let go (VK's second stops on the Xperia given up after 5 s).
 */
typedef struct ww_toucher {
    u8 *p;
    volatile i32 stop;
    volatile u32 rounds;
} ww_toucher;

static MG_HOSTCB void ww_touch_main(void *arg)
{
    ww_toucher *w = (ww_toucher *)arg;
    u32 pages[16], i = 0;
    while (!w->stop) {
        w->p[(i % 16) * MG_PAGE + 1] = (u8)i;
        mg_mem_written_pages(w->p, 16 * MG_PAGE, pages, 16, true);
        i++;
        w->rounds = i;
    }
}

typedef struct ww_asker {
    u8 *p;
    volatile i32 done;
} ww_asker;

static MG_HOSTCB void ww_ask_main(void *arg)
{
    ww_asker *a = (ww_asker *)arg;
    u32 pages[16];
    mg_mem_written_pages(a->p, 16 * MG_PAGE, pages, 16, false);
    mg_atomic_xchg(&a->done, 1);
}

static void test_write_watch_stopped(void)
{
    const size_t size = 16 * MG_PAGE;
    ww_toucher w;
    mg_thread *th;
    int k, waited = 0, stuck = 0;
    memset(&w, 0, sizeof(w));
    w.p = (u8 *)mg_mem_alloc_watched(size);
    if (!w.p) return;
    say("memory: the write watch asked while a thread stopped in the middle of its writes and watches");
    th = mg_thread_start(ww_touch_main, &w, (size_t)64 << 10, "watch toucher");
    CHECK(th != NULL);
    if (!th) {
        mg_mem_release(w.p, size);
        return;
    }
    while (w.rounds < 100 && waited++ < 2000) mg_sleep_ns(1000000);
    for (k = 0; k < 200 && !stuck; k++) {
        mg_thread_regs regs;
        ww_asker a;
        mg_thread *ask;
        u64 until;
        if (!mg_thread_suspend(th, &regs)) continue;
        memset(&a, 0, sizeof(a));
        a.p = w.p;
        ask = mg_thread_start(ww_ask_main, &a, (size_t)64 << 10, "watch asker");
        until = mg_time_monotonic_ns() + 2000000000ull;
        while (ask && !a.done && mg_time_monotonic_ns() < until) mg_sleep_ns(200000);
        if (ask && !a.done) stuck = k + 1;
        mg_thread_resume(th);
        if (ask) mg_thread_join(ask);
    }
    if (stuck) say("  the asker waited 2 s for the lock of a stopped thread, at stop %d", stuck);
    CHECK(!stuck);
    say("  %d stops, the writer %u rounds", k, (unsigned)w.rounds);
    w.stop = 1;
    mg_thread_join(th);
    mg_mem_release(w.p, size);
}

static void test_write_watch(const char *scratch)
{
    const size_t size = 16 * MG_PAGE;
    u8 *p = (u8 *)mg_mem_alloc_watched(size);
    u32 pages[16];
    char *path;
    mg_file *f;
    int n, err = 0;
    say("memory: the write watch, its pages written by stores and by a read of a file");
    if (!p) {
        say("  no write watch on this host");
        return;
    }
    /* (Fresh: every page for written here, none written on Windows; the watch started again either way.) */
    n = mg_mem_written_pages(p, size, pages, 16, true);
    CHECK(n >= 0 && n <= 16);
    n = mg_mem_written_pages(p, size, pages, 16, false);
    CHECK(n == 0);
    p[3 * MG_PAGE + 17] = 1;
    p[3 * MG_PAGE + 99] = 2;
    p[9 * MG_PAGE] = 3;
    path = mg_sprintf("%s/watch.bin", scratch);
    f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, "watched", 7, &err) == 7);
    if (f) mg_file_close(f);
    f = mg_file_open(path, MG_O_READ, &err);
    CHECK(f && mg_file_read(f, p + 12 * MG_PAGE + 5, 7, &err) == 7);
    if (f) mg_file_close(f);
    CHECK(!memcmp(p + 12 * MG_PAGE + 5, "watched", 7) && p[3 * MG_PAGE + 17] == 1 && p[9 * MG_PAGE] == 3);
    n = mg_mem_written_pages(p, size, pages, 16, true);
    CHECK(n == 3 && pages[0] == 3 && pages[1] == 9 && pages[2] == 12);
    n = mg_mem_written_pages(p, size, pages, 16, false);
    CHECK(n == 0 && p[3 * MG_PAGE + 99] == 2);
    p[15 * MG_PAGE + MG_PAGE - 1] = 4;
    n = mg_mem_written_pages(p, size, pages, 16, false);
    CHECK(n == 1 && pages[0] == 15);
    /*
     * The watch let go (mg_mem_watch_open): where it is made of page protection every page but a decommitted one is writable
     * and written now; where stores cost nothing (Windows) it is as it was. Started again, it notes the next store.
     */
    say("memory: the write watch let go until it is started again, a decommitted page left so");
    CHECK(mg_mem_decommit(p + 7 * MG_PAGE, MG_PAGE));
    mg_mem_watch_open(p, size);
    n = mg_mem_written_pages(p, size, pages, 16, false);
    CHECK(n == 1 || n == 15);
    if (n == 15) {
        int k;
        for (k = 0; k < 15; k++) CHECK(pages[k] == (u32)(k < 7 ? k : k + 1));
    }
    p[5 * MG_PAGE] = 5;
    CHECK(p[3 * MG_PAGE + 17] == 1 && p[15 * MG_PAGE + MG_PAGE - 1] == 4);
    mg_mem_written_pages(p, size, pages, 16, true);
    n = mg_mem_written_pages(p, size, pages, 16, false);
    CHECK(n == 0);
    p[2 * MG_PAGE + 1] = 6;
    n = mg_mem_written_pages(p, size, pages, 16, false);
    CHECK(n == 1 && pages[0] == 2);
    mg_mem_release(p, size);
    free(path);
}

static void test_pread_threads(const char *scratch)
{
    char *path = mg_sprintf("%s/pread-race.bin", scratch);
    u32 *words = (u32 *)mg_alloc(1024u * 1024u), i;
    pread_race a, b;
    mg_thread *ta, *tb;
    mg_file *f;
    int err = 0;
    say("files: positioned reads from two threads at once, each at its own offsets");
    for (i = 0; i < 256u * 1024u; i++) words[i] = i * 4u;
    f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, words, 1024u * 1024u, &err) == 1024 * 1024);
    if (f) mg_file_close(f);
    f = mg_file_open(path, MG_O_READ, &err);
    CHECK(f != NULL);
    if (f) {
        memset(&a, 0, sizeof(a));
        memset(&b, 0, sizeof(b));
        a.f = b.f = f;
        a.seed = 1;
        b.seed = 77;
        ta = mg_thread_start(pread_racer, &a, 256u * 1024u, "pread-a");
        tb = mg_thread_start(pread_racer, &b, 256u * 1024u, "pread-b");
        if (ta) mg_thread_join(ta);
        if (tb) mg_thread_join(tb);
        say("  %u and %u reads, %u and %u of them not at their offset", a.done, b.done, a.bad, b.bad);
        CHECK(ta && tb && a.done == 3000 && b.done == 3000 && a.bad == 0 && b.bad == 0);
        mg_file_close(f);
    }
    free(words);
    free(path);
}

/*
 * Who holds a lock, as the hang report reads it from its own thread (mg_base.c, mg_holder). It read its clock first and
 * the holder's record after: a hold begun between the two was 2^64 ns old, "18446744073.7 s", and said as an app that
 * stands still (Viber's write-back thread on 0.1.0.669, Tuya Smart's fault report on 671). A look reads the clock after
 * the record, and gets the record whole -- one hold's owner, time and words, however fast the lock changes hands.
 */
typedef struct holder_race {
    mg_holder *h;
    volatile i32 stop;
    volatile u32 host_id;
    u32 rounds;
} holder_race;

static MG_HOSTCB void holder_racer(void *arg)
{
    holder_race *r = (holder_race *)arg;
    r->host_id = mg_thread_self_id();
    while (!r->stop) {
        mg_holder_take(r->h, "the racer's hold");
        mg_holder_let_go(r->h);
        r->rounds++;
    }
}

static void test_lock_holders(void)
{
    mg_holder h = MG_HOLDER_INIT;
    mg_hold_seen seen;
    char text[64];
    u64 before;
    say("a lock's holder, as the hang report looks at it");
    CHECK(!mg_holder_look(&h, &seen, text, sizeof(text)) && seen.owner == 0 && seen.held_ns == 0 && text[0] == 0);
    /* The clock read first, the hold begun after it: counted from that reading it wraps round; looked at, it is a moment old. */
    before = mg_time_monotonic_ns();
    mg_sleep_ns(2000000ull);
    mg_holder_take(&h, "a test's hold");
    CHECK(mg_holder_mine(&h));
    CHECK(mg_holder_look(&h, &seen, text, sizeof(text)) && seen.owner == mg_thread_self_id() && !strcmp(text, "a test's hold"));
    say("  a hold begun after the clock was read: %.6f s held as looked at; %.1f s counted from the reading (the old way)",
        (double)seen.held_ns / 1e9, (double)(before - seen.since) / 1e9);
    CHECK(seen.held_ns < 1000000000ull && before - seen.since > 1000000000ull * 1000000000ull && mg_held_ns(seen.since, before) == 0);
    /* Held a while: as long as it was. */
    mg_sleep_ns(60000000ull);
    CHECK(mg_holder_look(&h, &seen, NULL, 0) && seen.held_ns >= 50000000ull && seen.held_ns < 30000000000ull);
    mg_holder_let_go(&h);
    CHECK(!mg_holder_mine(&h) && !mg_holder_look(&h, &seen, text, sizeof(text)) && seen.owner == 0 && text[0] == 0);
    /* Taken and let go by another thread as fast as it can, looked at all the while: every look one hold's, whole. */
    {
        holder_race race;
        mg_thread *t;
        u32 looks = 0, held = 0, torn = 0;
        u64 until;
        memset(&race, 0, sizeof(race));
        race.h = &h;
        t = mg_thread_start(holder_racer, &race, 64u * 1024u, "holder-racer");
        CHECK(t != NULL);
        until = mg_time_monotonic_ns() + 300000000ull;
        while (t && mg_time_monotonic_ns() < until) {
            looks++;
            if (!mg_holder_look(&h, &seen, text, sizeof(text))) continue;
            held++;
            if (seen.owner != race.host_id || strcmp(text, "the racer's hold") || seen.held_ns > 10000000000ull || !seen.since) torn++;
        }
        race.stop = 1;
        if (t) mg_thread_join(t);
        say("  %u looks while another thread took it %u times: %u found it held, %u of them not one hold's", looks, race.rounds, held, torn);
        CHECK(race.rounds > 0 && torn == 0);
    }
    /*
     * A report's first line says when it was said and by which build (bionic/mg_bionic.c, mg_bionic_hang_heading): a Lumia
     * 650's hang.txt of 0.1.0.674 was read as 0.1.0.687's, and named with 687's map. Today's date, as the C library has it,
     * and on Windows the program's linker time stamp, which its map says at its top.
     */
    {
        char heading[400], today[16];
        time_t now = time(NULL);
        struct tm *local = localtime(&now);
        size_t n = mg_bionic_hang_heading(heading, sizeof(heading), 0);
        if (local) snprintf(today, sizeof(today), "%04d-%02d-%02d", local->tm_year + 1900, local->tm_mon + 1, local->tm_mday);
        else today[0] = 0;
        say("  a hang report's first line: %.*s", (int)(n && heading[n - 1] == '\n' ? n - 1 : n), heading);
        CHECK(n > 20 && heading[n - 1] == '\n' && !strncmp(heading, "hang: said ", 11) && strstr(heading, today) == heading + 11);
#if MG_HOST_WINDOWS && !defined(MG_CORE_ELF)
        CHECK(strstr(heading, ".exe of time stamp ") != NULL && strstr(heading, "its build's map says \"Timestamp is ") != NULL);
#endif
    }
}

/*
 * The threads the host started, as the processor's profile sees them (run/mg_cpu.c): each in mg_thread_each by its name, a
 * thread in one of the layer's waits said to wait (a condition, a sleep, a lock another thread holds) and one that spins not,
 * a thread's time in user mode and in the kernel, its cycles growing only while it runs, and a thread gone from the list once
 * it has ended, its last time said by the leave hook as it went.
 */
typedef struct tl_probe {
    mg_lock lock;
    mg_cond cond;
    volatile i32 stop, phase;
} tl_probe;

static MG_HOSTCB void tl_waiter(void *arg)
{
    tl_probe *p = (tl_probe *)arg;
    mg_lock_acquire(&p->lock);
    while (!p->stop) mg_cond_wait(&p->cond, &p->lock);
    mg_lock_release(&p->lock);
}

static MG_HOSTCB void tl_spinner(void *arg)
{
    tl_probe *p = (tl_probe *)arg;
    volatile u32 n = 0;
    while (!p->stop) n++;
    (void)n;
}

static MG_HOSTCB void tl_sleeper(void *arg)
{
    tl_probe *p = (tl_probe *)arg;
    while (!p->stop) mg_sleep_ns(1000000ull);
}

/* Waits for the lock its maker holds: a wait too. */
static MG_HOSTCB void tl_locker(void *arg)
{
    tl_probe *p = (tl_probe *)arg;
    mg_atomic_xchg(&p->phase, 1);
    mg_lock_acquire(&p->lock);
    mg_lock_release(&p->lock);
}

typedef struct tl_seen {
    const char *names[4];
    int found[4], waiting[4];
} tl_seen;

static MG_HOSTCB void tl_look(mg_thread *t, void *user)
{
    tl_seen *s = (tl_seen *)user;
    int i;
    for (i = 0; i < 4; i++)
        if (!strcmp(mg_thread_name(t), s->names[i])) {
            s->found[i]++;
            s->waiting[i] += mg_thread_waiting(t) ? 1 : 0;
        }
}

static volatile i32 g_tl_left;
static MG_HOSTCB void tl_left(mg_thread *t)
{
    if (!strcmp(mg_thread_name(t), "list-spinner")) mg_atomic_add(&g_tl_left, 1);
}

static void test_thread_list(void)
{
    tl_probe p;
    tl_seen s;
    mg_thread *w, *sp, *sl, *lk;
    u64 c0, c1, user = 0, kernel = 0;
    int i;
    say("the host's threads as the processor's profile sees them: listed, waiting or not, their cycles");
    memset(&p, 0, sizeof(p));
    mg_lock_init(&p.lock);
    mg_cond_init(&p.cond);
    mg_thread_set_leave_hook(tl_left);
    w = mg_thread_start(tl_waiter, &p, 64u * 1024u, "list-waiter");
    sp = mg_thread_start(tl_spinner, &p, 64u * 1024u, "list-spinner");
    sl = mg_thread_start(tl_sleeper, &p, 64u * 1024u, "list-sleeper");
    CHECK(w && sp && sl);
    mg_sleep_ns(200000000ull);
    /* The lock held here, a fourth thread waits for it. */
    mg_lock_acquire(&p.lock);
    lk = mg_thread_start(tl_locker, &p, 64u * 1024u, "list-locker");
    while (lk && !p.phase) mg_sleep_ns(1000000ull);
    mg_sleep_ns(100000000ull);
    memset(&s, 0, sizeof(s));
    s.names[0] = "list-waiter";
    s.names[1] = "list-spinner";
    s.names[2] = "list-sleeper";
    s.names[3] = "list-locker";
    /* Looked at ten times: the waiters wait every time but at a moment's wake, the spinner never does. */
    for (i = 0; i < 10; i++) {
        mg_thread_each(tl_look, &s);
        mg_sleep_ns(10000000ull);
    }
    mg_lock_release(&p.lock);
    say("  ten looks: the waiter listed %d times and waiting %d, the spinner %d and %d, the sleeper %d and %d, the one waiting for a lock %d and %d",
        s.found[0], s.waiting[0], s.found[1], s.waiting[1], s.found[2], s.waiting[2], s.found[3], s.waiting[3]);
    CHECK(s.found[0] == 10 && s.found[1] == 10 && s.found[2] == 10 && s.found[3] == 10);
    CHECK(s.waiting[0] >= 9 && s.waiting[1] == 0 && s.waiting[2] >= 8 && s.waiting[3] >= 9);
    /* The spinner's cycles grow and its time is user time; the waiter's do not grow. */
    c0 = sp ? mg_thread_cycles(sp) : 0;
    mg_sleep_ns(50000000ull);
    c1 = sp ? mg_thread_cycles(sp) : 0;
    CHECK(c1 > c0);
    c0 = w ? mg_thread_cycles(w) : 0;
    mg_sleep_ns(50000000ull);
    c1 = w ? mg_thread_cycles(w) : 0;
    CHECK(c1 == c0);
    if (sp) mg_thread_cpu_parts(sp, &user, &kernel);
    say("  the spinner: %.2f s of user time, %.2f s in the kernel", (double)user / 1e9, (double)kernel / 1e9);
    CHECK(user > 100000000ull);
    /* Ended: gone from the list, its leave hook called once. */
    mg_atomic_xchg(&p.stop, 1);
    mg_lock_acquire(&p.lock);
    mg_cond_broadcast(&p.cond);
    mg_lock_release(&p.lock);
    if (w) mg_thread_join(w);
    if (sp) mg_thread_join(sp);
    if (sl) mg_thread_join(sl);
    if (lk) mg_thread_join(lk);
    memset(&s.found, 0, sizeof(s.found));
    mg_thread_each(tl_look, &s);
    CHECK(s.found[0] == 0 && s.found[1] == 0 && s.found[2] == 0 && s.found[3] == 0 && g_tl_left == 1);
    mg_thread_set_leave_hook(NULL);
}

/*
 * What a thread waits on (mg_thread_wait_of), as the main thread's samples say it ("hot: the main thread's waits in native
 * methods", drivers/mg_java.c): a named lock with the thread that holds it, a condition under it, a wait the waiter said what
 * it is (mg_thread_wait_say: the render thread's frame), and an app's pthread mutex (mg_gwait_as). Facebook's main thread
 * was "waiting in the layer's waits" 30 to 63% of its native samples on 879, and nothing said on what or held by whom.
 */
typedef struct ws_probe {
    mg_lock lock;
    mg_cond cond;
    volatile i32 phase, stop;
    volatile i32 *mutex;
    int (*mutex_lock)(volatile i32 *);
    int (*mutex_unlock)(volatile i32 *);
} ws_probe;

static MG_HOSTCB void ws_locker(void *arg)
{
    ws_probe *p = (ws_probe *)arg;
    mg_atomic_xchg(&p->phase, 1);
    mg_lock_acquire(&p->lock);
    while (!p->stop) mg_cond_wait(&p->cond, &p->lock);
    mg_lock_release(&p->lock);
}

static MG_HOSTCB void ws_sayer(void *arg)
{
    ws_probe *p = (ws_probe *)arg;
    mg_thread_wait_say("a test's sleep");
    mg_atomic_xchg(&p->phase, 1);
    mg_sleep_ns(300000000ull);
    mg_atomic_xchg(&p->phase, 2);
    mg_sleep_ns(300000000ull);
}

static MG_HOSTCB void ws_guest(void *arg)
{
    ws_probe *p = (ws_probe *)arg;
    mg_atomic_xchg(&p->phase, 1);
    p->mutex_lock(p->mutex);
    p->mutex_unlock(p->mutex);
}

/*
 * sched_getcpu and getcpu(2): the processor the thread runs on, as Android's -- per-processor tables spread their threads by
 * it; it was 0 for every thread, and the getcpu system call wrote nothing where its caller looks. And sched_yield, by its
 * function and by its number, counted (mg_g_yields): a spin that yields is the app's own code to the main thread's census.
 */
static void test_getcpu_yield(void)
{
    typedef int (*int_fn)(void);
    typedef long (*syscall_fn)(long, ...);
    int_fn getcpu_ = (int_fn)mg_bionic_find("sched_getcpu"), yield_ = (int_fn)mg_bionic_find("sched_yield");
    syscall_fn sys = (syscall_fn)mg_bionic_find("syscall");
    int i, cpu, bad = 0;
    u32 y0;
    say("sched_getcpu and getcpu: the processor the thread runs on; sched_yield counted");
    CHECK(getcpu_ && yield_ && sys);
    if (!getcpu_ || !yield_ || !sys) return;
    for (i = 0; i < 100; i++) {
        cpu = getcpu_();
        if (cpu < 0 || cpu >= mg_cpu_count()) bad++;
    }
    CHECK(bad == 0);
    y0 = mg_g_yields();
    CHECK(yield_() == 0 && yield_() == 0);
#if MG_ARCH_ARM32
    CHECK(sys(158) == 0);
    {
        u32 c = 0xDEADBEEFu, n = 0xDEADBEEFu;
        CHECK(sys(345, &c, &n, NULL) == 0 && c < (u32)mg_cpu_count() && n == 0);
        say("  getcpu: processor %u of %d, node %u", (unsigned)c, mg_cpu_count(), (unsigned)n);
    }
    CHECK(mg_g_yields() - y0 >= 3);
#else
    CHECK(mg_g_yields() - y0 >= 2);
#endif
}

/* Until `t` waits (mg_thread_wait_of), two seconds at most. */
static bool ws_until_waiting(mg_thread *t, mg_thread_wait *w)
{
    int i;
    for (i = 0; i < 200; i++) {
        if (mg_thread_wait_of(t, w)) return true;
        mg_sleep_ns(10000000ull);
    }
    return false;
}

static void test_wait_said(void)
{
    static ws_probe p;
    static volatile i32 mutex[10];
    mg_thread *me = mg_thread_current(), *t;
    mg_thread_wait w;
    say("what a thread waits on, as the main thread's samples say it: a named lock and its holder, a condition, a wait said, an app's mutex");
    memset(&p, 0, sizeof(p));
    mg_lock_init(&p.lock);
    p.lock.name = "the test's lock";
    mg_cond_init(&p.cond);
    CHECK(!mg_thread_wait_of(me, &w) && w.kind == MG_WAIT_NONE);
    /* A lock this thread holds, waited for: its name, the lock, and this thread its holder. */
    mg_lock_acquire(&p.lock);
    t = mg_thread_start(ws_locker, &p, 64u * 1024u, "wait-locker");
    CHECK(t != NULL);
    if (!t) {
        mg_lock_release(&p.lock);
        return;
    }
    CHECK(ws_until_waiting(t, &w));
    say("  a lock: kind %d, \"%s\", %s, held by this thread %s", w.kind, w.what ? w.what : "-", w.on == &p.lock ? "the lock" : "another address",
        w.holder == me ? "yes" : "no");
    CHECK(w.kind == MG_WAIT_LOCK && w.what && !strcmp(w.what, "the test's lock") && w.on == &p.lock && w.holder == me && w.from != NULL);
    mg_lock_release(&p.lock);
    /* Then the condition it waits on under that lock: said by the lock's name. */
    mg_sleep_ns(50000000ull);
    CHECK(mg_thread_wait_of(t, &w));
    CHECK(w.kind == MG_WAIT_COND && w.what && !strcmp(w.what, "the test's lock") && w.on == &p.cond);
    mg_lock_acquire(&p.lock);
    p.stop = 1;
    mg_cond_broadcast(&p.cond);
    mg_lock_release(&p.lock);
    mg_thread_join(t);
    /* A wait said what it is, and the one after it, said nothing: what the thread said goes with its next wait alone. */
    p.phase = 0;
    t = mg_thread_start(ws_sayer, &p, 64u * 1024u, "wait-sayer");
    CHECK(t != NULL);
    if (t) {
        while (p.phase != 1) mg_sleep_ns(1000000ull);
        CHECK(ws_until_waiting(t, &w));
        CHECK(w.kind == MG_WAIT_SLEEP && w.what && !strcmp(w.what, "a test's sleep"));
        while (p.phase != 2) mg_sleep_ns(1000000ull);
        mg_sleep_ns(50000000ull);
        CHECK(mg_thread_wait_of(t, &w));
        CHECK(w.kind == MG_WAIT_SLEEP && w.what == NULL);
        mg_thread_join(t);
    }
    /* An app's pthread mutex this thread holds: the waiter's is a futex wait, said to be the app's mutex. */
    p.mutex_lock = (int (*)(volatile i32 *))mg_bionic_find("pthread_mutex_lock");
    p.mutex_unlock = (int (*)(volatile i32 *))mg_bionic_find("pthread_mutex_unlock");
    p.mutex = mutex;
    CHECK(p.mutex_lock && p.mutex_unlock);
    if (p.mutex_lock && p.mutex_unlock) {
        p.phase = 0;
        p.mutex_lock(mutex);
        t = mg_thread_start(ws_guest, &p, 256u * 1024u, "wait-guest");
        CHECK(t != NULL);
        if (t) {
            CHECK(ws_until_waiting(t, &w));
            say("  an app's mutex: kind %d, \"%s\"", w.kind, w.what ? w.what : "-");
            CHECK(w.kind == MG_WAIT_FUTEX && w.what && !strcmp(w.what, "the app's pthread mutex") && w.on == (const void *)mutex);
        }
        p.mutex_unlock(mutex);
        if (t) mg_thread_join(t);
    }
}

/*
 * What held a thread up (mg_thread_held_up): its time in the layer's waits, and the stops other threads made of it, each
 * counted -- what the census of thread starts says of the slowest (dvm/mg_dvm_art.c, "threads: ... started by Java"). A
 * thread held (mg_thread_hold) does not end until it is let go: the cores' observer and trace-profile stop a thread found
 * under the threads' lock with that lock let go, the thread held instead (bionic/mg_bionic.c), and a stop lasts until the
 * thread gets a core -- the lock was held over it, and every thread that started meanwhile waited for it (Facebook's main
 * thread, 300 ms in HandlerThread.getLooper for each, the HP Elite x3, 878). And a bench: a thread's start to its first
 * instruction, here.
 */
typedef struct hu_probe {
    volatile i32 go, spinning;
    volatile u64 waited, stopped, ran_at;
    volatile u32 stops, wakes_before, wakes_after;
} hu_probe;

static MG_HOSTCB void hu_held(void *arg)
{
    hu_probe *p = (hu_probe *)arg;
    volatile u32 n = 0;
    u64 waited, stopped;
    u32 stops;
    /* 30 ms in a wait of the layer's, then running until told; the waits it came out of counted (mg_thread_wakes). */
    p->wakes_before = mg_thread_wakes(mg_thread_current());
    mg_sleep_ns(30000000ull);
    mg_sleep_ns(1000000ull);
    p->wakes_after = mg_thread_wakes(mg_thread_current());
    mg_atomic_xchg(&p->spinning, 1);
    while (!mg_atomic_cas(&p->go, 1, 1)) n++;
    (void)n;
    mg_thread_held_up(NULL, &waited, &stops, &stopped);
    p->waited = waited;
    p->stops = stops;
    p->stopped = stopped;
}

static MG_HOSTCB void hu_first(void *arg) { ((hu_probe *)arg)->ran_at = mg_time_monotonic_ns(); }

static volatile i32 g_hu_joined;
static MG_HOSTCB void hu_joiner(void *arg)
{
    mg_thread_join((mg_thread *)arg);
    mg_atomic_xchg(&g_hu_joined, 1);
}

static void test_thread_held_up(void)
{
    hu_probe p;
    mg_thread *t, *j;
    mg_thread_regs regs;
    u64 sum = 0, most = 0;
    int i, stopped = 0, n = 0;
    say("what held a thread up: its waits and the stops of it counted; a thread held does not end until let go; a thread's start, timed");
    memset(&p, 0, sizeof(p));
    t = mg_thread_start(hu_held, &p, 64u * 1024u, "held-up");
    CHECK(t != NULL);
    if (!t) return;
    while (!mg_atomic_cas(&p.spinning, 1, 1)) mg_sleep_ns(1000000ull);
    /* Stopped twice, 20 ms each. */
    for (i = 0; i < 2; i++) {
        if (!mg_thread_suspend(t, &regs)) continue;
        mg_sleep_ns(20000000ull);
        mg_thread_resume(t);
        stopped++;
    }
    /* Held, then told to end: it does not, until let go (a thread that waits to join it waits as long). */
    CHECK(mg_thread_hold(t));
    mg_atomic_xchg(&p.go, 1);
    g_hu_joined = 0;
    j = mg_thread_start(hu_joiner, t, 64u * 1024u, "held-joiner");
    CHECK(j != NULL);
    mg_sleep_ns(150000000ull);
    say("  waited %.1f ms in the layer's waits, stopped %u times for %.1f ms (asked %d); joined while held: %s", (double)p.waited / 1e6,
        (unsigned)p.stops, (double)p.stopped / 1e6, stopped, g_hu_joined ? "yes" : "no");
    CHECK(!g_hu_joined);
    mg_thread_let_go(t);
    for (i = 0; i < 400 && !mg_atomic_cas(&g_hu_joined, 1, 1); i++) mg_sleep_ns(5000000ull);
    CHECK(g_hu_joined);
    if (j) mg_thread_join(j);
    CHECK(p.waited >= 25000000ull && p.stops == (u32)stopped && stopped == 2 && p.stopped >= 35000000ull);
    say("  its wakes: %u before its two sleeps, %u after", (unsigned)p.wakes_before, (unsigned)p.wakes_after);
    CHECK(p.wakes_after == p.wakes_before + 2);
#if MG_HOST_WINDOWS
    {
        /* A system call's stub named by ntdll's exports, as the processor's profile names the places its stops found. */
        void *nt = mg_dl_sym(mg_dl_open("ntdll.dll"), "NtClose");
        char fn[64];
        mg_addr at = 0;
        CHECK(nt != NULL);
        if (nt) {
            CHECK(mg_host_export_near((mg_addr)nt + 4, fn, sizeof(fn), &at));
            say("  ntdll.dll's NtClose + 4 is named %s+0x%x", fn, (unsigned)((mg_addr)nt + 4 - at));
            CHECK(!strcmp(fn, "NtClose"));
        }
    }
#endif
    /* The bench: started 50 times, each from mg_thread_start to its first instruction. */
    for (i = 0; i < 50; i++) {
        u64 from, took;
        memset(&p, 0, sizeof(p));
        from = mg_time_monotonic_ns();
        t = mg_thread_start(hu_first, &p, 160u * 1024u, "start-bench");
        if (!t) continue;
        mg_thread_join(t);
        took = p.ran_at > from ? p.ran_at - from : 0;
        sum += took;
        if (took > most) most = took;
        n++;
    }
    say("  bench: a thread's start to its first instruction %.0f us on average, the longest %.0f (%d starts)", n ? (double)sum / n / 1e3 : 0.0,
        (double)most / 1e3, n);
    CHECK(n == 50);
}

/*
 * The watch of starved threads (mg_thread_watch_starved, Windows): an app's thread that lowers its own priority below normal
 * while busy threads above normal take every core gets one again within a few tenths of a second, lifted until it has run
 * -- Windows alone lets it wait until its balance-set manager lifts it, about four seconds (four busy threads above normal
 * on four cores, a thread lowering itself: 4.5 s on average on the PC, 6.2 at most). The busy threads stop themselves once
 * it is done, or after three seconds; the test's thread stays above them meanwhile, to start and wait.
 */
static volatile i32 g_starve_done, g_starve_go, g_starve_spinning;
static volatile u64 g_starve_deadline;
typedef struct starve_victim {
    volatile i32 ready;
    u64 lowered, worked;
    int level;
    u32 lifts;
} starve_victim;

static MG_HOSTCB void starve_busy(void *arg)
{
    volatile u32 n = 0;
    (void)arg;
    mg_thread_set_priority(NULL, 1);
    mg_atomic_add(&g_starve_spinning, 1);
    while (!mg_atomic_cas(&g_starve_done, 1, 1) && mg_time_monotonic_ns() < g_starve_deadline) n++;
    (void)n;
}

static MG_HOSTCB void starve_victim_main(void *arg)
{
    starve_victim *v = (starve_victim *)arg;
    u64 until;
    volatile u32 n = 0;
    /*
     * Running among the busy threads, at their level, until told; then as every app's thread begins: below the shell's
     * (mg_dvm_art.c, thread_main), where it loses its core at once.
     */
    mg_thread_set_priority(NULL, 1);
    mg_atomic_xchg(&v->ready, 1);
    while (!mg_atomic_cas(&g_starve_go, 1, 1)) mg_sleep_ns(1000000ull);
    v->lowered = mg_time_monotonic_ns();
    mg_thread_runs_app_code();
    v->lowered = mg_time_monotonic_ns() - v->lowered;
    for (until = mg_time_monotonic_ns() + 1000000ull; mg_time_monotonic_ns() < until;) n++;
    (void)n;
    v->worked = mg_time_monotonic_ns();
    v->level = mg_thread_priority(NULL, &v->lifts);
    mg_atomic_xchg(&g_starve_done, 1);
}

static void test_starved_watch(void)
{
#if MG_HOST_WINDOWS
    enum { MOST = 72 };
    mg_thread *busy[MOST], *t;
    starve_victim v;
    u64 from, ran0[MG_PRIO_RAN], ran1[MG_PRIO_RAN];
    int i, n = mg_cpu_count() + 2;
    say("an app's thread starved of a core by busy threads above it is lifted until it has run (the watch of starved threads)");
    if (n > MOST) n = MOST;
    mg_thread_watch_starved(100000000ull);
    CHECK(mg_thread_ran_by_priority(ran0));
    memset(&v, 0, sizeof(v));
    g_starve_done = g_starve_go = g_starve_spinning = 0;
    g_starve_deadline = mg_time_monotonic_ns() + 3000000000ull;
    mg_thread_set_priority(NULL, 2);
    t = mg_thread_start(starve_victim_main, &v, 64u * 1024u, "starve-victim");
    CHECK(t != NULL);
    /* (As Java's start() and pthread_create mark theirs: mg_thread_set_app.) */
    mg_thread_set_app(t);
    while (t && !mg_atomic_cas(&v.ready, 1, 1)) mg_sleep_ns(1000000ull);
    for (i = 0; i < n; i++) busy[i] = mg_thread_start(starve_busy, NULL, 64u * 1024u, "starve-busy");
    /* (Every busy thread spinning, then 30 ms more.) */
    for (i = 0; i < 200 && mg_atomic_add(&g_starve_spinning, 0) < n; i++) mg_sleep_ns(5000000ull);
    mg_sleep_ns(30000000ull);
    from = mg_time_monotonic_ns();
    mg_atomic_xchg(&g_starve_go, 1);
    if (t) mg_thread_join(t);
    mg_atomic_xchg(&g_starve_done, 1);
    for (i = 0; i < n; i++)
        if (busy[i]) mg_thread_join(busy[i]);
    mg_thread_set_priority(NULL, 0);
    mg_thread_ran_by_priority(ran1);
    say("  %d busy threads above normal: the thread's priority lowered below normal in %.1f ms, its 1 ms of work done %.1f ms after it was told; "
        "lifted %u times, at level %d as asked; cycles run above normal %.0f M, lifted %.0f M",
        n, (double)v.lowered / 1e6, v.worked > from ? (double)(v.worked - from) / 1e6 : -1.0, (unsigned)v.lifts,
        v.level, (double)(ran1[3] - ran0[3]) / 1e6, (double)(ran1[6] - ran0[6]) / 1e6);
    CHECK(v.worked > from && v.worked - from < 1500000000ull);
    /* (Lifted, unless it was not starved at all this time: a core came free within the watch's 100 ms.) */
    CHECK(v.level == -1 && (v.lifts >= 1 || v.worked - from < 100000000ull));
    CHECK(ran1[3] > ran0[3]);
#endif
}

/*
 * Priority inheritance for the layer's locks (mg_lock_acquire, Windows): a thread at the lowest priority that holds a lock
 * and has 1 ms of work left under it, kept from the cores by busy threads above normal, is lifted to the level of the thread
 * that waits for the lock -- not an app's thread, so the watch of starved threads leaves it alone -- and lets go within a few
 * milliseconds. Without the lift the waiter waited until the busy threads stopped, three seconds. Facebook's main thread
 * waited for the Java heap's lock and the runtime's lock that its pool threads at the lowest held (0.1.0.881).
 */
static mg_lock g_inherit_lock = MG_LOCK_NAMED("the inheritance test's lock");
static volatile i32 g_inherit_held, g_inherit_go;
static volatile u64 g_inherit_level;

static MG_HOSTCB void inherit_holder(void *arg)
{
    u64 until;
    volatile u32 n = 0;
    u32 lifts;
    (void)arg;
    mg_lock_acquire(&g_inherit_lock);
    mg_atomic_xchg(&g_inherit_held, 1);
    while (!mg_atomic_cas(&g_inherit_go, 1, 1)) mg_sleep_ns(1000000ull);
    mg_thread_set_priority(NULL, -2);
    for (until = mg_time_monotonic_ns() + 1000000ull; mg_time_monotonic_ns() < until;) n++;
    (void)n;
    mg_lock_release(&g_inherit_lock);
    g_inherit_level = (u64)(i64)mg_thread_priority(NULL, &lifts);
    mg_atomic_xchg(&g_inherit_held, 2);
}

static void test_lock_holder_lifted(void)
{
#if MG_HOST_WINDOWS
    enum { MOST = 72 };
    mg_thread *busy[MOST], *t;
    u64 from, took;
    u32 lifts0 = mg_thread_lock_lifts();
    int i, n = mg_cpu_count() + 2;
    say("a thread at the lowest priority holding a lock is lifted to its waiter's level until it lets go (priority inheritance)");
    if (n > MOST) n = MOST;
    g_inherit_held = g_inherit_go = 0;
    g_starve_done = g_starve_spinning = 0;
    g_starve_deadline = mg_time_monotonic_ns() + 3000000000ull;
    mg_thread_set_priority(NULL, 2);
    t = mg_thread_start(inherit_holder, NULL, 64u * 1024u, "inherit-holder");
    CHECK(t != NULL);
    while (t && !mg_atomic_cas(&g_inherit_held, 1, 1)) mg_sleep_ns(1000000ull);
    for (i = 0; i < n; i++) busy[i] = mg_thread_start(starve_busy, NULL, 64u * 1024u, "starve-busy");
    for (i = 0; i < 200 && mg_atomic_add(&g_starve_spinning, 0) < n; i++) mg_sleep_ns(5000000ull);
    mg_atomic_xchg(&g_inherit_go, 1);
    /* (Time for the holder to lower itself and lose its core to the busy threads.) */
    mg_sleep_ns(20000000ull);
    from = mg_time_monotonic_ns();
    mg_lock_acquire(&g_inherit_lock);
    took = mg_time_monotonic_ns() - from;
    mg_lock_release(&g_inherit_lock);
    mg_atomic_xchg(&g_starve_done, 1);
    if (t) mg_thread_join(t);
    for (i = 0; i < n; i++)
        if (busy[i]) mg_thread_join(busy[i]);
    mg_thread_set_priority(NULL, 0);
    say("  %d busy threads above normal: the lock had after %.1f ms; %u lifts of a holder; the holder at level %d after it let go",
        n, (double)took / 1e6, (unsigned)(mg_thread_lock_lifts() - lifts0), (int)(i64)g_inherit_level);
    CHECK(took < 500000000ull);
    CHECK(mg_thread_lock_lifts() > lifts0);
    CHECK_INT((int)(i64)g_inherit_level, -2);
#endif
}

/*
 * The log's sink is called past the log's lock (mg_base.c): a sink that stands -- the shell's, writing a fault's report to
 * its file line by line on a phone's busy flash -- holds up no other thread's line. Under the lock Tuya Smart's main
 * thread waited in mg_logv while a fault's report wrote its trace lines (0.1.0.671).
 */
static volatile i32 g_stand_entered, g_stand_release, g_stand_other;
static mg_log_sink g_stand_before;
static void *g_stand_before_user;

static void standing_sink(int level, const char *line, void *user)
{
    int i;
    (void)user;
    if (strstr(line, "a line whose sink stands")) {
        mg_atomic_xchg(&g_stand_entered, 1);
        /* (Two seconds at most: the test goes on either way.) */
        for (i = 0; i < 1000 && !g_stand_release; i++) mg_sleep_ns(2000000ull);
        mg_atomic_xchg(&g_stand_entered, 2);
    } else if (strstr(line, "a line said meanwhile")) {
        mg_atomic_xchg(&g_stand_other, 1);
    }
    if (g_stand_before) g_stand_before(level, line, g_stand_before_user);
}

static MG_HOSTCB void standing_logger(void *arg)
{
    (void)arg;
    mg_log(MG_LOG_ERROR, "log test: a line whose sink stands (the tests' own, not an error)");
}

static void test_log_sink_past_lock(void)
{
    mg_thread *t;
    mg_hold_seen seen;
    char line[128];
    u64 began, took;
    int i;
    bool held;
    say("the log's sink is called past the log's lock");
    mg_log_get_sink(&g_stand_before, &g_stand_before_user);
    g_stand_entered = g_stand_release = g_stand_other = 0;
    mg_log_set_sink(standing_sink, NULL);
    t = mg_thread_start(standing_logger, NULL, 64u * 1024u, "log-stander");
    CHECK(t != NULL);
    for (i = 0; i < 1000 && t && g_stand_entered != 1; i++) mg_sleep_ns(2000000ull);
    CHECK(g_stand_entered == 1);
    /* While that sink stands: nobody holds the log's lock, and a line of this thread's goes through. */
    held = mg_log_holder(&seen, line, sizeof(line));
    began = mg_time_monotonic_ns();
    mg_log(MG_LOG_ERROR, "log test: a line said meanwhile (the tests' own, not an error)");
    took = mg_time_monotonic_ns() - began;
    say("  a line said while another thread's sink stood: through in %.1f ms, the log's lock %s, the other sink still standing: %s",
        (double)took / 1e6, held ? "held" : "free", g_stand_entered == 1 ? "yes" : "no");
    CHECK(!held && g_stand_other == 1 && g_stand_entered == 1);
    mg_atomic_xchg(&g_stand_release, 1);
    if (t) mg_thread_join(t);
    mg_log_set_sink(g_stand_before, g_stand_before_user);
}

#if defined(MG_DL_TESTS)
/*
 * A DLL that does not load says why (mg_dl_open, mg_host_win32.c): the Windows error, and which of what it imports this
 * process cannot have. tools/build-tests.sh win makes the DLLs beside mg_tests.exe: mg-dl-t1.dll imports a function of
 * mg-dl-nowhere.dll, which is nowhere; mg-dl-t2.dll one that kernel32.dll has not got. On an Xbox ANGLE's DLLs did not
 * load, and the log said they were missing (0.1.0.679).
 */
static char g_dl_line[1024];
static mg_log_sink g_dl_before;
static void *g_dl_before_user;

static void dl_sink(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "did not load")) mg_strlcpy(g_dl_line, line, sizeof(g_dl_line));
    if (g_dl_before) g_dl_before(level, line, g_dl_before_user);
}

static void test_dl_open_why(void)
{
    static const struct { const char *dll, *error, *why; } cases[] = {
        { "mg-dl-t1.dll", "Windows error 126 ", "; this process cannot have mg-dl-nowhere.dll (error 126)" },
        { "mg-dl-t2.dll", "Windows error 127 ", "; this process cannot have KERNEL32.dll!MeglerNoSuchFunction" },
        { "mg-dl-absent.dll", "Windows error 126 ", "; its file could not be opened (error 2)" },
    };
    size_t i;
    say("a DLL that does not load says why");
    mg_log_get_sink(&g_dl_before, &g_dl_before_user);
    mg_log_set_sink(dl_sink, NULL);
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        void *h;
        g_dl_line[0] = 0;
        h = mg_dl_open(cases[i].dll);
        say("  %s: %s", cases[i].dll, g_dl_line[0] ? g_dl_line : "(no line)");
        CHECK(h == NULL);
        CHECK(strstr(g_dl_line, cases[i].error) != NULL);
        CHECK(strstr(g_dl_line, cases[i].why) != NULL);
    }
    mg_log_set_sink(g_dl_before, g_dl_before_user);
}
#endif

/*
 * A file removed while it is open goes from its folder at once, as POSIX's unlink takes it: the name can be made again, the
 * folder renamed, and the handle still reads what the file had. Windows 10 Mobile's DeleteFile left it there until the last
 * handle went, and TikTok Lite's updates, whose archive it deletes as it reads it before renaming their folder into place,
 * never took on a phone (0.1.0.680, mg_path_remove's remove_open).
 */
/*
 * The links of /proc/self/fd, as Linux has them: readlink of an open descriptor names the path it was opened by -- under the
 * process's number and /proc/thread-self too -- a pipe's "pipe:[n]", /dev/null's itself; lstat says a link and stat what the
 * descriptor is; a number that is not open has no link (ENOENT). MT Manager's protection library reads its APK's
 * descriptor's link so, and had EINVAL (issue #36).
 */
static u32 guest_stat_mode(const void *st);
static u32 guest_stat_uid(const void *st);
static u32 guest_stat_gid(const void *st);

static void test_fd_links(const char *scratch)
{
    typedef int (*open_fn)(const char *, int, ...);
    typedef int (*close_fn)(int);
    typedef int (*pipe_fn)(int *);
    typedef long (*readlink_fn)(const char *, char *, size_t);
    typedef int (*stat_fn)(const char *, void *);
    open_fn open_ = (open_fn)mg_bionic_find("open");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    pipe_fn pipe_ = (pipe_fn)mg_bionic_find("pipe");
    readlink_fn readlink_ = (readlink_fn)mg_bionic_find("readlink");
    stat_fn lstat_ = (stat_fn)mg_bionic_find("lstat64"), stat_ = (stat_fn)mg_bionic_find("stat64");
    char *dir = mg_sprintf("%s/fd-links", scratch), link[64], got[256];
    u32 st[64];
    int fd, null_fd, ends[2] = { -1, -1 };
    long n;
    say("the links of /proc/self/fd name what each descriptor is");
    CHECK(open_ && close_ && pipe_ && readlink_ && lstat_ && stat_);
    if (!open_ || !close_ || !pipe_ || !readlink_ || !lstat_ || !stat_) {
        free(dir);
        return;
    }
    CHECK(mg_path_mkdirs(dir));
    mg_fs_mount("/data/data/megler.fdlinks.test", dir);
    fd = open_("/data/data/megler.fdlinks.test/base.apk", 0x40 | 0x2 /* O_CREAT | O_RDWR */, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) {
        snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
        memset(got, 0, sizeof(got));
        n = readlink_(link, got, sizeof(got) - 1);
        CHECK(n == (long)strlen("/data/data/megler.fdlinks.test/base.apk") && !strcmp(got, "/data/data/megler.fdlinks.test/base.apk"));
        if (n < 0 || strcmp(got, "/data/data/megler.fdlinks.test/base.apk")) say("  readlink said %ld \"%s\"", n, got);
        snprintf(link, sizeof(link), "/proc/4242/fd/%d", fd);
        memset(got, 0, sizeof(got));
        CHECK(readlink_(link, got, sizeof(got) - 1) > 0 && !strcmp(got, "/data/data/megler.fdlinks.test/base.apk"));
        snprintf(link, sizeof(link), "/proc/thread-self/fd/%d", fd);
        memset(got, 0, sizeof(got));
        CHECK(readlink_(link, got, 5) == 5 && !strncmp(got, "/data", 5));             /* cut to the buffer, as Linux cuts it */
        memset(st, 0, sizeof(st));
        CHECK(lstat_(link, st) == 0 && (guest_stat_mode(st) & 0170000u) == 0120000u);
        memset(st, 0, sizeof(st));
        CHECK(stat_(link, st) == 0 && (guest_stat_mode(st) & 0170000u) == 0100000u);
        close_(fd);
        *mg_errno_ptr() = 0;
        CHECK(readlink_(link, got, sizeof(got)) == -1 && *mg_errno_ptr() == GE_NOENT);
        CHECK(lstat_(link, st) == -1);
    }
    null_fd = open_("/dev/null", 0, 0);
    CHECK(null_fd >= 0);
    if (null_fd >= 0) {
        snprintf(link, sizeof(link), "/proc/self/fd/%d", null_fd);
        memset(got, 0, sizeof(got));
        CHECK(readlink_(link, got, sizeof(got) - 1) == 9 && !strcmp(got, "/dev/null"));
        close_(null_fd);
    }
    CHECK(pipe_(ends) == 0);
    if (ends[0] >= 0) {
        snprintf(link, sizeof(link), "/proc/self/fd/%d", ends[0]);
        memset(got, 0, sizeof(got));
        CHECK(readlink_(link, got, sizeof(got) - 1) > 6 && !strncmp(got, "pipe:[", 6) && got[strlen(got) - 1] == ']');
        close_(ends[0]);
        close_(ends[1]);
    }
    free(dir);
}

/*
 * stat/access/open/unlink/mkdir report and enforce the real Android owner and writability of a path, not one owner for
 * everything. The read-only system image (/system) is root:root and a write there is EROFS; the installed package under
 * /data/app is system:system, world-readable and read-only to the app (an Android app cannot write its own base.apk), a
 * write EACCES; the app's own data under /data/data is the app's uid and writable. What stat says a role is, open and
 * access and unlink and mkdir back up (fs_owner_of / fs_write_denied in bionic/mg_libc_io.c). Expected values from AOSP:
 * android_filesystem_config.h (AID_ROOT 0, AID_SYSTEM 1000, AID_SDCARD_RW 1015, the app 10000 + appid), init mounting the
 * system partitions read-only, and installd/PackageManagerService leaving /data/app system:system 0644 and /data/data the
 * app's.
 */
static void test_fs_ownership(const char *scratch)
{
    typedef int (*open_fn)(const char *, int, ...);
    typedef int (*close_fn)(int);
    typedef int (*stat_fn)(const char *, void *);
    typedef int (*access_fn)(const char *, int);
    typedef int (*unlink_fn)(const char *);
    typedef int (*mkdir_fn)(const char *, unsigned);
    open_fn open_ = (open_fn)mg_bionic_find("open");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    stat_fn stat_ = (stat_fn)mg_bionic_find("stat64");
    access_fn access_ = (access_fn)mg_bionic_find("access");
    unlink_fn unlink_ = (unlink_fn)mg_bionic_find("unlink");
    mkdir_fn mkdir_ = (mkdir_fn)mg_bionic_find("mkdir");
    char *sysd = mg_sprintf("%s/fsmodel-sys", scratch);
    char *apkd = mg_sprintf("%s/fsmodel-apk", scratch);
    char *datad = mg_sprintf("%s/fsmodel-data", scratch);
    char *f;
    u32 st[64];
    int fd;
    /* The guest paths each host dir stands for; fs_owner_of decides by the guest path, whatever the mount is. The sdcard
       role (the app's uid, the sdcard_rw group, writable) is left to the model and the docs: a mount under
       /storage/emulated/0 would persist (there is no unmount) and change the shared-storage listing counts the storage
       tests check. The system image, the APK and the app's own data -- the owners this change corrects and enforces -- are
       on mounts no other test lists, so they are exercised here in full. */
    const char *sys_file = "/system/megler-fsmodel/ro.txt";
    const char *apk_file = "/data/app/megler.fsmodel.test-1/base.apk";
    const char *own_file = "/data/data/megler.fsmodel.test/own.txt";
    const int O_RD = 0, O_WR = 1, O_CREAT_ = 0x40;
    const int R_OK_ = 4, W_OK_ = 2;
    const int EROFS_ = 30, EACCES_ = 13;
    say("stat, access, open, unlink and mkdir report and enforce the real Android owner and writability of each path");
    CHECK(open_ && close_ && stat_ && access_ && unlink_ && mkdir_);
    if (!open_ || !close_ || !stat_ || !access_ || !unlink_ || !mkdir_) goto done;
    CHECK(mg_path_mkdirs(sysd) && mg_path_mkdirs(apkd) && mg_path_mkdirs(datad));
    mg_fs_mount("/system/megler-fsmodel", sysd);
    mg_fs_mount("/data/app/megler.fsmodel.test-1", apkd);
    mg_fs_mount("/data/data/megler.fsmodel.test", datad);
    f = mg_sprintf("%s/ro.txt", sysd);
    CHECK(mg_file_write_all(f, "s", 1));
    free(f);
    f = mg_sprintf("%s/base.apk", apkd);
    CHECK(mg_file_write_all(f, "a", 1));
    free(f);
    f = mg_sprintf("%s/own.txt", datad);
    CHECK(mg_file_write_all(f, "d", 1));
    free(f);

    /* The system image: root:root, world-readable, read-only (init mounts the partitions ro; a write is EROFS). */
    memset(st, 0, sizeof(st));
    CHECK(stat_(sys_file, st) == 0 && guest_stat_uid(st) == 0 && guest_stat_gid(st) == 0 && (guest_stat_mode(st) & 07777u) == 0644u);
    fd = open_(sys_file, O_RD, 0);
    CHECK(fd >= 0);                                                   /* world-readable: the app may read it */
    if (fd >= 0) close_(fd);
    *mg_errno_ptr() = 0;
    CHECK(open_(sys_file, O_WR, 0) == -1 && *mg_errno_ptr() == EROFS_);
    *mg_errno_ptr() = 0;
    CHECK(open_("/system/megler-fsmodel/made.txt", O_WR | O_CREAT_, 0600) == -1 && *mg_errno_ptr() == EROFS_);
    CHECK(access_(sys_file, R_OK_) == 0);
    *mg_errno_ptr() = 0;
    CHECK(access_(sys_file, W_OK_) == -1 && *mg_errno_ptr() == EROFS_);
    *mg_errno_ptr() = 0;
    CHECK(unlink_(sys_file) == -1 && *mg_errno_ptr() == EROFS_);
    *mg_errno_ptr() = 0;
    CHECK(mkdir_("/system/megler-fsmodel/sub", 0755) == -1 && *mg_errno_ptr() == EROFS_);

    /* The installed APK: system:system, world-readable, read-only to the app (an app cannot write its own APK: EACCES). */
    memset(st, 0, sizeof(st));
    CHECK(stat_(apk_file, st) == 0 && guest_stat_uid(st) == 1000 && guest_stat_gid(st) == 1000 && (guest_stat_mode(st) & 07777u) == 0644u);
    fd = open_(apk_file, O_RD, 0);
    CHECK(fd >= 0);                                                   /* the app reads its base.apk constantly */
    if (fd >= 0) close_(fd);
    *mg_errno_ptr() = 0;
    CHECK(open_(apk_file, O_WR, 0) == -1 && *mg_errno_ptr() == EACCES_);
    *mg_errno_ptr() = 0;
    CHECK(open_("/data/app/megler.fsmodel.test-1/x.apk", O_WR | O_CREAT_, 0600) == -1 && *mg_errno_ptr() == EACCES_);
    CHECK(access_(apk_file, R_OK_) == 0);
    *mg_errno_ptr() = 0;
    CHECK(access_(apk_file, W_OK_) == -1 && *mg_errno_ptr() == EACCES_);
    *mg_errno_ptr() = 0;
    CHECK(unlink_(apk_file) == -1 && *mg_errno_ptr() == EACCES_);

    /* The app's own data: the app's uid, writable -- read, write, create, access(W_OK) and unlink all work. */
    memset(st, 0, sizeof(st));
    CHECK(stat_(own_file, st) == 0 && guest_stat_uid(st) == 10100 && guest_stat_gid(st) == 10100 && (guest_stat_mode(st) & 0200u));
    fd = open_(own_file, O_WR, 0);
    CHECK(fd >= 0);
    if (fd >= 0) close_(fd);
    fd = open_("/data/data/megler.fsmodel.test/made.txt", O_WR | O_CREAT_, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) close_(fd);
    CHECK(access_(own_file, R_OK_) == 0 && access_(own_file, W_OK_) == 0);
    CHECK(mkdir_("/data/data/megler.fsmodel.test/sub", 0700) == 0);
    CHECK(unlink_("/data/data/megler.fsmodel.test/made.txt") == 0);
done:
    free(sysd);
    free(apkd);
    free(datad);
}

/* Mesa's shader cache (LV's kind, a file a key in folders named by its first byte) is emptied once over its limit. */
static void test_mesa_cache_bound(const char *scratch)
{
    static const char *const names[] = { "ab/0001.bin", "ab/0002.bin", "cd/0003.bin", "index" };
    char *dir = mg_sprintf("%s/mesa-cache", scratch), *path;
    char block[1000];
    mg_stat st;
    int i;
    say("Mesa's shader cache is kept under its limit");
    memset(block, 'k', sizeof(block));
    for (i = 0; i < (int)MG_COUNT(names); i++) {
        char *slash;
        path = mg_sprintf("%s/%s", dir, names[i]);
        slash = strrchr(path, '/');
        *slash = 0;
        mg_path_mkdirs(path);
        *slash = '/';
        CHECK(mg_file_write_all(path, block, sizeof(block)));
        free(path);
    }
    /* 4000 bytes: under a limit of 5000 all kept, over one of 3000 all gone, the folder itself left. */
    mg_egl_mesa_cache_bound(dir, 5000);
    path = mg_sprintf("%s/cd/0003.bin", dir);
    CHECK(mg_path_stat(path, &st, NULL) && st.size == sizeof(block));
    free(path);
    mg_egl_mesa_cache_bound(dir, 3000);
    for (i = 0; i < (int)MG_COUNT(names); i++) {
        path = mg_sprintf("%s/%s", dir, names[i]);
        CHECK(!mg_path_stat(path, &st, NULL));
        free(path);
    }
    path = mg_sprintf("%s/ab", dir);
    CHECK(!mg_path_stat(path, &st, NULL));
    free(path);
    CHECK(mg_path_stat(dir, &st, NULL) && st.is_dir);
    /* A folder that is not there: nothing to do. */
    path = mg_sprintf("%s/none", dir);
    mg_egl_mesa_cache_bound(path, 1);
    free(path);
    free(dir);
}

/* ------------------------------------------------ the graphics processor's name */

/* The HP Elite x3's OpenGL ES as ANGLE names it there (0.1.0.840's log), and Mesa's freedreno. */
static const char k_x3_angle[] = "ANGLE (Qualcomm, Qualcomm Adreno 530 (0x46363432) Direct3D11 vs_5_0 ps_5_0, D3D11-11.18.1052.29)";
static const char k_x3_version[] = "OpenGL ES 3.0.0 (ANGLE 2.1.0.57ea533f6a8b)";
static const char k_x3_glsl[] = "OpenGL ES GLSL ES 3.00 (ANGLE 2.1.0.57ea533f6a8b)";
static const char *g_gpu_renderer = k_x3_angle, *g_gpu_vendor = "Google Inc. (Qualcomm)";

/* A host's glGetString saying those, as the core's code calls it (mg_gpu_told asks it for the other of the two). */
static const u8 *gpu_get(u32 name)
{
    switch (name) {
    case 0x1F00: return (const u8 *)g_gpu_vendor;
    case 0x1F01: return (const u8 *)g_gpu_renderer;
    case 0x1F02: return (const u8 *)k_x3_version;
    case 0x8B8C: return (const u8 *)k_x3_glsl;
    }
    return NULL;
}

/* What mg_gpu_android_name makes of a renderer and vendor: `want_renderer` NULL for nothing (a name it does not know). */
static void gpu_name_is(const char *renderer, const char *vendor, const char *want_renderer, const char *want_vendor)
{
    char r[128], v[64];
    bool named = mg_gpu_android_name(renderer, vendor, r, sizeof(r), v, sizeof(v));
    if (!want_renderer) {
        CHECK(!named);
        if (named) say("  \"%s\" was named \"%s\" by \"%s\", where it has no name of Android's", renderer, r, v);
        return;
    }
    CHECK(named && !strcmp(r, want_renderer) && !strcmp(v, want_vendor));
    if (!named || strcmp(r, want_renderer) || strcmp(v, want_vendor))
        say("  \"%s\" by \"%s\": \"%s\" by \"%s\", not \"%s\" by \"%s\"", renderer, vendor ? vendor : "(nobody)", named ? r : "(nothing)",
            named ? v : "(nothing)", want_renderer, want_vendor);
}

/*
 * The graphics processor named as Android names it (ndk/mg_gpuname.c), from what ANGLE, Mesa and Windows say of it: the HP
 * Elite x3's Adreno 530, a Lumia 650's 304 (ANGLE at feature level 9_3), a Lumia 950 XL's 430, the Adrenos of PCs'
 * Snapdragons (an 8cx's 690, the X Elite's and X Plus's, by model and by part number), an Intel's, an NVIDIA's, an AMD's and
 * WARP; and nothing for a renderer no name is known for (the tests' stand-in, Mesa's llvmpipe). Then what an app is told:
 * GL_RENDERER and GL_VENDOR by those names and the same text each time, GL_VERSION and the shading language's version and
 * anything without a name as the host has them, the host's strings with the flag gpu-host-name; EGL_VENDOR "Android"; and
 * whose code is told so: not Chromium's.
 */
/*
 * A RuntimeShader's AGSL run on the processor (mg_agsl.c). Spotify's Wrapped cards put their text on a plate of a program: a
 * rounded rectangle feathered at its edges, a dark float4 fill overlaid with a grain bitmap input at full strength. Nothing
 * ran it up to 0.1.0.899, and the paint was filled with the grain itself: grey noise behind the text. Here: that program
 * over a grain of one white and one black pixel, its other program (a rotating gradient: arrays, a float2x2, smoothstep),
 * and what else AGSL has -- functions with out and inout parameters, loops with break and continue, a while, swizzles
 * written and read (SkSL's 1), arrays indexed by a value of each pixel, matrices and their inverse, a layout(color)
 * uniform, ints, a global variable, an input that is another program under a local matrix, a filtered bitmap -- and the
 * programs refused (a struct, discard, a uniform written, recursion, no main) and one that runs away (a loop without end).
 */
static const char *const AGSL_PLATE =
    "uniform float2 rectOrigin;\n uniform float2 rectSize;\n uniform float cornerRadius;\n"
    "uniform float innerFullOpacityRadius;\n uniform float outerFeatherRadius;\n uniform float4 fillColor;\n"
    "uniform float noiseStrength;\n uniform shader noiseTexture;\n"
    "float sdRoundedRect(float2 p, float2 halfSize, float radius) {\n"
    "    float2 q = abs(p) - halfSize + radius;\n"
    "    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;\n}\n"
    "half4 main(float2 fragCoord) {\n"
    "    float2 rectCenter = rectOrigin + rectSize * 0.5;\n    float2 halfSize = rectSize * 0.5;\n"
    "    float dist = sdRoundedRect(fragCoord - rectCenter, halfSize, cornerRadius);\n"
    "    float feather = innerFullOpacityRadius + outerFeatherRadius;\n"
    "    float fadeT = feather > 0.0\n        ? clamp((dist + innerFullOpacityRadius) / feather, 0.0, 1.0)\n        : step(0.0, dist);\n"
    "    float fade = fadeT * fadeT * (3.0 - 2.0 * fadeT);\n    float alpha = 1.0 - fade;\n"
    "    float3 base = fillColor.rgb;\n    float4 noiseSample = noiseTexture.eval(fragCoord);\n"
    "    float3 blend = float3(noiseSample.r);\n    float3 lo = 2.0 * base * blend;\n"
    "    float3 hi = 1.0 - 2.0 * (1.0 - base) * (1.0 - blend);\n    float3 blended = mix(lo, hi, step(0.5, base));\n"
    "    float3 result = mix(base, blended, noiseStrength);\n"
    "    return half4(half3(result) * half(alpha), half(fillColor.a * alpha));\n}\n";

static const char *const AGSL_GRADIENT =
    "// Rotating linear gradient shader\nuniform float2 iResolution;\nuniform float iRotation;\nuniform float iAlphaProgress;\n"
    "half4 main(float2 fragCoord) {\n    half4 colors[4];\n"
    "    colors[0] = half4(1.0, 1.0, 1.0, 1.0 * iAlphaProgress);\n    colors[1] = half4(1.0, 1.0, 1.0, 0.2 * iAlphaProgress);\n"
    "    colors[2] = half4(1.0, 1.0, 1.0, 0.2 * iAlphaProgress);\n    colors[3] = half4(1.0, 1.0, 1.0, 0.8 * iAlphaProgress);\n"
    "    float stops[4];\n    stops[0] = 0.0;\n    stops[1] = 0.3;\n    stops[2] = 0.66;\n    stops[3] = 1.0;\n"
    "    half2 uv = fragCoord.xy / iResolution.xy;\n    half2 rotationCenter = half2(0.5, 0.5);\n    uv -= rotationCenter;\n"
    "    float2x2 matrix = float2x2(cos(-iRotation),-sin(-iRotation),sin(-iRotation),cos(-iRotation));\n    uv *= matrix;\n"
    "    uv += rotationCenter;\n"
    "    half4 color = mix(colors[0], colors[1], smoothstep(stops[0], stops[1], uv.x));\n"
    "    color = mix(color, colors[2], smoothstep(stops[1], stops[2], uv.x));\n"
    "    color = mix(color, colors[3], smoothstep(stops[2], stops[3], uv.x));\n    return color;\n}\n";

static const char *const AGSL_MISC =
    "layout(color) uniform half4 tint;\n uniform int n;\n const float K = 2.0;\n float g = 0;\n"
    "void bump(inout float v, out float w) { v += 1.0; w = v * K; }\n"
    "float pick(float x) { if (x < 10.0) return 1.0; else if (x < 20.0) return 2.0; return 3.0; }\n"
    "half4 main(float2 p) {\n"
    "    float acc = 0;\n"
    "    for (int i = 0; i < 8; i++) { if (i >= n) break; if (i == 1) continue; acc += float(i); }\n"
    "    float a = 0, b;\n    bump(a, b);\n    int k = 0; while (k < 3) { k++; }\n"
    "    float3x3 m = float3x3(2.0); float3 v = m * float3(1, 2, 3);\n"
    "    float2 s = p.yx; s.y = 7;\n    float arr[3] = float[3](1, 2, 3); int j = int(p.x) % 3;\n    float sel = arr[j];\n"
    "    g += 1;\n"
    "    if (p.x < 1) return half4(acc, a, b, float(k));\n"
    "    if (p.x < 2) return half4(v, pick(p.y));\n"
    "    if (p.x < 3) return half4(s, sel, g);\n"
    "    if (p.x < 4) return tint.rgb1;\n"
    "    float2x2 q = inverse(float2x2(1, 2, 3, 4));\n    return half4(q[0], q[1]);\n}\n";

static bool agsl_px_near(u32 got, u32 want, int eps)
{
    int i;
    for (i = 0; i < 32; i += 8) {
        int a = (int)((got >> i) & 255), b = (int)((want >> i) & 255);
        if (a - b > eps || b - a > eps) return false;
    }
    return true;
}

static void test_agsl(void)
{
    static const float ident[6] = { 1, 0, 0, 0, 1, 0 };
    char err[200];
    u32 px[16 * 4], grain[2] = { 0xFFFFFFFFu, 0xFF000000u };
    mg_agsl *s, *child;
    int i;

    /* Spotify's plate: 0.07 grey at 90%, the grain white then black; its inside, its feather and beyond it */
    s = mg_agsl_new(AGSL_PLATE, err, sizeof(err));
    CHECK(s != NULL);
    if (s) {
        float o[2] = { 10, 0 }, sz[2] = { 100, 40 }, cr = 4, in = 1, out = 2, fill[4] = { 0.07f, 0.07f, 0.07f, 0.9f }, one = 1;
        float m[6] = { 1, 0, 0, 0, 1, 10 };
        u64 serial;
        CHECK(mg_agsl_kind(s, "fillColor") == MG_AGSL_FLOAT && mg_agsl_kind(s, "noiseTexture") == MG_AGSL_SHADER && mg_agsl_kind(s, "x") == MG_AGSL_NONE);
        CHECK(mg_agsl_set_floats(s, "rectOrigin", o, 2) && mg_agsl_set_floats(s, "rectSize", sz, 2) && mg_agsl_set_floats(s, "cornerRadius", &cr, 1));
        CHECK(mg_agsl_set_floats(s, "innerFullOpacityRadius", &in, 1) && mg_agsl_set_floats(s, "outerFeatherRadius", &out, 1));
        CHECK(mg_agsl_set_floats(s, "fillColor", fill, 4) && mg_agsl_set_floats(s, "noiseStrength", &one, 1));
        CHECK(!mg_agsl_set_floats(s, "nothing", &one, 1) && !mg_agsl_set_color(s, "fillColor", 0xFFFFFFFFu));
        CHECK(mg_agsl_child_image(s, "noiseTexture", grain, 2, 1, 8, 7, 1, 1, 1, false, NULL));
        serial = mg_agsl_serial(s);
        CHECK(mg_agsl_set_floats(s, "noiseStrength", &one, 1) && mg_agsl_serial(s) == serial);   /* the same value: nothing changed */
        CHECK(mg_agsl_render(s, px, 16, 4, 64, m));
        /* row y 10.5 of the program; x 0.5 .. 15.5: beyond the plate up to x 7, its feather to 11, then inside */
        CHECK(px[0] == 0);
        CHECK(px[12] >> 24 == 230 && agsl_px_near(px[12], 0xE6242424u, 1));   /* x 12.5: the white grain: 2 x 0.07 */
        CHECK(px[13] == 0xE6000000u);                                         /* x 13.5: the black grain */
        CHECK(px[9] >> 24 > 0 && px[9] >> 24 < 230);                           /* in the feather */
        for (i = 12; i < 16; i++) CHECK((px[i] & 0xFF) == ((px[i] >> 16) & 0xFF) && (px[i] & 0xFF) <= 0x25);   /* never the grain's grey */
        fill[3] = 0.5f;
        CHECK(mg_agsl_set_floats(s, "fillColor", fill, 4) && mg_agsl_serial(s) != serial);
        mg_agsl_free(s);
    }

    /* the gradient of white whose alpha goes 1, 0.2, 0.2, 0.8 across 16 pixels */
    s = mg_agsl_new(AGSL_GRADIENT, err, sizeof(err));
    CHECK(s != NULL);
    if (s) {
        float res[2] = { 16, 4 }, zero = 0, one = 1;
        mg_agsl_set_floats(s, "iResolution", res, 2);
        mg_agsl_set_floats(s, "iRotation", &zero, 1);
        mg_agsl_set_floats(s, "iAlphaProgress", &one, 1);
        CHECK(mg_agsl_render(s, px, 16, 4, 64, ident));
        CHECK(px[0] == 0xF9F9F9F9u && px[6] == 0x33333333u && px[15] == 0xC8C8C8C8u);
        {
            /* a picture of 64K pixels or more is shared among threads: the same, row for row, as rows drawn alone */
            u32 *all = (u32 *)malloc(300 * 240 * 4), *one = (u32 *)malloc(300 * 4);
            float big[2] = { 300, 240 }, quarter = 0.785f;
            int y, same = 1;
            mg_agsl_set_floats(s, "iResolution", big, 2);
            mg_agsl_set_floats(s, "iRotation", &quarter, 1);
            CHECK(all && one && mg_agsl_render(s, all, 300, 240, 1200, ident));
            for (y = 0; all && one && y < 240; y += 37) {
                float row[6] = { 1, 0, 0, 0, 1, (float)y };
                mg_agsl_render(s, one, 300, 1, 1200, row);
                if (memcmp(one, all + y * 300, 1200)) same = 0;
            }
            CHECK(same);
            free(all);
            free(one);
        }
        mg_agsl_free(s);
    }

    /* the rest of the language, lane by lane: x 0.5 .. 4.5 */
    s = mg_agsl_new(AGSL_MISC, err, sizeof(err));
    CHECK(s != NULL);
    if (s) {
        i32 n = 5;
        float m[6] = { 1, 0, 0, 0, 0, 4.5f };   /* every row y 4.5 */
        u32 row[5];
        CHECK(mg_agsl_kind(s, "tint") == MG_AGSL_COLOR && mg_agsl_kind(s, "n") == MG_AGSL_INT && mg_agsl_kind(s, "K") == MG_AGSL_NONE);
        CHECK(mg_agsl_set_ints(s, "n", &n, 1) && mg_agsl_set_color(s, "tint", 0xFF336699u));
        CHECK(mg_agsl_render(s, row, 5, 1, 20, m));
        /* 0: acc 0+2+3+4 = 9, a 1, b 2, k 3 -- all clamped to 1; 1: v (2,4,6) clamped, pick 1; 3: the tint; 4: the inverse */
        CHECK(row[0] == 0xFFFFFFFFu && row[1] == 0xFFFFFFFFu && row[3] == 0xFF336699u);
        mg_agsl_free(s);
    }
    {
        /* exact values through a program that scales them into colour: the inverse of float2x2(1, 2, 3, 4) is (-2, 1; 1.5, -0.5) */
        mg_agsl *x = mg_agsl_new("half4 main(float2 p) { float2x2 q = inverse(float2x2(1, 2, 3, 4)); float a[2] = float[2](0.25, 0.75);"
                                 " int i = int(p.x); float s = 0; for (int k = 0; k < 4; k++) { s += a[k % 2]; }"
                                 " float2 v = q[1]; v.yx = v; return half4((v.y + 2.0) / 4.0, a[i] , s / 8.0, 1); }", err, sizeof(err));
        u32 two[2];
        CHECK(x != NULL);
        if (x) {
            CHECK(mg_agsl_render(x, two, 2, 1, 8, ident));
            /* v = (1.5, -0.5) swapped: v.y 1.5 -> 0.875; a[0] 0.25, a[1] 0.75; s 2.0 -> 0.25 */
            CHECK(agsl_px_near(two[0], 0xFFDF4040u, 1) && agsl_px_near(two[1], 0xFFDFBF40u, 1));
            mg_agsl_free(x);
        }
    }

    /* an input that is another program, under a local matrix (x doubled), and a filtered bitmap halfway between two pixels */
    child = mg_agsl_new("half4 main(float2 p) { return half4(p.x / 32.0, 0, 0, 1); }", err, sizeof(err));
    s = mg_agsl_new("uniform shader a; uniform shader b; half4 main(float2 p) { return p.y < 1 ? a.eval(p) : b.eval(float2(1.0, 0.5)); }", err, sizeof(err));
    CHECK(child && s);
    if (child && s) {
        float inv[6] = { 2, 0, 0, 0, 1, 0 };
        u32 two[2] = { 0xFF000000u, 0xFFFFFFFFu }, out[4 * 2];
        CHECK(mg_agsl_child_shader(s, "a", child, inv));
        CHECK(mg_agsl_child_image(s, "b", two, 2, 1, 8, 0, 0, 0, 0, true, NULL));
        CHECK(mg_agsl_render(s, out, 4, 2, 16, ident));
        CHECK(agsl_px_near(out[1], 0xFF180000u, 1));        /* x 1.5 doubled: 3 / 32 of red */
        CHECK(agsl_px_near(out[4], 0xFF808080u, 1));        /* halfway between black and white */
    }
    mg_agsl_free(s);
    mg_agsl_free(child);

    /* refused, with why; and one that runs away is not drawn */
    CHECK(mg_agsl_new("struct S { float x; }; half4 main(float2 p) { return half4(1); }", err, sizeof(err)) == NULL && strstr(err, "struct") != NULL);
    CHECK(mg_agsl_new("half4 main(float2 p) { discard; }", err, sizeof(err)) == NULL && strstr(err, "discard") != NULL);
    CHECK(mg_agsl_new("uniform float u; half4 main(float2 p) { u = 1; return half4(0); }", err, sizeof(err)) == NULL && strstr(err, "written") != NULL);
    CHECK(mg_agsl_new("half4 f(float2 p) { return f(p); } half4 main(float2 p) { return f(p); }", err, sizeof(err)) == NULL);
    CHECK(mg_agsl_new("half4 main(float p) { return half4(0); }", err, sizeof(err)) == NULL && strstr(err, "main") != NULL);
    CHECK(mg_agsl_new("uniform colorFilter f; half4 main(float2 p) { return half4(0); }", err, sizeof(err)) == NULL);
    s = mg_agsl_new("half4 main(float2 p) { float s = 0; for (;;) { s += 1; } return half4(s); }", err, sizeof(err));
    CHECK(s != NULL);
    if (s) {
        px[0] = 0x12345678u;
        CHECK(!mg_agsl_render(s, px, 4, 1, 16, ident) && px[0] == 0);
        mg_agsl_free(s);
    }
}

static void test_gpu_names(void)
{
    const char *data = megler_data_dir();
    const u8 *a, *b;
    say("the graphics processor as Android names it, and what an app is told of it");
    gpu_name_is(k_x3_angle, "Google Inc. (Qualcomm)", "Adreno (TM) 530", "Qualcomm");
    gpu_name_is("FD530", "freedreno", "Adreno (TM) 530", "Qualcomm");
    gpu_name_is("Qualcomm Adreno 530", NULL, "Adreno (TM) 530", "Qualcomm");
    gpu_name_is("Adreno (TM) 530", "Qualcomm", "Adreno (TM) 530", "Qualcomm");
    gpu_name_is("ANGLE (Qualcomm Adreno 530 Direct3D11 vs_5_0 ps_5_0)", "Google Inc.", "Adreno (TM) 530", "Qualcomm");
    gpu_name_is("ANGLE (Qualcomm, Qualcomm Adreno 304 (0x00000304) Direct3D11 vs_4_0_level_9_3 ps_4_0_level_9_3, D3D11-11.11.1053.4)",
                "Google Inc. (Qualcomm)", "Adreno (TM) 304", "Qualcomm");
    gpu_name_is("Qualcomm Adreno 304", NULL, "Adreno (TM) 304", "Qualcomm");
    gpu_name_is("FD430", "freedreno", "Adreno (TM) 430", "Qualcomm");
    gpu_name_is("ANGLE (Qualcomm, Qualcomm Adreno 430 (0x04030001) Direct3D11 vs_5_0 ps_5_0, D3D11-11.15.1060.0)", "Google Inc. (Qualcomm)",
                "Adreno (TM) 430", "Qualcomm");
    gpu_name_is("ANGLE (Qualcomm, Qualcomm(R) Adreno(TM) 690 GPU (0x36903690) Direct3D11 vs_5_0 ps_5_0, D3D11-27.20.1640.0)",
                "Google Inc. (Qualcomm)", "Adreno (TM) 690", "Qualcomm");
    gpu_name_is("ANGLE (Qualcomm, Qualcomm(R) Adreno(TM) X1-85 GPU (0x36334330) Direct3D11 vs_5_0 ps_5_0, D3D11-31.0.96.0)",
                "Google Inc. (Qualcomm)", "Adreno (TM) X1-85", "Qualcomm");
    gpu_name_is("Snapdragon(R) X Elite - X1E78100 - Qualcomm(R) Adreno(TM) GPU", NULL, "Adreno (TM) X1-85", "Qualcomm");
    gpu_name_is("Snapdragon(R) X Plus - X1P64100 - Qualcomm(R) Adreno(TM) GPU", NULL, "Adreno (TM) X1-85", "Qualcomm");
    gpu_name_is("Snapdragon(R) X Plus - X1P42100 - Qualcomm(R) Adreno(TM) GPU", NULL, "Adreno (TM) X1-45", "Qualcomm");
    /* A Qualcomm's with no model and no part number: Windows' name of it, by Qualcomm. */
    gpu_name_is("ANGLE (Qualcomm, Qualcomm(R) Adreno(TM) GPU (0x36334330) Direct3D11 vs_5_0 ps_5_0, D3D11-31.0.96.0)", "Google Inc. (Qualcomm)",
                "Qualcomm(R) Adreno(TM) GPU", "Qualcomm");
    gpu_name_is("ANGLE (Intel, Intel(R) UHD Graphics 620 (0x00005917) Direct3D11 vs_5_0 ps_5_0, D3D11-27.20.100.8681)", "Google Inc. (Intel)",
                "Intel(R) UHD Graphics 620", "Intel");
    gpu_name_is("Intel(R) Iris(R) Xe Graphics", NULL, "Intel(R) Iris(R) Xe Graphics", "Intel");
    gpu_name_is("ANGLE (NVIDIA, NVIDIA GeForce RTX 3060 (0x00002503) Direct3D11 vs_5_0 ps_5_0, D3D11-31.0.15.3623)", "Google Inc. (NVIDIA)",
                "NVIDIA GeForce RTX 3060", "NVIDIA Corporation");
    gpu_name_is("ANGLE (AMD, AMD Radeon RX 6600 (0x000073FF) Direct3D11 vs_5_0 ps_5_0, D3D11-31.0.21001.45002)", "Google Inc. (AMD)",
                "AMD Radeon RX 6600", "AMD");
    gpu_name_is("ANGLE (Microsoft, Microsoft Basic Render Driver (0x0000008C) Direct3D11 vs_5_0 ps_5_0, D3D11-10.0.26100.1)",
                "Google Inc. (Microsoft)", "Microsoft Basic Render Driver", "Microsoft");
    gpu_name_is("stand-in for OpenGL ES", "Megler", NULL, NULL);
    gpu_name_is("llvmpipe (LLVM 15.0.7, 256 bits)", "Mesa", NULL, NULL);
    gpu_name_is("FD", "freedreno", NULL, NULL);
    gpu_name_is("", NULL, NULL, NULL);

    /* What glGetString's caller is told, through the host's: the same text each time, and the host's for what has no name. */
    mg_gpu_forget();
    g_gpu_renderer = k_x3_angle;
    g_gpu_vendor = "Google Inc. (Qualcomm)";
    a = mg_gpu_told(0x1F01, (const u8 *)k_x3_angle, gpu_get);
    CHECK(a && !strcmp((const char *)a, "Adreno (TM) 530"));
    b = mg_gpu_told(0x1F00, (const u8 *)g_gpu_vendor, gpu_get);
    CHECK(b && !strcmp((const char *)b, "Qualcomm"));
    CHECK(mg_gpu_told(0x1F01, (const u8 *)k_x3_angle, gpu_get) == a && mg_gpu_told(0x1F00, (const u8 *)g_gpu_vendor, gpu_get) == b);
    CHECK(mg_gpu_told(0x1F02, (const u8 *)k_x3_version, gpu_get) == (const u8 *)k_x3_version);
    CHECK(mg_gpu_told(0x8B8C, (const u8 *)k_x3_glsl, gpu_get) == (const u8 *)k_x3_glsl);
    CHECK(mg_gpu_told(0x1F01, NULL, gpu_get) == NULL);
    g_gpu_renderer = "stand-in for OpenGL ES";
    g_gpu_vendor = "Megler";
    CHECK(mg_gpu_told(0x1F01, (const u8 *)g_gpu_renderer, gpu_get) == (const u8 *)g_gpu_renderer);
    CHECK(mg_gpu_told(0x1F00, (const u8 *)g_gpu_vendor, gpu_get) == (const u8 *)g_gpu_vendor);
    /* Mesa's, its vendor asked of the host when the renderer is asked first. */
    g_gpu_renderer = "FD530";
    g_gpu_vendor = "freedreno";
    a = mg_gpu_told(0x1F01, (const u8 *)"FD530", gpu_get);
    CHECK(a && !strcmp((const char *)a, "Adreno (TM) 530"));
    CHECK(!strcmp((const char *)mg_gpu_told(0x1F00, (const u8 *)"freedreno", gpu_get), "Qualcomm"));
    CHECK(!strcmp(mg_gpu_told_egl_vendor("Google Inc. (Qualcomm)"), "Android") && mg_gpu_told_egl_vendor(NULL) == NULL);

    /* The flag gpu-host-name: the host's strings as before. */
    if (data && *data) {
        char flags[600], flag[600];
        FILE *f;
        snprintf(flags, sizeof(flags), "%s/flags", data);
        snprintf(flag, sizeof(flag), "%s/flags/gpu-host-name", data);
        mg_path_mkdirs(flags);
        f = fopen(flag, "w");
        if (f) fclose(f);
        mg_gpu_forget();
        g_gpu_renderer = k_x3_angle;
        g_gpu_vendor = "Google Inc. (Qualcomm)";
        CHECK(mg_gpu_told(0x1F01, (const u8 *)k_x3_angle, gpu_get) == (const u8 *)k_x3_angle);
        CHECK(mg_gpu_told(0x1F00, (const u8 *)g_gpu_vendor, gpu_get) == (const u8 *)g_gpu_vendor);
        CHECK(!strcmp(mg_gpu_told_egl_vendor("Google Inc. (Qualcomm)"), "Google Inc. (Qualcomm)"));
        mg_path_remove(flag, NULL);
        mg_gpu_forget();
        CHECK(!strcmp((const char *)mg_gpu_told(0x1F01, (const u8 *)k_x3_angle, gpu_get), "Adreno (TM) 530"));
    } else {
        say("  (no data folder for the flag gpu-host-name: not tried)");
    }

    /* Whose code: everyone's but Chromium's. */
    CHECK(mg_gpu_told_to_library(NULL) && mg_gpu_told_to_library("libunity.so") && mg_gpu_told_to_library("libgame.so"));
    CHECK(mg_gpu_told_to_library("/data/app/com.gameloft.android.ANMP.GloftA9HM/lib/arm/libAsphalt9.so"));
    CHECK(mg_gpu_told_to_library("libchromaprint.so") && mg_gpu_told_to_library("libchrome_crashpad.so"));
    CHECK(!mg_gpu_told_to_library("libwebviewchromium.so"));
    CHECK(!mg_gpu_told_to_library("/system/app/webview/webview.apk!/lib/armeabi-v7a/libwebviewchromium.so"));
    CHECK(!mg_gpu_told_to_library("libchrome.so") && !mg_gpu_told_to_library("libmonochrome.so") && !mg_gpu_told_to_library("libmonochrome_64.so"));
    g_gpu_renderer = k_x3_angle;
    g_gpu_vendor = "Google Inc. (Qualcomm)";
}


static void test_unlink_open(const char *scratch)
{
    char *dir = mg_sprintf("%s/unlink-open/139141132--updating", scratch);
    char *done = mg_sprintf("%s/unlink-open/139141132", scratch);
    char *path = mg_sprintf("%s/res.zst", dir);
    char *trash = mg_sprintf("%s/unlink-open", scratch);
    char buf[8] = { 0 };
    mg_stat st;
    mg_file *f, *again;
    int err = 0;
    say("a file removed while open goes from its folder at once");
    mg_path_rmdir(done, NULL);
    CHECK(mg_path_mkdirs(dir));
    mg_path_add_trash(trash);
    CHECK(mg_file_write_all(path, "zstd", 4));
    f = mg_file_open(path, MG_O_READ, &err);
    CHECK(f != NULL);
    CHECK(mg_path_remove(path, &err));
    CHECK(!mg_path_stat(path, &st, NULL));                          /* the name is gone */
    again = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_EXCL, &err);
    CHECK(again != NULL);                                           /* and can be made again */
    if (again) mg_file_close(again);
    CHECK(mg_path_remove(path, &err));
    CHECK(mg_path_rename(dir, done, &err));                         /* the folder moves with the first file still open */
    if (f) {
        CHECK_INT(mg_file_pread(f, buf, 4, 0, &err), 4);            /* and that handle reads what the file had */
        CHECK(!memcmp(buf, "zstd", 4));
        mg_file_close(f);
    }
    CHECK(mg_path_stat(done, &st, NULL) && st.is_dir);
    CHECK(mg_path_rmdir(done, &err));                               /* empty: nothing of the file left in it */
    free(dir);
    free(done);
    free(path);
    free(trash);
}

static void test_host(const char *scratch)
{
    u8 *p;
    char *path, *sub;
    mg_file *f;
    mg_stat st;
    mg_thread *t;
    int err = 0;
    u64 t0;
    say("host (%s)", mg_host_name());

    p = (u8 *)mg_mem_reserve(1 << 20);
    CHECK(p != NULL);
    if (p) {
        CHECK(mg_mem_commit(p + 65536, 8192, MG_PROT_RW));
        p[65536] = 0x42;
        p[65536 + 8191] = 0x24;
        CHECK(p[65536] == 0x42 && p[65536 + 4096] == 0);
        CHECK(mg_mem_protect(p + 65536, 4096, MG_PROT_R));
        CHECK(p[65536] == 0x42);
        CHECK(mg_mem_decommit(p + 65536, 8192));
        mg_mem_release(p, 1 << 20);
    }

    /* A section: two views of the same pages at addresses of their own; a view outlives the other and the section's close. */
    {
        mg_section *s = mg_section_create(3 * 65536);
        void *base_a = NULL, *base_b = NULL;
        u8 *a = s ? (u8 *)mg_section_map(s, 0, 3 * 65536, true, &base_a) : NULL;
        u8 *b = s ? (u8 *)mg_section_map(s, 65536, 2 * 65536, false, &base_b) : NULL;
        CHECK(s != NULL && a != NULL && b != NULL && a != b);
        if (a && b) {
            CHECK(a[65536 + 7] == 0);
            a[65536 + 7] = 0x5A;
            a[3 * 65536 - 1] = 0xA5;
            CHECK(b[7] == 0x5A && b[2 * 65536 - 1] == 0xA5);
            mg_section_unmap(base_a, 3 * 65536);
            mg_section_close(s);
            CHECK(b[7] == 0x5A);
            mg_section_unmap(base_b, 2 * 65536 + (size_t)(b - (u8 *)base_b));
        }
    }
    /*
     * A library's code as the loader lays it (ld/mg_ld_text.c): a copy-on-write view of a section, read-execute, and the
     * rest of its image after it, memory of its own. An unpacker asks for both at once, writable, then read-execute again
     * (Ark ReCode's libil2cpp.so, its init function's packer): each call over the two is the access of every page of both,
     * the view's written as copies of their own (the section keeps its bytes). On Windows a range over two allocations was
     * refused whole, the pages were written one fault at a time, and each fault's VirtualQuery walked the rest of the view
     * (96 s for 51 MB on the HP Elite x3).
     */
    {
        enum { VIEW = 2 * 65536, REST = 65536 };
        mg_section *s = mg_section_create(VIEW);
        void *base_w = NULL;
        u8 *w = s ? (u8 *)mg_section_map(s, 0, VIEW, true, &base_w) : NULL, *at = (u8 *)mg_mem_reserve(VIEW + REST), *v = NULL, *rest = NULL;
        CHECK(s != NULL && w != NULL && at != NULL);
        if (w && at) {
            memset(w, 0x11, VIEW);
            mg_mem_release(at, VIEW + REST);
            v = (u8 *)mg_section_map_private(s, 0, VIEW, at);
            rest = v ? (u8 *)mg_mem_reserve_at(at + VIEW, REST) : NULL;
            CHECK(v == at && rest == at + VIEW);
        }
        if (v && rest) {
            CHECK(mg_mem_protect(v, VIEW, MG_PROT_RX));
            CHECK(mg_mem_commit(rest, REST, MG_PROT_RW));
            rest[0] = 0x22;
            CHECK(mg_mem_protect(rest, REST, MG_PROT_RX));
            CHECK(v[0] == 0x11 && v[VIEW - 1] == 0x11);
            /* What is written to the section after the view was made, the view shows (the loader fills a text so): a
               page the view has not written into is the section's. */
            w[100] = 0x77;
            CHECK(v[100] == 0x77);
            /* Writable, over both: every page of each, at once. */
            CHECK(mg_mem_protect(v, VIEW + REST, MG_PROT_RW));
            CHECK(mg_mem_writable(v) == 1 && mg_mem_writable(v + VIEW - 1) == 1 && mg_mem_writable(rest + REST - 1) == 1);
            if (mg_mem_writable(v + VIEW - 1) == 1 && mg_mem_writable(rest) == 1) {
                v[VIEW - 1] = 0x33;
                rest[0] = 0x44;
            }
            /* Read-execute again, over both: written as copies, the section's own pages as they were. */
            CHECK(mg_mem_protect(v, VIEW + REST, MG_PROT_RX));
            CHECK(mg_mem_writable(v) == 0 && mg_mem_writable(rest) == 0);
            CHECK(v[VIEW - 1] == 0x33 && rest[0] == 0x44 && v[0] == 0x11 && w[VIEW - 1] == 0x11);
#if defined(__APPLE__)
            /* (iOS: made its own as it was given write access, every page of it, written or not -- what the section is
               given later is not the view's. Linux and Windows go on showing the section in a page not written.) */
            w[200] = 0x55;
            CHECK(v[100] == 0x77 && v[200] == 0x11);
#endif
        }
        if (rest) mg_mem_release(rest, REST);
        if (v) mg_section_unmap(v, VIEW);
        if (w) mg_section_unmap(base_w, VIEW);
        if (s) mg_section_close(s);
    }
#if defined(__arm__) || defined(_M_ARM)
    /* Code written through one view of a section and run through another, which may be run (mg_section_map_code): a hook's
       two mappings of one memfd (Facebook's). Thumb: movs r0, #42; bx lr. */
    {
        mg_section *s = mg_section_create(65536);
        void *base_w = NULL, *base_x = NULL;
        u16 *w = s ? (u16 *)mg_section_map(s, 0, 65536, true, &base_w) : NULL;
        u8 *x = s ? (u8 *)mg_section_map_code(s, 0, 65536, &base_x) : NULL;
        CHECK(s != NULL && w != NULL && x != NULL);
        if (w && x) {
            w[0] = 0x202A;
            w[1] = 0x4770;
            mg_icache_flush(x, 4);
            CHECK_INT(((int (*)(void))((mg_addr)x | 1))(), 42);
        }
        if (w) mg_section_unmap(base_w, 65536);
        if (x) mg_section_unmap(base_x, 65536 + (size_t)(x - (u8 *)base_x));
        if (s) mg_section_close(s);
    }
#endif

    t0 = mg_time_monotonic_ns();
    mg_sleep_ns(5000000ull);
    CHECK(mg_time_monotonic_ns() - t0 >= 4000000ull);
    CHECK(mg_time_realtime_ns() > 1600000000ull * 1000000000ull);

    g_futex_word = 0;
    t = mg_thread_start(futex_waker, NULL, 0, "waker");
    CHECK(t != NULL);
    while (!g_futex_word) mg_futex_wait(&g_futex_word, 0, 0);
    if (t) mg_thread_join(t);
    CHECK(!mg_futex_wait(&g_futex_word, 1, 2000000ull));       /* nothing wakes it: the time runs out */
    CHECK(mg_futex_wait(&g_futex_word, 0, 2000000ull));        /* the value differs: returns at once */

    sub = mg_sprintf("%s/host/a/b", scratch);
    CHECK(mg_path_mkdirs(sub));
    path = mg_sprintf("%s/file.bin", sub);
    f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f != NULL);
    if (f) {
        char buf[16];
        CHECK_INT(mg_file_write(f, "0123456789", 10, &err), 10);
        mg_file_close(f);
        f = mg_file_open(path, MG_O_READ | MG_O_WRITE, &err);
        CHECK(f != NULL);
        CHECK_INT(mg_file_pread(f, buf, 4, 3, &err), 4);
        CHECK(!memcmp(buf, "3456", 4));
        CHECK_INT(mg_file_read(f, buf, 2, &err), 2);       /* the positioned read left the position alone */
        CHECK(!memcmp(buf, "01", 2));
        CHECK_INT(mg_file_seek(f, -2, 2, &err), 8);
        CHECK_INT(mg_file_read(f, buf, 10, &err), 2);
        CHECK(mg_file_truncate(f, 4, &err));
        CHECK(mg_file_stat(f, &st) && st.size == 4 && !st.is_dir);
        mg_file_close(f);
    }
    CHECK(mg_path_stat(sub, &st, &err) && st.is_dir);
    {
        /* Listing, renaming, and the whole-file helpers. */
        char *other = mg_sprintf("%s/renamed.bin", sub);
        list_seen seen;
        size_t n = 0;
        u8 *all;
        bool dst = false;
        i32 offset = mg_time_utc_offset((i64)(mg_time_realtime_ns() / 1000000000ull), &dst);
        memset(&seen, 0, sizeof(seen));
        CHECK(mg_path_list(sub, list_one, &seen, &err));
        CHECK(seen.count == 1 && seen.files == 1 && !strcmp(seen.last, "file.bin"));
        CHECK(mg_path_rename(path, other, &err));
        CHECK(!mg_path_stat(path, &st, &err) && mg_path_stat(other, &st, &err) && st.size == 4);
        all = mg_file_read_all(other, &n);
        CHECK(all && n == 4 && !memcmp(all, "0123", 4));
        free(all);
        CHECK(mg_file_write_all(path, "back", 4));
        CHECK(mg_path_remove(other, &err));
        free(other);
        CHECK(offset > -16 * 3600 && offset < 16 * 3600);
    }
    {
        /* Paths longer than Win32's MAX_PATH, as an app's own folders and names make them (Instagram's unpacked libraries). */
        char name[121];
        char *top, *deep, *file, *dotted, *moved;
        list_seen seen;
        size_t n = 0;
        u8 *all;
        memset(name, 'n', 120);
        name[120] = 0;
        top = mg_sprintf("%s/host/long-%s", scratch, name);
        deep = mg_sprintf("%s/%s", top, name);
        file = mg_sprintf("%s/lib-%s.so", deep, name);
        dotted = mg_sprintf("%s/./%s/../%s/lib-%s.so", top, name, name, name);
        moved = mg_sprintf("%s/moved.so", deep);
        CHECK(strlen(file) > 300);
        CHECK(mg_path_mkdirs(deep));
        CHECK(mg_file_write_all(file, "long", 4));
        CHECK(mg_path_stat(file, &st, &err) && st.size == 4 && !st.is_dir);
        all = mg_file_read_all(dotted, &n);
        CHECK(all && n == 4 && !memcmp(all, "long", 4));
        free(all);
        memset(&seen, 0, sizeof(seen));
        CHECK(mg_path_list(deep, list_one, &seen, &err) && seen.count == 1 && seen.files == 1);
        CHECK(mg_path_rename(file, moved, &err) && mg_path_stat(moved, &st, &err) && st.size == 4);
        CHECK(mg_path_remove(moved, &err));
        CHECK(mg_path_rmdir(deep, &err) && mg_path_rmdir(top, &err));
        free(top);
        free(deep);
        free(file);
        free(dotted);
        free(moved);
    }
    CHECK(mg_file_open(sub, MG_O_READ, &err) == NULL && err == MG_E_ISDIR);
    CHECK(!mg_path_stat("/no/such/thing/at/all", &st, &err) && err == MG_E_NOENT);
    CHECK(!mg_path_rmdir(sub, &err) && err == MG_E_NOTEMPTY);
    CHECK(mg_path_remove(path, &err));
    CHECK(mg_path_rmdir(sub, &err));
    free(path);
    free(sub);
#if defined(_WIN32)
    {
        /* A DLL of the system's as it lies in memory (megler_dump_module): its image, MZ first, SizeOfImage long. */
        char *img = mg_sprintf("%s/kernel32.img", scratch);
        mg_addr base = 0;
        size_t size = 0, got = 0;
        u8 *bytes;
        CHECK(mg_host_module_dump("kernel32.dll", img, &base, &size) && base && size > 4096);
        bytes = mg_file_read_all(img, &got);
        CHECK(bytes && got == size && bytes[0] == 'M' && bytes[1] == 'Z' && !memcmp(bytes, (const void *)base, 512));
        free(bytes);
        CHECK(mg_path_remove(img, &err));
        free(img);
    }
#endif
}

/* -------------------------------------------------------------------- zip */

/* A ZIP with one stored and one deflated entry, written by hand so the reader is tested against the format, not against itself. */
#ifdef _WIN32
/* (Declared by hand: this file has no windows.h.) */
__declspec(dllimport) void *__stdcall CreateFileA(const char *name, unsigned long access, unsigned long share, void *security,
                                                   unsigned long disposition, unsigned long attributes, void *templ);

/* A file by handle's opener: the file of the path `user`, read, a handle of its own each time. */
static void *open_by_path(void *user) { return CreateFileA((const char *)user, 0x80000000ul, 1ul | 4ul, NULL, 3ul, 0x80ul, NULL); }
#endif

static void test_zip(const char *scratch)
{
    static const u8 stored[] = "stored entry";
    /* "aaaaaaaaaaaaaaaaaaaa" (20 bytes) as a raw deflate stream */
    static const u8 deflated[] = { 0x4B, 0x4C, 0xC4, 0x04, 0x00 };
    u8 zip[512];
    size_t n = 0, cd, i;
    char *path = mg_sprintf("%s/test.zip", scratch), err[80];
    mg_zip z;
    struct { const char *name; const u8 *data; u32 csize, usize, crc; u16 method; u32 offset; } e[2] = {
        { "lib/armeabi-v7a/libone.so", stored, sizeof(stored) - 1, sizeof(stored) - 1, 0, 0, 0 },
        { "assets/a.txt", deflated, sizeof(deflated), 20, 0, 8, 0 },
    };
    say("zip");
    for (i = 0; i < 2; i++) {
        u16 nl = (u16)strlen(e[i].name);
        e[i].offset = (u32)n;
        mg_wr32(zip + n, 0x04034b50u); mg_wr16(zip + n + 4, 20); mg_wr16(zip + n + 6, 0); mg_wr16(zip + n + 8, e[i].method);
        mg_wr32(zip + n + 10, 0); mg_wr32(zip + n + 14, e[i].crc); mg_wr32(zip + n + 18, e[i].csize); mg_wr32(zip + n + 22, e[i].usize);
        mg_wr16(zip + n + 26, nl); mg_wr16(zip + n + 28, 0);
        memcpy(zip + n + 30, e[i].name, nl);
        memcpy(zip + n + 30 + nl, e[i].data, e[i].csize);
        n += 30 + nl + e[i].csize;
    }
    cd = n;
    for (i = 0; i < 2; i++) {
        u16 nl = (u16)strlen(e[i].name);
        memset(zip + n, 0, 46);
        mg_wr32(zip + n, 0x02014b50u); mg_wr16(zip + n + 10, e[i].method); mg_wr32(zip + n + 20, e[i].csize);
        mg_wr32(zip + n + 24, e[i].usize); mg_wr16(zip + n + 28, nl); mg_wr32(zip + n + 42, e[i].offset);
        memcpy(zip + n + 46, e[i].name, nl);
        n += 46 + nl;
    }
    memset(zip + n, 0, 22);
    mg_wr32(zip + n, 0x06054b50u); mg_wr16(zip + n + 8, 2); mg_wr16(zip + n + 10, 2); mg_wr32(zip + n + 12, (u32)(n - cd)); mg_wr32(zip + n + 16, (u32)cd);
    n += 22;
    CHECK(mg_file_write_all(path, zip, n));
    CHECK(mg_zip_open(&z, path, err, sizeof(err)));
    if (z.count) {
        const mg_zip_entry *a = mg_zip_find(&z, "assets/a.txt"), *s = mg_zip_find(&z, "lib/armeabi-v7a/libone.so");
        size_t size = 0;
        u8 *data;
        CHECK_INT(z.count, 2);
        CHECK(a && s && !mg_zip_find(&z, "assets/b.txt"));
        if (a && s) {
            {
                u64 at = 0;
                char back[sizeof(stored)];
                memset(back, 0, sizeof(back));
                CHECK(mg_zip_stored_at(&z, s, &at) && mg_zip_pread(&z, at, back, sizeof(stored) - 1) && !memcmp(back, stored, sizeof(stored) - 1));
                CHECK(!mg_zip_stored_at(&z, a, &at));
                CHECK(!mg_zip_pread(&z, z.size - 2, back, 4));       /* past the end of the file */
            }
            data = mg_zip_read(&z, a, 1000, &size);
            CHECK(data && size == 20 && data[0] == 'a' && data[19] == 'a');
            free(data);
            CHECK(!mg_zip_read(&z, a, 10, &size));          /* over the caller's limit */
        }
        mg_zip_close(&z);
    }
#ifdef _WIN32
    /* The same archive as a file by handle (mg_host.h), as the shell gives the core one the user picked: under a path
       where nothing is, each open a handle of its own. */
    {
        static const char alias[] = "C:/nowhere-at-all/Picked.APK";
        mg_file *f1, *f2;
        u8 a4[4], b4[4];
        int ferr = 0;
        say("zip: a file by handle");
        CHECK(mg_file_by_handle("c:\\NOWHERE-at-all\\picked.apk", open_by_path, path));
        CHECK(mg_zip_open(&z, alias, err, sizeof(err)) && z.count == 2 && mg_zip_find(&z, "assets/a.txt") != NULL);
        if (z.count) mg_zip_close(&z);
        f1 = mg_file_open(alias, MG_O_READ, &ferr);
        f2 = mg_file_open(alias, MG_O_READ, &ferr);
        CHECK(f1 && f2 && f1 != f2);
        if (f1 && f2) {
            CHECK(mg_file_read(f1, a4, 4, &ferr) == 4 && !memcmp(a4, "PK\3\4", 4));
            CHECK(mg_file_read(f2, b4, 4, &ferr) == 4 && !memcmp(b4, "PK\3\4", 4));   /* a position of its own */
        }
        mg_file_close(f1);
        mg_file_close(f2);
        CHECK(!mg_file_open(alias, MG_O_READ | MG_O_WRITE, &ferr));   /* never written to */
        CHECK(mg_file_by_handle(alias, NULL, NULL));
        CHECK(!mg_file_open(alias, MG_O_READ, &ferr));
    }
#endif
    /* Damaged archives are refused, not followed. */
    mg_wr32(zip + n - 22 + 16, 0x7FFFFFF0u);
    CHECK(mg_file_write_all(path, zip, n));
    CHECK(!mg_zip_open(&z, path, err, sizeof(err)));
    CHECK(mg_file_write_all(path, "not a zip at all, just text", 27));
    CHECK(!mg_zip_open(&z, path, err, sizeof(err)));
    mg_path_remove(path, NULL);
    free(path);
}

/* --------------------------------------------------- an app's libraries placed */

/* An APK of stored entries, each with its CRC-32, as an app's carries its libraries. False when it cannot be written. */
static bool stored_apk(const char *path, const char *const *names, const u8 *const *data, const u32 *sizes, int n)
{
    size_t cap = 256, at = 0, cd;
    u32 offsets[16];
    u8 *z;
    int i;
    bool ok;
    for (i = 0; i < n; i++) cap += 2 * (46 + strlen(names[i])) + sizes[i];
    z = (u8 *)mg_alloc(cap);
    for (i = 0; i < n && i < 16; i++) {
        u16 nl = (u16)strlen(names[i]);
        u32 crc = (u32)crc32(crc32(0L, Z_NULL, 0), data[i], (uInt)sizes[i]);
        offsets[i] = (u32)at;
        mg_wr32(z + at, 0x04034b50u); mg_wr16(z + at + 4, 20); mg_wr16(z + at + 6, 0); mg_wr16(z + at + 8, 0);
        mg_wr32(z + at + 10, 0); mg_wr32(z + at + 14, crc); mg_wr32(z + at + 18, sizes[i]); mg_wr32(z + at + 22, sizes[i]);
        mg_wr16(z + at + 26, nl); mg_wr16(z + at + 28, 0);
        memcpy(z + at + 30, names[i], nl);
        memcpy(z + at + 30 + nl, data[i], sizes[i]);
        at += 30 + nl + sizes[i];
    }
    cd = at;
    for (i = 0; i < n && i < 16; i++) {
        u16 nl = (u16)strlen(names[i]);
        memset(z + at, 0, 46);
        mg_wr32(z + at, 0x02014b50u); mg_wr16(z + at + 4, 20); mg_wr16(z + at + 6, 20);
        mg_wr32(z + at + 16, (u32)crc32(crc32(0L, Z_NULL, 0), data[i], (uInt)sizes[i]));
        mg_wr32(z + at + 20, sizes[i]); mg_wr32(z + at + 24, sizes[i]); mg_wr16(z + at + 28, nl); mg_wr32(z + at + 42, offsets[i]);
        memcpy(z + at + 46, names[i], nl);
        at += 46 + nl;
    }
    memset(z + at, 0, 22);
    mg_wr32(z + at, 0x06054b50u); mg_wr16(z + at + 8, (u16)n); mg_wr16(z + at + 10, (u16)n); mg_wr32(z + at + 12, (u32)(at - cd)); mg_wr32(z + at + 16, (u32)cd);
    at += 22;
    ok = mg_file_write_all(path, z, at);
    free(z);
    return ok;
}

/* Whether a file holds exactly these bytes. */
static bool file_is(const char *dir, const char *name, const u8 *data, size_t size)
{
    char *path = mg_sprintf("%s/%s", dir, name);
    size_t n = 0;
    u8 *got = mg_file_read_all(path, &n);
    bool same = got && n == size && !memcmp(got, data, size);
    free(got);
    free(path);
    return same;
}

static bool file_there(const char *dir, const char *name)
{
    char *path = mg_sprintf("%s/%s", dir, name);
    mg_stat st;
    bool there = mg_path_stat(path, &st, NULL);
    free(path);
    return there;
}

/* The names of a folder's files, sorted and joined by spaces. */
typedef struct names_listed {
    char names[16][64];
    int n;
} names_listed;

static MG_HOSTCB void name_listed(const char *name, bool is_dir, void *user)
{
    names_listed *l = (names_listed *)user;
    if (!is_dir && l->n < 16) mg_strlcpy(l->names[l->n++], name, sizeof(l->names[0]));
}

/* A folder's files removed (its folders left): what a run before this one left. */
static void folder_emptied(const char *dir)
{
    names_listed l;
    int i;
    memset(&l, 0, sizeof(l));
    mg_path_list(dir, name_listed, &l, NULL);
    for (i = 0; i < l.n; i++) {
        char *path = mg_sprintf("%s/%s", dir, l.names[i]);
        mg_path_remove(path, NULL);
        free(path);
    }
}

static void folder_files(const char *dir, char *out, size_t cap)
{
    names_listed l;
    int i, k;
    memset(&l, 0, sizeof(l));
    mg_path_list(dir, name_listed, &l, NULL);
    for (i = 1; i < l.n; i++)
        for (k = i; k > 0 && strcmp(l.names[k - 1], l.names[k]) > 0; k--) {
            char t[64];
            memcpy(t, l.names[k], sizeof(t));
            memcpy(l.names[k], l.names[k - 1], sizeof(t));
            memcpy(l.names[k - 1], t, sizeof(t));
        }
    out[0] = 0;
    for (i = 0; i < l.n; i++) {
        size_t used = strlen(out);
        snprintf(out + used, cap - used, "%s%s", i ? " " : "", l.names[i]);
    }
}

/*
 * An app's libraries as files of their own in its library folder (ld/mg_ld_place.c, ApplicationInfo.nativeLibraryDir), across
 * an update, as Android's installer leaves the folder. Up to 0.1.0.685 a file was written only when it was not there or not of
 * the entry's size: an update whose library kept its size kept the old file, and a library the update dropped stayed. TikTok
 * Lite 47.7.4 moved libnpth.so out of its APK into an archive it unpacks itself and loads by its path; the older version's
 * still in the folder was found by its name and loaded instead, its natives not the new Java's, and the app ended at its start.
 */
static void test_place_libs(const char *scratch)
{
    enum { A = 96, B = 120, GONE = 50, NEW = 40, SPLIT_A = 70, CASE = 30 };
    static u8 a1[A], a2[A], b[B], gone[GONE], fresh[NEW], split_a[SPLIT_A], casey[CASE], junk[B];
    char *dir = mg_sprintf("%s/place/data/lib", scratch), *index = mg_sprintf("%s/place/megler/lib-index/megler.test.place", scratch);
    char *base1 = mg_sprintf("%s/place/base1.apk", scratch), *base2 = mg_sprintf("%s/place/base2.apk", scratch), *split1 = mg_sprintf("%s/place/split1.apk", scratch);
    char *notes = mg_sprintf("%s/notes.txt", dir), *odd_case = mg_sprintf("%s/libCase.so", dir), listed[400], err[160];
    const char *names1[] = { "AndroidManifest.xml", "lib/armeabi-v7a/liba.so", "lib/armeabi-v7a/libb.so", "lib/armeabi-v7a/libgone.so",
                             "lib/armeabi-v7a/sub/libnested.so", "lib/armeabi-v7a/readme.txt", "lib/x86/libx.so", "lib/armeabi-v7a/libcase.so" };
    const u8 *data1[] = { a1, a1, b, gone, b, b, b, casey };
    const u32 sizes1[] = { 8, A, B, GONE, B, 10, B, CASE };
    const char *names2[] = { "lib/armeabi-v7a/liba.so", "lib/armeabi-v7a/libb.so", "lib/armeabi-v7a/libnew.so", "lib/armeabi-v7a/libcase.so" };
    const u8 *data2[] = { a2, b, fresh, casey };
    const u32 sizes2[] = { A, B, NEW, CASE };
    const char *names_split[] = { "lib/armeabi-v7a/liba.so" };
    const u8 *data_split[] = { split_a };
    const u32 sizes_split[] = { SPLIT_A };
    mg_zip z1, z2, zs;
    const mg_zip *apks[2];
    mg_ld_placed p;
    int i;
    say("an app's libraries placed as files, across an update");
    for (i = 0; i < A; i++) a1[i] = a2[i] = (u8)(i * 7 + 1);
    a2[A / 2] ^= 0x5A;                     /* the update's liba.so: of the same size, one byte other */
    for (i = 0; i < B; i++) b[i] = (u8)(i * 3 + 2), junk[i] = (u8)(0xA5 ^ i);
    for (i = 0; i < GONE; i++) gone[i] = (u8)(0x40 + i);
    for (i = 0; i < NEW; i++) fresh[i] = (u8)(0x90 + i);
    for (i = 0; i < SPLIT_A; i++) split_a[i] = (u8)(0xC0 + i);
    for (i = 0; i < CASE; i++) casey[i] = (u8)(0x20 + i);
    memset(&z1, 0, sizeof(z1));
    memset(&z2, 0, sizeof(z2));
    memset(&zs, 0, sizeof(zs));
    mg_path_mkdirs(dir);
    folder_emptied(dir);
    mg_path_remove(index, NULL);
    CHECK(stored_apk(base1, names1, data1, sizes1, 8) && stored_apk(base2, names2, data2, sizes2, 4) && stored_apk(split1, names_split, data_split, sizes_split, 1));
    if (!mg_zip_open(&z1, base1, err, sizeof(err)) || !mg_zip_open(&z2, base2, err, sizeof(err)) || !mg_zip_open(&zs, split1, err, sizeof(err))) {
        say("  the test's APKs do not open: %s", err);
        CHECK(false);
        goto done;
    }
    /* What is no library of the app's stays: a file of another kind, and a folder. A library under another case of a name is an older one. */
    CHECK(mg_file_write_all(notes, "the app's own", 13) && mg_file_write_all(odd_case, "an older libcase", 16));

    /* The first install: the base's libraries (its liba.so, not the split's after it), none of another ABI or folder. */
    apks[0] = &z1;
    apks[1] = &zs;
    CHECK(mg_ld_place_libs(apks, 2, "armeabi-v7a", dir, index, &p));
    folder_files(dir, listed, sizeof(listed));
    say("  installed: %d libraries, %d written, %d summed, %d removed (%s); the folder: %s", p.libs, p.written, p.summed, p.removed, p.removed_names, listed);
    CHECK(p.libs == 4 && p.written == 4 && p.summed == 0 && p.removed == 1 && !strcmp(p.removed_names, "libCase.so"));
    CHECK(!strcmp(listed, "liba.so libb.so libcase.so libgone.so notes.txt"));
    CHECK(file_is(dir, "liba.so", a1, A) && file_is(dir, "libb.so", b, B) && file_is(dir, "libgone.so", gone, GONE) && file_is(dir, "libcase.so", casey, CASE));

    /* Started again: nothing written, nothing read -- the index and the APK's central directory say so. */
    CHECK(mg_ld_place_libs(apks, 2, "armeabi-v7a", dir, index, &p));
    CHECK(p.libs == 4 && p.written == 0 && p.summed == 0 && p.removed == 0 && p.failed == 0);

    /* The update: liba.so of the same size and other bytes, written; libgone.so, which it has not, removed; libnew.so written. */
    apks[0] = &z2;
    CHECK(mg_ld_place_libs(apks, 1, "armeabi-v7a", dir, index, &p));
    folder_files(dir, listed, sizeof(listed));
    say("  updated: %d libraries, %d written, %d summed, %d removed (%s); the folder: %s", p.libs, p.written, p.summed, p.removed, p.removed_names, listed);
    CHECK(p.libs == 4 && p.written == 2 && p.summed == 0 && p.removed == 1 && !strcmp(p.removed_names, "libgone.so"));
    CHECK(!strcmp(listed, "liba.so libb.so libcase.so libnew.so notes.txt"));
    CHECK(file_is(dir, "liba.so", a2, A) && file_is(dir, "libnew.so", fresh, NEW) && !file_there(dir, "libgone.so"));

    /* With no index (Megler's of before it, or lost): files of the entries' sizes are summed once, and only the one that differs
       -- of the old rule's kind, of the right size and other bytes -- is written. */
    CHECK(mg_path_remove(index, NULL));
    {
        char *bpath = mg_sprintf("%s/libb.so", dir);
        CHECK(mg_file_write_all(bpath, junk, B));
        free(bpath);
    }
    CHECK(mg_ld_place_libs(apks, 1, "armeabi-v7a", dir, index, &p));
    say("  no index: %d written, %d summed", p.written, p.summed);
    CHECK(p.written == 1 && p.summed == 4 && p.removed == 0 && file_is(dir, "libb.so", b, B));
    CHECK(mg_ld_place_libs(apks, 1, "armeabi-v7a", dir, index, &p));
    CHECK(p.written == 0 && p.summed == 0);

    /* An index that is no index of these: read as none. */
    CHECK(mg_file_write_all(index, "something else\n00000000 96 liba.so\n", 35));
    CHECK(mg_ld_place_libs(apks, 1, "armeabi-v7a", dir, index, &p));
    CHECK(p.written == 0 && p.summed == 4);

    /* An update with no native code at all: every library goes, the app's own file stays. */
    CHECK(mg_ld_place_libs(apks, 1, NULL, dir, index, &p));
    folder_files(dir, listed, sizeof(listed));
    say("  no libraries: %d removed (%s); the folder: %s", p.removed, p.removed_names, listed);
    CHECK(p.libs == 0 && p.removed == 4 && !strcmp(listed, "notes.txt"));
done:
    if (z1.count) mg_zip_close(&z1);
    if (z2.count) mg_zip_close(&z2);
    if (zs.count) mg_zip_close(&zs);
    free(dir);
    free(index);
    free(base1);
    free(base2);
    free(split1);
    free(notes);
    free(odd_case);
}

/* ------------------------------------------------------------- guest code */

/* ------------------------------------------------------------------ input */

/*
 * An app's thread waits on a looper for its input queue, and what the looper
 * says must be true: something to read exactly while events are queued. Said
 * while there are none, an app that polls without waiting (every game, each
 * frame) goes round its event loop for ever and never draws: that was seen on
 * a phone, where touches arrive from another thread on another core. So one
 * thread touches as fast as it can here while another takes the events the
 * way an app does, and at the end the looper must have nothing to say.
 */
static struct {
    mg_input_queue *queue;
    volatile i32 downs, ups, stop, idle_wakes;
    int left_readable;
} G_INPUT;

static MG_HOSTCB void input_taker(void *arg)
{
    void *(*prepare)(int) = (void *(*)(int))mg_bionic_find("ALooper_prepare");
    void (*attach)(mg_input_queue *, void *, int, mg_addr, void *) = (void (*)(mg_input_queue *, void *, int, mg_addr, void *))mg_bionic_find("AInputQueue_attachLooper");
    void (*detach)(mg_input_queue *) = (void (*)(mg_input_queue *))mg_bionic_find("AInputQueue_detachLooper");
    int (*poll_all)(int, int *, int *, void **) = (int (*)(int, int *, int *, void **))mg_bionic_find("ALooper_pollAll");
    int (*get)(mg_input_queue *, void **) = (int (*)(mg_input_queue *, void **))mg_bionic_find("AInputQueue_getEvent");
    void (*finish)(mg_input_queue *, void *, int) = (void (*)(mg_input_queue *, void *, int))mg_bionic_find("AInputQueue_finishEvent");
    int (*action_of)(const void *) = (int (*)(const void *))mg_bionic_find("AMotionEvent_getAction");
    int rounds = 0, ident;
    (void)arg;
    attach(G_INPUT.queue, prepare(0), 2, 0, NULL);
    /* Without waiting, as a game's loop polls between frames; and a few rounds more once told to stop, to take what is left. */
    while (rounds < 3) {
        void *event;
        int taken = 0;
        ident = poll_all(0, NULL, NULL, NULL);
        if (ident == 2) {
            while (get(G_INPUT.queue, &event) >= 0) {
                int action = action_of(event) & 0xFF;
                if (action == 0 || action == 5) mg_atomic_add(&G_INPUT.downs, 1);
                if (action == 1 || action == 6) mg_atomic_add(&G_INPUT.ups, 1);
                finish(G_INPUT.queue, event, 1);
                taken++;
            }
            if (!taken) mg_atomic_add(&G_INPUT.idle_wakes, 1);
        }
        if (G_INPUT.stop && !taken) rounds++;
    }
    /* Everything has been taken: the looper must say so. */
    G_INPUT.left_readable = poll_all(0, NULL, NULL, NULL) == 2;
    detach(G_INPUT.queue);
}

/* A DXT5 block back to sixteen RGBA pixels, by the format's definition. */
static void dxt5_decode(const u8 *b, u8 out[16][4])
{
    u32 a[8], c0 = (u32)b[8] | ((u32)b[9] << 8), c1 = (u32)b[10] | ((u32)b[11] << 8), bits = mg_rd32(b + 12);
    u8 pal[4][3];
    u64 abits = 0;
    int i, k;
    a[0] = b[0];
    a[1] = b[1];
    for (i = 2; i < 8; i++) a[i] = a[0] > a[1] ? ((8 - i) * a[0] + (i - 1) * a[1]) / 7 : i < 6 ? ((6 - i) * a[0] + (i - 1) * a[1]) / 5 : i == 6 ? 0 : 255;
    for (i = 0; i < 6; i++) abits |= (u64)b[2 + i] << (8 * i);
    for (k = 0; k < 2; k++) {
        u32 c = k ? c1 : c0, r = (c >> 11) & 31, g = (c >> 5) & 63, bl = c & 31;
        pal[k][0] = (u8)((r << 3) | (r >> 2));
        pal[k][1] = (u8)((g << 2) | (g >> 4));
        pal[k][2] = (u8)((bl << 3) | (bl >> 2));
    }
    for (k = 0; k < 3; k++) {
        pal[2][k] = (u8)((2 * pal[0][k] + pal[1][k]) / 3);
        pal[3][k] = (u8)((pal[0][k] + 2 * pal[1][k]) / 3);
    }
    for (i = 0; i < 16; i++) {
        memcpy(out[i], pal[(bits >> (2 * i)) & 3], 3);
        out[i][3] = (u8)a[(abits >> (3 * i)) & 7];
    }
}

static int far_apart(int a, int b) { return a > b ? a - b : b - a; }

/* A stand-in for the few OpenGL functions mg_gltex.c's ETC path calls: what the last upload or storage was given. */
static struct {
    u32 internal;
    i32 level, w, h, size;
    u8 first[16];
    bool data;
} g_tex_got;
static const char *g_tex_ext;

static void tex_got(u32 internal, i32 level, i32 w, i32 h, i32 size, const void *data)
{
    memset(&g_tex_got, 0, sizeof(g_tex_got));
    g_tex_got.internal = internal;
    g_tex_got.level = level;
    g_tex_got.w = w;
    g_tex_got.h = h;
    g_tex_got.size = size;
    g_tex_got.data = data != NULL;
    if (data && size > 0) memcpy(g_tex_got.first, data, size < 16 ? (size_t)size : 16);
}
static void f_compressed_2d(u32 t, i32 level, u32 internal, i32 w, i32 h, i32 border, i32 size, const void *data) { (void)t; (void)border; tex_got(internal, level, w, h, size, data); }
static void f_compressed_sub_2d(u32 t, i32 level, i32 x, i32 y, i32 w, i32 h, u32 format, i32 size, const void *data) { (void)t; (void)x; (void)y; tex_got(format, level, w, h, size, data); }
static void f_rb_storage(u32 target, u32 internal, i32 w, i32 h)
{
    (void)target;
    (void)internal;
    (void)w;
    (void)h;
}

static void f_storage_2d(u32 t, i32 levels, u32 internal, i32 w, i32 h) { (void)t; tex_got(internal, levels, w, h, 0, NULL); }
static void f_bind_texture(u32 t, u32 name) { (void)t; (void)name; }
static void f_delete_textures(i32 n, const u32 *names) { (void)n; (void)names; }
static const u8 *f_get_string(u32 name) { return name == 0x1F03 ? (const u8 *)g_tex_ext : NULL; }
static void *f_tex_resolve(const char *name)
{
    if (!strcmp(name, "glCompressedTexSubImage2D")) return (void *)f_compressed_sub_2d;
    if (!strcmp(name, "glBindTexture")) return (void *)f_bind_texture;
    if (!strcmp(name, "glGetString")) return (void *)f_get_string;
    if (!strcmp(name, "glTexStorage2D")) return (void *)f_storage_2d;
    if (!strcmp(name, "glCompressedTexImage2D")) return (void *)f_compressed_2d;
    return NULL;
}

/*
 * ETC textures given to ANGLE in a format Direct3D has (mg_gltex.c). The decoder of RGBA8 ETC2 EAC blocks against ANGLE's
 * own (image_util/loadimage_etc.cpp, LoadETC2RGBA8ToRGBA8, built apart over the same 65536 blocks of a xorshift's bytes:
 * every mode -- individual, differential, T, H, planar -- and every EAC table comes up): the FNV-1a hash of all the pixels.
 * A block packed again is the DXT5 of what it decodes to. Then the uploads, through the wrappers, over a stand-in that
 * says what it was given: RGBA8 ETC2 EAC as DXT5, its blocks transcoded, at the first level and the next; ETC2 RGB8 as
 * ANGLE's lossy-decode format, the data as it was; a texture whose base level is not whole blocks as the app gave it, all
 * its levels; storage of sRGB RGBA8 ETC2 EAC as sRGB DXT5 and a part of a level uploaded into it so; without ANGLE's
 * lossy decoding, the RGB ones as they are. And what the textures held come to: the levels made as ANGLE keeps them (four
 * bytes a pixel for the ETC it decodes), a texture's storage, less a texture deleted. And the RGB decoders (ETC2 RGB8, its
 * punch-through kind) against ANGLE's own (LoadETC2RGB8ToRGBA8, LoadETC2RGB8A1ToRGBA8, the same way); a level halved, the
 * encoding of the mean of its decoding; and textures from 1024 pixels a side given at half their size: storage, with a
 * level fewer, a part of a level on whole blocks of the half and one that is not (not given), two levels, and a texture
 * of 512 left whole.
 */
static void test_etc(void)
{
    typedef void (*compressed_fn)(u32, i32, u32, i32, i32, i32, i32, const void *);
    typedef void (*sub_fn)(u32, i32, i32, i32, i32, i32, u32, i32, const void *);
    typedef void (*storage_fn)(u32, i32, u32, i32, i32);
    typedef void (*bind_fn)(u32, u32);
    typedef void (*delete_fn)(i32, const u32 *);
    u32 s = 0x12345678u, hash = 2166136261u;
    u8 block[64], px[16][4], packed[64], again[16];
    char report[600];
    compressed_fn compressed;
    sub_fn sub;
    storage_fn storage;
    bind_fn bind;
    delete_fn del;
    u32 eight = 8;
    int n, i;
    say("textures: ETC2 given to ANGLE as BC1 and DXT5");
    for (n = 0; n < 65536; n++) {
        for (i = 0; i < 16; i++) {
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            block[i] = (u8)(s >> 24);
        }
        mg_gltex_etc2_eac_decode(block, px);
        for (i = 0; i < 64; i++) {
            hash ^= ((const u8 *)px)[i];
            hash *= 16777619u;
        }
    }
    CHECK_INT((long long)hash, 0x4e25546fLL);
    /* Four blocks to upload (an 8x8 level): the last random ones and three more. */
    for (i = 16; i < 64; i++) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        block[i] = (u8)(s >> 24);
    }
    mg_gltex_etc2_eac_to_dxt5(block, 4, packed);
    mg_gltex_etc2_eac_decode(block + 16, px);
    mg_gltex_dxt5((const u8 *)px, 4, 4, 16, again);
    CHECK(!memcmp(packed + 16, again, 16));

    mg_gltex_reset();
    mg_gltex_set_etc_native(0);
    g_tex_ext = "GL_EXT_texture_compression_s3tc GL_EXT_texture_compression_s3tc_srgb GL_ANGLE_lossy_etc_decode";
    mg_gltex_set_host(f_tex_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    sub = (sub_fn)mg_gltex_wrap("glCompressedTexSubImage2D", (void *)f_compressed_sub_2d);
    storage = (storage_fn)mg_gltex_wrap("glTexStorage2D", (void *)f_storage_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    CHECK(compressed != (compressed_fn)f_compressed_2d && sub != (sub_fn)f_compressed_sub_2d && storage != (storage_fn)f_storage_2d);
    bind(0x0DE1, 5);
    compressed(0x0DE1, 0, 0x9278, 8, 8, 0, 64, block);
    CHECK(g_tex_got.internal == 0x83F3 && g_tex_got.size == 64 && !memcmp(g_tex_got.first, packed, 16));
    compressed(0x0DE1, 1, 0x9278, 4, 4, 0, 16, block);
    CHECK(g_tex_got.internal == 0x83F3 && g_tex_got.level == 1 && !memcmp(g_tex_got.first, packed, 16));
    bind(0x0DE1, 6);
    compressed(0x0DE1, 0, 0x9274, 8, 8, 0, 32, block);
    CHECK(g_tex_got.internal == 0x9695 && !memcmp(g_tex_got.first, block, 16));
    bind(0x0DE1, 7);
    compressed(0x0DE1, 0, 0x9278, 6, 6, 0, 64, block);
    CHECK(g_tex_got.internal == 0x9278 && !memcmp(g_tex_got.first, block, 16));
    compressed(0x0DE1, 1, 0x9278, 3, 3, 0, 16, block);
    CHECK(g_tex_got.internal == 0x9278);
    bind(0x0DE1, 8);
    storage(0x0DE1, 4, 0x9279, 16, 16);
    CHECK(g_tex_got.internal == 0x8C4F);
    sub(0x0DE1, 0, 4, 4, 8, 8, 0x9279, 64, block);
    CHECK(g_tex_got.internal == 0x8C4F && !memcmp(g_tex_got.first, packed, 16));
    mg_gltex_report(report, sizeof(report));
    CHECK(strstr(report, "ETC2/EAC in 6 (0 MB of it in 4 given to ANGLE as BC1 or DXT5") != NULL);
    /* Held: 64 + 16 (texture 5), 32 (6), 256 + 64 (7, decoded by ANGLE), 352 (8's storage); and without 8 once it is deleted. */
    CHECK_INT((long)mg_gltex_held_bytes(), 784);
    del = (delete_fn)mg_gltex_wrap("glDeleteTextures", (void *)f_delete_textures);
    del(1, &eight);
    CHECK_INT((long)mg_gltex_held_bytes(), 432);
    /* The last allocations, said with a GL_OUT_OF_MEMORY (mg_gltex_recent): a renderbuffer of the screen's size after the storage above, the newest first. */
    {
        typedef void (*rb_fn)(u32, u32, i32, i32);
        rb_fn rb = (rb_fn)mg_gltex_wrap("glRenderbufferStorage", (void *)f_rb_storage);
        CHECK(rb != (rb_fn)f_rb_storage);
        rb(0x8D41, 0x8058, 1440, 2560);
        mg_gltex_recent(report, sizeof(report));
        CHECK(strstr(report, "a renderbuffer 1440x2560 of 0x8058, a texture 16x16 of 0x9279") == report);
    }

    /* The RGB decoders against ANGLE's own over 65536 eight-byte blocks each: ETC2 RGB8 and its punch-through kind. */
    {
        static const struct { u32 format, hash; } k_ref[] = { { 0x9274, 0x52d1ffa6u }, { 0x9276, 0x2877c191u } };
        int r;
        for (r = 0; r < 2; r++) {
            u32 hs = 0x12345678u, h = 2166136261u;
            for (n = 0; n < 65536; n++) {
                for (i = 0; i < 8; i++) {
                    hs ^= hs << 13;
                    hs ^= hs >> 17;
                    hs ^= hs << 5;
                    again[i] = (u8)(hs >> 24);
                }
                mg_gltex_etc_decode(k_ref[r].format, again, px);
                for (i = 0; i < 64; i++) {
                    h ^= ((const u8 *)px)[i];
                    h *= 16777619u;
                }
            }
            CHECK_INT((long)h, (long)k_ref[r].hash);
        }
    }
    /* A level halved is the DXT5 (with alpha) or BC1 (without) of the mean of each 2x2 of what it decodes to. */
    {
        u8 big[8 * 8 * 4], small[4 * 4 * 4], want[16], got[16];
        int f, bx, by, x, y, k;
        for (f = 0; f < 2; f++) {
            u32 format = f ? 0x9274 : 0x9278, bytes = f ? 8 : 16;
            for (by = 0; by < 2; by++)
                for (bx = 0; bx < 2; bx++) {
                    mg_gltex_etc_decode(format, block + (by * 2 + bx) * bytes, px);
                    for (y = 0; y < 4; y++) memcpy(big + ((by * 4 + y) * 8 + bx * 4) * 4, px[y * 4], 16);
                }
            for (y = 0; y < 4; y++)
                for (x = 0; x < 4; x++)
                    for (k = 0; k < 4; k++)
                        small[(y * 4 + x) * 4 + k] = (u8)((big[((2 * y) * 8 + 2 * x) * 4 + k] + big[((2 * y) * 8 + 2 * x + 1) * 4 + k] +
                                                           big[((2 * y + 1) * 8 + 2 * x) * 4 + k] + big[((2 * y + 1) * 8 + 2 * x + 1) * 4 + k] + 2) / 4);
            if (f) mg_gltex_bc1(small, 4, 4, 16, want);
            else mg_gltex_dxt5(small, 4, 4, 16, want);
            CHECK(mg_gltex_etc_halve(format, block, 8, 8, got) == (f ? 8u : 16u) && !memcmp(got, want, f ? 8 : 16));
        }
    }

    /* Textures from 1024 pixels a side, halved: storage, a part of a level, a level and the next, and one below the size left whole. */
    {
        u8 *level = (u8 *)malloc(1024 * 1024);
        u8 sub_px[256];
        if (level) {
            for (i = 0; i < 1024 * 1024; i++) level[i] = block[i & 63];
            memcpy(sub_px, level, sizeof(sub_px));
            bind(0x0DE1, 11);
            storage(0x0DE1, 11, 0x9278, 1024, 1024);
            CHECK(g_tex_got.internal == 0x83F3 && g_tex_got.w == 512 && g_tex_got.h == 512 && g_tex_got.level == 10);
            sub(0x0DE1, 0, 0, 0, 16, 16, 0x9278, 256, sub_px);
            CHECK(g_tex_got.internal == 0x83F3 && g_tex_got.w == 8 && g_tex_got.h == 8 && g_tex_got.size == 64);
            g_tex_got.internal = 0;
            sub(0x0DE1, 0, 4, 0, 16, 16, 0x9278, 256, sub_px);
            CHECK(g_tex_got.internal == 0);
            bind(0x0DE1, 12);
            compressed(0x0DE1, 0, 0x9274, 1024, 512, 0, 1024 * 512 / 2, level);
            CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.w == 512 && g_tex_got.h == 256 && g_tex_got.size == 512 * 256 / 2 && g_tex_got.data);
            compressed(0x0DE1, 1, 0x9274, 512, 256, 0, 512 * 256 / 2, level);
            CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.level == 1 && g_tex_got.w == 256 && g_tex_got.h == 128 && g_tex_got.size == 256 * 128 / 2);
            bind(0x0DE1, 13);
            compressed(0x0DE1, 0, 0x9278, 512, 512, 0, 512 * 512, level);
            CHECK(g_tex_got.internal == 0x83F3 && g_tex_got.w == 512 && g_tex_got.h == 512);
            mg_gltex_report(report, sizeof(report));
            CHECK(strstr(report, "halved: 3, ") != NULL);
            free(level);
        }
    }

    mg_gltex_reset();
    g_tex_ext = "GL_EXT_texture_compression_s3tc";
    mg_gltex_set_host(f_tex_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    bind(0x0DE1, 9);
    compressed(0x0DE1, 0, 0x9274, 8, 8, 0, 32, block);
    CHECK(g_tex_got.internal == 0x9274);
    bind(0x0DE1, 10);
    compressed(0x0DE1, 0, 0x9278, 8, 8, 0, 64, block);
    CHECK(g_tex_got.internal == 0x83F3);

    /* On Mesa's freedreno, which samples ETC itself: RGBA8 ETC2 EAC as the app gave it, not packed again as DXT5; a large one still halved. */
    mg_gltex_reset();
    mg_gltex_set_etc_native(1);
    g_tex_ext = "GL_EXT_texture_compression_s3tc GL_EXT_texture_compression_s3tc_srgb";
    mg_gltex_set_host(f_tex_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    bind(0x0DE1, 14);
    compressed(0x0DE1, 0, 0x9278, 8, 8, 0, 64, block);
    CHECK(g_tex_got.internal == 0x9278 && g_tex_got.size == 64 && !memcmp(g_tex_got.first, block, 16));
    {
        u8 *level = (u8 *)malloc(1024 * 1024);
        if (level) {
            for (i = 0; i < 1024 * 1024; i++) level[i] = block[i & 63];
            bind(0x0DE1, 15);
            compressed(0x0DE1, 0, 0x9278, 1024, 1024, 0, 1024 * 1024, level);
            CHECK(g_tex_got.internal == 0x83F3 && g_tex_got.w == 512 && g_tex_got.h == 512);
            free(level);
        }
    }
    mg_gltex_set_etc_native(0);
    mg_gltex_reset();
}

/*
 * Large plain textures packed while the process is short of addresses (mg_gltex.c), whatever was asked for before: one
 * of glTexImage2D's, opaque, as BC1, its mipmaps made down to 1x1; one of glTexStorage2D's, with alpha, held back until its
 * first level comes whole, then DXT5 with its mipmaps, and glGenerateMipmap left with nothing to do; one of 512 left plain;
 * none packed while there are addresses enough.
 */
static int g_mipmaps_asked, g_plain_images;
static void f_image_2d(u32 t, i32 level, i32 internal, i32 w, i32 h, i32 border, u32 format, u32 type, const void *px)
{
    (void)t; (void)border; (void)format; (void)type; (void)px;
    g_plain_images++;
    tex_got((u32)internal, level, w, h, 0, NULL);
}
static void f_sub_image_2d(u32 t, i32 level, i32 x, i32 y, i32 w, i32 h, u32 format, u32 type, const void *px)
{
    (void)t; (void)x; (void)y; (void)type; (void)px;
    g_plain_images++;
    tex_got(format, level, w, h, 0, NULL);
}
static void f_generate_mipmap(u32 t) { (void)t; g_mipmaps_asked++; }

static void test_textures_pressed(void)
{
    typedef void (*image_fn)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
    typedef void (*sub_image_fn)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
    typedef void (*storage_fn)(u32, i32, u32, i32, i32);
    typedef void (*bind_fn)(u32, u32);
    typedef void (*mipmap_fn)(u32);
    u8 *px = (u8 *)malloc(1024 * 1024 * 4);
    image_fn image;
    sub_image_fn sub_image;
    storage_fn storage;
    bind_fn bind;
    mipmap_fn mipmap;
    char report[600];
    int i;
    say("textures: large ones packed while addresses are short");
    if (!px) return;
    for (i = 0; i < 1024 * 1024; i++) {
        px[i * 4] = (u8)i;
        px[i * 4 + 1] = (u8)(i >> 8);
        px[i * 4 + 2] = (u8)(i >> 3);
        px[i * 4 + 3] = 255;
    }
    mg_gltex_reset();
    g_tex_ext = "GL_EXT_texture_compression_s3tc";
    mg_gltex_set_host(f_tex_resolve);
    /* (The app asks for no glCompressedTexImage2D, as one with no compressed textures of its own: what packs a
       glTexImage2D is found without it.) */
    image = (image_fn)mg_gltex_wrap("glTexImage2D", (void *)f_image_2d);
    sub_image = (sub_image_fn)mg_gltex_wrap("glTexSubImage2D", (void *)f_sub_image_2d);
    storage = (storage_fn)mg_gltex_wrap("glTexStorage2D", (void *)f_storage_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    mipmap = (mipmap_fn)mg_gltex_wrap("glGenerateMipmap", (void *)f_generate_mipmap);
    g_plain_images = g_mipmaps_asked = 0;

    /* Addresses enough: as the app gave it. */
    mg_gltex_short_of_addresses(0);
    bind(0x0DE1, 30);
    image(0x0DE1, 0, 0x1908, 1024, 1024, 0, 0x1908, 0x1401, px);
    CHECK(g_plain_images == 1 && g_tex_got.internal == 0x1908);

    mg_gltex_short_of_addresses(1);
    /* glTexImage2D's, opaque: BC1, and its last mipmap 1x1 made here, the size of a block. */
    bind(0x0DE1, 31);
    image(0x0DE1, 0, 0x8058, 1024, 1024, 0, 0x1908, 0x1401, px);
    CHECK(g_plain_images == 1 && g_tex_got.internal == 0x83F0 && g_tex_got.level == 10 && g_tex_got.w == 1 && g_tex_got.h == 1 && g_tex_got.size == 8);
    mipmap(0x0DE1);
    CHECK(g_mipmaps_asked == 0);
    /* A level of its own given whole is packed in place of the one made here. */
    image(0x0DE1, 1, 0x1908, 512, 512, 0, 0x1908, 0x1401, px);
    CHECK(g_plain_images == 1 && g_tex_got.internal == 0x83F0 && g_tex_got.level == 1 && g_tex_got.w == 512 && g_tex_got.size == 512 * 512 / 2);

    /* glTexStorage2D's, with alpha: held back, then DXT5 when its first level comes whole, its mipmaps made here. */
    for (i = 0; i < 1024 * 1024; i++) px[i * 4 + 3] = (u8)(i * 7);
    bind(0x0DE1, 32);
    g_tex_got.internal = 0;
    storage(0x0DE1, 11, 0x8058, 1024, 1024);
    CHECK(g_tex_got.internal == 0);
    sub_image(0x0DE1, 0, 0, 0, 1024, 1024, 0x1908, 0x1401, px);
    CHECK(g_plain_images == 1 && g_tex_got.internal == 0x83F3 && g_tex_got.level == 10 && g_tex_got.w == 1 && g_tex_got.size == 16);
    mipmap(0x0DE1);
    CHECK(g_mipmaps_asked == 0);

    /* 512 a side is not packed for the addresses alone. */
    bind(0x0DE1, 33);
    image(0x0DE1, 0, 0x1908, 512, 512, 0, 0x1908, 0x1401, px);
    CHECK(g_plain_images == 2 && g_tex_got.internal == 0x1908);
    mg_gltex_report(report, sizeof(report));
    CHECK(strstr(report, "kept as DXT5 or BC1: 2, ") != NULL);

    /*
     * Two contexts that share nothing, each with a texture 40 (Spotify's Rive renderer beside the app's other contexts): the
     * first's held back for packing; the second's, of another size, made and filled as that context's own, untouched by the
     * first's -- its storage not asked again (which ANGLE refuses for an immutable texture: "Texture is immutable"), its level
     * given as it is; and the first's then packed when its level comes. Each context's bindings its own again when it is
     * current again.
     */
    mg_gltex_made_current((void *)1, 101);
    bind(0x0DE1, 40);
    g_tex_got.internal = 0;
    storage(0x0DE1, 11, 0x8058, 1024, 1024);
    CHECK(g_tex_got.internal == 0);
    mg_gltex_made_current((void *)2, 102);
    bind(0x0DE1, 40);
    storage(0x0DE1, 1, 0x8058, 256, 256);
    CHECK(g_tex_got.internal == 0x8058 && g_tex_got.w == 256);
    g_tex_got.internal = 0;
    sub_image(0x0DE1, 0, 0, 0, 256, 256, 0x1908, 0x1401, px);
    CHECK(g_plain_images == 3 && g_tex_got.internal == 0x1908 && g_tex_got.w == 256);
    mg_gltex_made_current((void *)1, 101);
    sub_image(0x0DE1, 0, 0, 0, 1024, 1024, 0x1908, 0x1401, px);
    CHECK(g_plain_images == 3 && g_tex_got.internal == 0x83F3 && g_tex_got.level == 10);
    /* A texture exported immediately after storage, while another name is bound (#72).
     * Neither a foreign group nor a second export may allocate the immutable levels. */
    CHECK(!mg_gltex_prepare_image(101, 40)); /* already packed */
    bind(0x0DE1, 41);
    g_tex_got.internal = 0;
    storage(0x0DE1, 5, 0x8058, 1024, 1024);
    bind(0x0DE1, 42);
    CHECK(!mg_gltex_prepare_image(102, 41) && !mg_gltex_prepare_image(101, 42));
    CHECK(g_tex_got.internal == 0);
    CHECK(mg_gltex_prepare_image(101, 41));
    CHECK(g_tex_got.internal == 0x8058 && g_tex_got.level == 5 && g_tex_got.w == 1024 && g_tex_got.h == 1024);
    CHECK(!mg_gltex_prepare_image(101, 41));
    mg_gltex_group_gone(102);
    mg_gltex_made_current(NULL, 0);
    mg_gltex_reset();
    free(px);
}

/* ASTC blocks made for the tests: a void extent of one colour (0x1234, 0xABCD, 0xFF00, 0x8000), and luminance (astc_luminance). */
static const u8 k_astc_void[16] = { 0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x34, 0x12, 0xCD, 0xAB, 0x00, 0xFF, 0x00, 0x80 };

static void astc_put(u8 *block, u32 pos, u32 n, u32 v)
{
    u32 i;
    for (i = 0; i < n; i++)
        if (v >> i & 1) block[(pos + i) >> 3] |= (u8)(1u << ((pos + i) & 7));
}

/*
 * Luminance, direct (colour endpoint mode 0), one partition: block mode 0x42 (a grid of 4x4 weights of 2 bits, one plane),
 * endpoints 0x20 and 0xE0 at bits 17 and 25 (two values have 79 bits: 8 each), the weights from bit 127 down, weight i the
 * i-th pixel's, 0, 1, 2, 3 in turn: unquantized 0, 21, 43, 64.
 */
static void astc_luminance(u8 block[16])
{
    u32 i, k;
    memset(block, 0, 16);
    astc_put(block, 0, 11, 0x42);
    astc_put(block, 17, 8, 0x20);
    astc_put(block, 25, 8, 0xE0);
    for (i = 0; i < 16; i++)
        for (k = 0; k < 2; k++)
            if ((i & 3) >> k & 1) block[(127 - (2 * i + k)) >> 3] |= (u8)(1u << ((127 - (2 * i + k)) & 7));
}

/*
 * ASTC's LDR profile decoded (mg_astc.c). The integer sequences: each of the 256 codes of five trits gives trits of 0 to 2
 * and each of the 128 of three quints quints of 0 to 4, and every group of five trits (243) and of three quints (125) comes
 * from one of them. Unquantization: every range's values are all different, from 0 to 255 for a colour and 0 to 64 for a
 * weight, none more than three from where an even spread would put it, and the specification's own orders for the weights
 * of 12, 20 and 24 values and the colours of 12. Blocks made here: a void extent of one colour, whatever the footprint; an
 * HDR one and a reserved block mode, magenta; luminance with endpoints of 8 bits and sixteen weights of 2 bits, a weight to
 * a pixel, each pixel the 16-bit mix of the endpoints its weight gives, linear and sRGB.
 */
static void test_astc(void)
{
    static const u8 k_weights12[12] = { 0, 64, 17, 47, 5, 59, 23, 41, 11, 53, 28, 36 };
    static const u8 k_weights20[20] = { 0, 64, 16, 48, 3, 61, 19, 45, 6, 58, 23, 41, 9, 55, 26, 38, 13, 51, 29, 35 };
    static const u8 k_weights24[24] = { 0, 64, 8, 56, 16, 48, 24, 40, 2, 62, 11, 53, 19, 45, 27, 37, 5, 59, 13, 51, 22, 42, 30, 34 };
    static const u8 k_colours12[12] = { 0, 255, 69, 186, 23, 232, 92, 163, 46, 209, 116, 139 };
    static const u16 k_ranges[] = { 2, 3, 4, 5, 6, 8, 10, 12, 16, 20, 24, 32, 40, 48, 64, 80, 96, 128, 160, 192, 256 };
    const u8 *k_void = k_astc_void;
    u8 lum[16], blocks[16], px[144 * 4], seen[256];
    u32 out[5], t, k, n, r;
    int i, ok;
    say("textures: ASTC decoded");

    /* Trits and quints: every group comes from some code, and no code gives a digit out of range. */
    memset(seen, 0, sizeof(seen));
    for (t = 0, ok = 1; t < 256; t++) {
        mg_astc_unpack_trits(t, out);
        for (k = 5, n = 0; k-- > 0;) {
            if (out[k] > 2) ok = 0;
            n = n * 3 + (out[k] > 2 ? 0 : out[k]);
        }
        seen[n] = 1;
    }
    for (t = 0, n = 0; t < 243; t++) n += seen[t];
    CHECK(ok && n == 243);
    memset(seen, 0, sizeof(seen));
    for (t = 0, ok = 1; t < 128; t++) {
        mg_astc_unpack_quints(t, out);
        for (k = 3, n = 0; k-- > 0;) {
            if (out[k] > 4) ok = 0;
            n = n * 5 + (out[k] > 4 ? 0 : out[k]);
        }
        seen[n] = 1;
    }
    for (t = 0, n = 0; t < 125; t++) n += seen[t];
    CHECK(ok && n == 125);

    /* Unquantization: each range spread over 0 to 255 or 0 to 64, and the specification's orders where it gives them. */
    for (r = 0; r < MG_COUNT(k_ranges); r++) {
        u32 levels = k_ranges[r], kind;
        for (kind = 0; kind < 2; kind++) {
            u32 top = kind ? 64 : 255, vals[256], a, b;
            if ((kind && levels > 32) || (!kind && levels < 6)) continue;
            for (a = 0; a < levels; a++) vals[a] = mg_astc_unquant(kind == 1, levels, a);
            for (a = 1; a < levels; a++)            /* (sorted, a few hundred values) */
                for (b = a; b > 0 && vals[b - 1] > vals[b]; b--) {
                    u32 s = vals[b];
                    vals[b] = vals[b - 1];
                    vals[b - 1] = s;
                }
            for (a = 1, ok = vals[0] == 0 && vals[levels - 1] == top; a < levels; a++) {
                double step = (double)top / (levels - 1), gap = (double)vals[a] - vals[a - 1];
                if (vals[a] == vals[a - 1] || fabs(gap - step) > 3.0) ok = 0;
            }
            if (!ok) say("  ASTC: the %s range of %u values is not spread evenly", kind ? "weight" : "colour", levels);
            CHECK(ok);
        }
    }
    for (i = 0, ok = 1; i < 24; i++) {
        if (i < 12 && mg_astc_unquant(true, 12, (u32)i) != k_weights12[i]) ok = 0;
        if (i < 20 && mg_astc_unquant(true, 20, (u32)i) != k_weights20[i]) ok = 0;
        if (mg_astc_unquant(true, 24, (u32)i) != k_weights24[i]) ok = 0;
        if (i < 12 && mg_astc_unquant(false, 12, (u32)i) != k_colours12[i]) ok = 0;
    }
    CHECK(ok);

    /* A void extent: one colour, the top bytes of its 16-bit channels, in a footprint of 4x4 and of 12x12. */
    CHECK(mg_astc_block(k_void, 4, 4, false, px) && px[0] == 0x12 && px[1] == 0xAB && px[2] == 0xFF && px[3] == 0x80 && !memcmp(px, px + 15 * 4, 4));
    CHECK(mg_astc_block(k_void, 12, 12, false, px) && px[143 * 4] == 0x12 && px[143 * 4 + 1] == 0xAB && px[143 * 4 + 3] == 0x80);
    /* An HDR void extent, and an all-zero block (a reserved block mode): magenta. */
    memcpy(blocks, k_void, 16);
    blocks[1] |= 0x02;
    CHECK(!mg_astc_block(blocks, 4, 4, false, px) && px[0] == 255 && px[1] == 0 && px[2] == 255 && px[3] == 255);
    memset(blocks, 0, 16);
    CHECK(!mg_astc_block(blocks, 6, 6, false, px) && px[0] == 255 && px[1] == 0 && px[35 * 4 + 2] == 255);

    /* Luminance: each pixel between 0x20 and 0xE0 by its weight, in 16 bits (an sRGB format's endpoints are c << 8 | 0x80). */
    astc_luminance(lum);
    for (k = 0; k < 2; k++) {
        CHECK(mg_astc_block(lum, 4, 4, k == 1, px));
        for (i = 0, ok = 1; i < 16; i++) {
            static const u32 k_w[4] = { 0, 21, 43, 64 };
            u32 w = k_w[i & 3], l0 = k ? 0x20u << 8 | 0x80 : 0x20u * 257, l1 = k ? 0xE0u << 8 | 0x80 : 0xE0u * 257;
            u32 l = ((l0 * (64 - w) + l1 * w + 32) >> 6) >> 8;
            if (px[i * 4] != l || px[i * 4 + 1] != l || px[i * 4 + 2] != l || px[i * 4 + 3] != 255) ok = 0;
        }
        CHECK(ok);
    }
    CHECK(px[0] == 0x20 && px[3 * 4] == 0xE0);
}

/*
 * ASTC decoded on its way to ANGLE, an OpenGL that has none (mg_gltex.c): the uploads, through the wrappers over a
 * stand-in that says what it was given. GL_KHR_texture_compression_astc_ldr among the extensions (the same string each
 * time), in glGetStringi's list and the counts, and the formats among the compressed ones; an opaque level of 4x4 blocks
 * as BC1 and its next level likewise, one with alpha as DXT5, an sRGB texture's storage as sRGB DXT5 and a part of its
 * level into it, a level that is not whole blocks of four as RGBA8 of the colour it holds, a size that is not the blocks'
 * as the app gave it, and what the report says of them. And an OpenGL that has ASTC itself: told nothing more, given the
 * app's blocks as they are; and one without DXT5 (the stand-in the Java test apps draw on), given RGBA8.
 */
static void f_astc_image_2d(u32 t, i32 level, i32 internal, i32 w, i32 h, i32 border, u32 format, u32 type, const void *px)
{
    (void)t; (void)border; (void)format; (void)type;
    tex_got((u32)internal, level, w, h, w * h * 4, px);
}
static void f_astc_get_integerv(u32 pname, i32 *v)
{
    if (pname == 0x86A2) *v = 3;
    else if (pname == 0x86A3) {
        v[0] = 0x83F0;
        v[1] = 0x83F1;
        v[2] = 0x83F3;
    } else if (pname == 0x821D) *v = 2;
    else *v = 0;
}
static const u8 *f_astc_get_stringi(u32 name, u32 index) { return name == 0x1F03 && index < 2 ? (const u8 *)(index ? "GL_B" : "GL_A") : NULL; }
static void *f_astc_resolve(const char *name)
{
    if (!strcmp(name, "glTexImage2D")) return (void *)f_astc_image_2d;
    if (!strcmp(name, "glGetIntegerv")) return (void *)f_astc_get_integerv;
    if (!strcmp(name, "glGetStringi")) return (void *)f_astc_get_stringi;
    return f_tex_resolve(name);
}

/*
 * A slice decoded and packed a band of rows at a time (mg_gltex_dec_packed), as every upload that goes to ANGLE
 * block-compressed is: the very blocks of the slice decoded whole and packed -- ASTC footprints whose height is not DXT's 4 (5, 6,
 * 10), sizes that are not whole blocks, a slice taller than a band, BC1 and DXT5, and ETC1.
 */
static void test_astc_banded(void)
{
    static const u32 formats[] = { 0x93B0, 0x93B2, 0x93B4, 0x93B9, 0x93BC, 0x8D64 };
    static const u32 sizes[][2] = { { 100, 77 }, { 64, 200 }, { 33, 45 } };
    u32 f, s, seed = 12345;
    say("textures: ASTC and ETC1 decoded and packed a band of rows at a time, where there is no room for a level whole");
    for (f = 0; f < MG_COUNT(formats); f++)
        for (s = 0; s < MG_COUNT(sizes); s++) {
            const u32 w = sizes[s][0], h = sizes[s][1];
            const bool bc1 = (f + s) % 2 == 1, etc1 = formats[f] == 0x8D64;
            u32 bw = 4, bh = 4, i;
            size_t in_size, out_size = mg_gltex_dxt5_size(w, h) / (bc1 ? 2 : 1);
            u8 *in, *rgba, *want, *got;
            if (!etc1) CHECK(mg_astc_footprint(formats[f], &bw, &bh));
            in_size = (size_t)((w + bw - 1) / bw) * ((h + bh - 1) / bh) * (etc1 ? 8 : 16);
            in = (u8 *)malloc(in_size);
            rgba = (u8 *)malloc((size_t)w * h * 4);
            want = (u8 *)malloc(out_size);
            got = (u8 *)malloc(out_size);
            if (!in || !rgba || !want || !got) {
                CHECK(false);
                break;
            }
            for (i = 0; i < in_size; i++) {
                seed = seed * 1103515245u + 12345u;
                in[i] = (u8)(seed >> 16);
            }
            /* (Whole: what an upload with room does.) */
            if (etc1) {
                u32 bx, by, x, y;
                u8 px[16][4];
                for (by = 0; by < (h + 3) / 4; by++)
                    for (bx = 0; bx < (w + 3) / 4; bx++) {
                        mg_gltex_etc_decode(0x8D64, in + ((size_t)by * ((w + 3) / 4) + bx) * 8, px);
                        for (y = 0; y < 4 && by * 4 + y < h; y++)
                            for (x = 0; x < 4 && bx * 4 + x < w; x++) memcpy(rgba + (size_t)(by * 4 + y) * w * 4 + (size_t)(bx * 4 + x) * 4, px[y * 4 + x], 4);
                    }
            } else {
                mg_astc_image(formats[f], in, w, h, rgba, (size_t)w * 4);
            }
            if (bc1) mg_gltex_bc1(rgba, w, h, (size_t)w * 4, want);
            else mg_gltex_dxt5(rgba, w, h, (size_t)w * 4, want);
            memset(got, 0xEE, out_size);
            CHECK(mg_gltex_banded_test(formats[f], bc1, in, w, h, got));
            if (memcmp(got, want, out_size)) say("  format 0x%X, %ux%u, %s: the bands' blocks are not the whole's", (unsigned)formats[f], (unsigned)w,
                                                 (unsigned)h, bc1 ? "BC1" : "DXT5");
            CHECK(!memcmp(got, want, out_size));
            free(in);
            free(rgba);
            free(want);
            free(got);
        }
}

/*
 * A vertex shader's textureLod rewritten as texel fetches (mg_egl_vtf_fetch, the flag vtf-fetch): every call renamed,
 * the function put after the #version line and nowhere else, the rest as it was; nothing for a source without a call or
 * of OpenGL ES 2 (texelFetch is version 3's).
 */
static void test_vtf_fetch(void)
{
    static const char src[] = "#version 300 es\nprecision highp float;\nuniform lowp sampler2D t; in vec2 p;\n"
                              "void main() { vec4 a = textureLod(t, p, 1.0); vec4 b = textureLod(t,p,2.0); gl_Position = a + b; }";
    char *out = mg_egl_vtf_fetch(src);
    const char *body;
    say("gl: a vertex shader's textureLod as texel fetches (the flag vtf-fetch)");
    CHECK(out != NULL);
    if (!out) return;
    {
        static const char head[] = "#version 300 es\nhighp vec4 mg_vtfLod(lowp sampler2D s, highp vec2 uv, highp float lod)\n";
        CHECK(!strncmp(out, head, sizeof(head) - 1));
    }
    CHECK(strstr(out, "texelFetch(s, p, l)") != NULL);
    body = strstr(out, "precision highp float;");
    CHECK(body && !strcmp(body, "precision highp float;\nuniform lowp sampler2D t; in vec2 p;\n"
                                "void main() { vec4 a = mg_vtfLod(t, p, 1.0); vec4 b = mg_vtfLod(t,p,2.0); gl_Position = a + b; }"));
    CHECK(strstr(out, "textureLod(") == NULL);
    free(out);
    CHECK(mg_egl_vtf_fetch("#version 300 es\nvoid main() { gl_Position = vec4(0.0); }") == NULL);
    CHECK(mg_egl_vtf_fetch("#version 100\nuniform sampler2D t; void main() { gl_Position = texture2DLod(t, vec2(0.0), 1.0); }") == NULL);
}

static void test_astc_uploads(void)
{
    typedef void (*compressed_fn)(u32, i32, u32, i32, i32, i32, i32, const void *);
    typedef void (*sub_fn)(u32, i32, i32, i32, i32, i32, u32, i32, const void *);
    typedef void (*storage_fn)(u32, i32, u32, i32, i32);
    typedef void (*bind_fn)(u32, u32);
    typedef const u8 *(*string_fn)(u32);
    typedef const u8 *(*stringi_fn)(u32, u32);
    typedef void (*integerv_fn)(u32, i32 *);
    u8 lum[16], blocks[64], rgba[8 * 8 * 4], want[64];
    const char *ext;
    i32 v[40];
    char report[800];
    int i;
    compressed_fn compressed;
    sub_fn sub;
    storage_fn storage;
    bind_fn bind;
    string_fn get_string;
    stringi_fn get_stringi;
    integerv_fn get_integerv;
    say("textures: ASTC decoded on its way to ANGLE");
    astc_luminance(lum);

    /* The uploads: an OpenGL with DXT5 and its sRGB kind, no ASTC. */
    mg_gltex_reset();
    g_tex_ext = "GL_EXT_texture_compression_s3tc GL_EXT_texture_compression_s3tc_srgb";
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    sub = (sub_fn)mg_gltex_wrap("glCompressedTexSubImage2D", (void *)f_compressed_sub_2d);
    storage = (storage_fn)mg_gltex_wrap("glTexStorage2D", (void *)f_storage_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    get_string = (string_fn)mg_gltex_wrap("glGetString", (void *)f_get_string);
    get_stringi = (stringi_fn)mg_gltex_wrap("glGetStringi", (void *)f_astc_get_stringi);
    get_integerv = (integerv_fn)mg_gltex_wrap("glGetIntegerv", (void *)f_astc_get_integerv);
    CHECK(get_string != (string_fn)f_get_string && get_stringi != (stringi_fn)f_astc_get_stringi && get_integerv != (integerv_fn)f_astc_get_integerv);
    ext = (const char *)get_string(0x1F03);
    /* (And ETC1 after it, this OpenGL naming none: test_etc1.) */
    CHECK(ext && !strcmp(ext, "GL_EXT_texture_compression_s3tc GL_EXT_texture_compression_s3tc_srgb GL_KHR_texture_compression_astc_ldr "
                              "GL_OES_compressed_ETC1_RGB8_texture"));
    CHECK((const char *)get_string(0x1F03) == ext && (const char *)mg_gltex_extensions((const u8 *)g_tex_ext) == ext);
    v[0] = 0;
    get_integerv(0x821D, v);
    CHECK(v[0] == 4 && get_stringi(0x1F03, 2) && !strcmp((const char *)get_stringi(0x1F03, 2), "GL_KHR_texture_compression_astc_ldr") &&
          !strcmp((const char *)get_stringi(0x1F03, 1), "GL_B"));
    get_integerv(0x86A2, v);
    CHECK(v[0] == 32);
    get_integerv(0x86A3, v);
    CHECK(v[0] == 0x83F0 && v[2] == 0x83F3 && v[3] == 0x93B0 && v[16] == 0x93BD && v[17] == 0x93D0 && v[30] == 0x93DD);

    /* An opaque level of four 4x4 blocks: BC1, the blocks of what it decodes to; its next level BC1 as well. */
    for (i = 0; i < 4; i++) memcpy(blocks + i * 16, lum, 16);
    CHECK(mg_astc_image(0x93B0, blocks, 8, 8, rgba, 32));
    mg_gltex_bc1(rgba, 8, 8, 32, want);
    bind(0x0DE1, 40);
    compressed(0x0DE1, 0, 0x93B0, 8, 8, 0, 64, blocks);
    CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.size == 32 && g_tex_got.w == 8 && !memcmp(g_tex_got.first, want, 16));
    compressed(0x0DE1, 1, 0x93B0, 4, 4, 0, 16, blocks);
    CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.level == 1 && g_tex_got.size == 8);
    CHECK(mg_gltex_block_compressed(40));
    /* With alpha (the void extent's 0x80): DXT5. */
    for (i = 0; i < 4; i++) memcpy(blocks + i * 16, k_astc_void, 16);
    CHECK(mg_astc_image(0x93B0, blocks, 8, 8, rgba, 32));
    mg_gltex_dxt5(rgba, 8, 8, 32, want);
    bind(0x0DE1, 41);
    compressed(0x0DE1, 0, 0x93B0, 8, 8, 0, 64, blocks);
    CHECK(g_tex_got.internal == 0x83F3 && g_tex_got.size == 64 && !memcmp(g_tex_got.first, want, 16));
    /* sRGB 6x6 blocks: the storage of a 12x12 texture as sRGB DXT5, and its level given as a part. */
    bind(0x0DE1, 42);
    storage(0x0DE1, 2, 0x93D4, 12, 12);
    CHECK(g_tex_got.internal == 0x8C4F && g_tex_got.w == 12);
    sub(0x0DE1, 0, 0, 0, 12, 12, 0x93D4, 64, blocks);
    CHECK(g_tex_got.internal == 0x8C4F && g_tex_got.size == 144 && g_tex_got.data);
    /* 6x6 pixels of a 6x6 block, not whole blocks of four: RGBA8, the void extent's colour. */
    bind(0x0DE1, 43);
    compressed(0x0DE1, 0, 0x93B4, 6, 6, 0, 16, blocks);
    CHECK(g_tex_got.internal == 0x8058 && g_tex_got.w == 6 && g_tex_got.h == 6 && g_tex_got.first[0] == 0x12 && g_tex_got.first[1] == 0xAB &&
          g_tex_got.first[3] == 0x80 && g_tex_got.first[12] == 0x12);
    CHECK(!mg_gltex_block_compressed(43));
    /* A size that is not the blocks': to the host as the app gave it, which refuses it. */
    compressed(0x0DE1, 0, 0x93B0, 8, 8, 0, 63, blocks);
    CHECK(g_tex_got.internal == 0x93B0);
    mg_gltex_report(report, sizeof(report));
    CHECK(strstr(report, "ASTC decoded here: 0 MB in 5, ") != NULL);

    /* An OpenGL that has ASTC itself (and names ETC1): the same extensions, the app's blocks as they are. */
    mg_gltex_reset();
    g_tex_ext = "GL_EXT_texture_compression_s3tc GL_KHR_texture_compression_astc_ldr GL_OES_compressed_ETC1_RGB8_texture";
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    get_string = (string_fn)mg_gltex_wrap("glGetString", (void *)f_get_string);
    CHECK((const char *)get_string(0x1F03) == g_tex_ext);
    bind(0x0DE1, 44);
    compressed(0x0DE1, 0, 0x93B0, 8, 8, 0, 64, blocks);
    CHECK(g_tex_got.internal == 0x93B0 && !memcmp(g_tex_got.first, blocks, 16));
    /* And one with no DXT5 (the tests' stand-in for OpenGL ES): RGBA8. */
    mg_gltex_reset();
    g_tex_ext = "GL_OES_rgb8_rgba8";
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    bind(0x0DE1, 45);
    compressed(0x0DE1, 0, 0x93B0, 8, 8, 0, 64, blocks);
    CHECK(g_tex_got.internal == 0x8058 && g_tex_got.w == 8 && g_tex_got.first[0] == 0x12);
    mg_gltex_reset();
}

/* An ETC1 block in its individual mode: both halves of one colour (4 bits a channel, each the nibble twice: v * 17), table 0,
   every pixel moved by +2 (index 0), or by +8 (index 1: the low bits set). */
static void etc1_block(u8 b[8], u8 r, u8 g, u8 bl, bool plus8)
{
    b[0] = (u8)(r << 4 | r);
    b[1] = (u8)(g << 4 | g);
    b[2] = (u8)(bl << 4 | bl);
    b[3] = 0;
    b[4] = b[5] = 0;
    b[6] = b[7] = plus8 ? 0xFF : 0;
}

/* The pixels of four such blocks as an 8x8 level, worked out by hand from the format: v * 17 and the move, at most 255. */
static void etc1_expected(const u8 colours[4][4], u8 *rgba)
{
    int x, y, c;
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            const u8 *k = colours[(y / 4) * 2 + x / 4];
            for (c = 0; c < 3; c++) {
                int v = k[c] * 17 + (k[3] ? 8 : 2);
                rgba[(y * 8 + x) * 4 + c] = (u8)(v > 255 ? 255 : v);
            }
            rgba[(y * 8 + x) * 4 + 3] = 255;
        }
}

/*
 * ETC1 told where the host names none (mg_gltex.c), as every Android graphics processor names it: an OpenGL with DXT and
 * no lossy ETC decoding has GL_OES_compressed_ETC1_RGB8_texture after the ASTC extension (glGetString, glGetStringi, the
 * counts) and GL_ETC1_RGB8_OES last among its compressed formats; an 8x8 level of four blocks goes as BC1, the blocks of
 * the pixels worked out by hand, its next level too, a block replaced by glCompressedTexSubImage2D, storage as BC1, a 6x6
 * level (not whole blocks) as RGBA8; with ANGLE's lossy decoding, ETC1 still told and the blocks given as its lossy format,
 * as before; an OpenGL that names ETC1 is told nothing and given the blocks as they are; one with no DXT, RGBA8.
 */
static void test_etc1(void)
{
    typedef void (*compressed_fn)(u32, i32, u32, i32, i32, i32, i32, const void *);
    typedef void (*sub_fn)(u32, i32, i32, i32, i32, i32, u32, i32, const void *);
    typedef void (*storage_fn)(u32, i32, u32, i32, i32);
    typedef void (*bind_fn)(u32, u32);
    typedef const u8 *(*string_fn)(u32);
    typedef const u8 *(*stringi_fn)(u32, u32);
    typedef void (*integerv_fn)(u32, i32 *);
    static const u8 k_colours[4][4] = { { 3, 8, 12, 0 }, { 15, 0, 7, 1 }, { 1, 14, 2, 0 }, { 9, 9, 9, 1 } };
    u8 blocks[32], rgba[8 * 8 * 4], want[32], one[8];
    const char *ext;
    i32 v[40];
    char report[800];
    int i;
    compressed_fn compressed;
    sub_fn sub;
    storage_fn storage;
    bind_fn bind;
    string_fn get_string;
    stringi_fn get_stringi;
    integerv_fn get_integerv;
    say("textures: ETC1 told where the OpenGL names none, and decoded on its way where ANGLE would refuse it");
    for (i = 0; i < 4; i++) etc1_block(blocks + i * 8, k_colours[i][0], k_colours[i][1], k_colours[i][2], k_colours[i][3] != 0);
    etc1_expected(k_colours, rgba);
    mg_gltex_bc1(rgba, 8, 8, 32, want);

    mg_gltex_reset();
    g_tex_ext = "GL_EXT_texture_compression_s3tc GL_EXT_texture_compression_s3tc_srgb";
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    sub = (sub_fn)mg_gltex_wrap("glCompressedTexSubImage2D", (void *)f_compressed_sub_2d);
    storage = (storage_fn)mg_gltex_wrap("glTexStorage2D", (void *)f_storage_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    get_string = (string_fn)mg_gltex_wrap("glGetString", (void *)f_get_string);
    get_stringi = (stringi_fn)mg_gltex_wrap("glGetStringi", (void *)f_astc_get_stringi);
    get_integerv = (integerv_fn)mg_gltex_wrap("glGetIntegerv", (void *)f_astc_get_integerv);
    ext = (const char *)get_string(0x1F03);
    CHECK(ext && !strcmp(ext, "GL_EXT_texture_compression_s3tc GL_EXT_texture_compression_s3tc_srgb GL_KHR_texture_compression_astc_ldr "
                              "GL_OES_compressed_ETC1_RGB8_texture"));
    get_integerv(0x821D, v);
    CHECK(v[0] == 4 && get_stringi(0x1F03, 3) && !strcmp((const char *)get_stringi(0x1F03, 3), "GL_OES_compressed_ETC1_RGB8_texture") &&
          get_stringi(0x1F03, 4) == NULL);
    get_integerv(0x86A2, v);
    CHECK(v[0] == 32);
    get_integerv(0x86A3, v);
    CHECK(v[2] == 0x83F3 && v[30] == 0x93DD && v[31] == 0x8D64);
    /* The level, its next one, a block replaced. */
    bind(0x0DE1, 50);
    compressed(0x0DE1, 0, 0x8D64, 8, 8, 0, 32, blocks);
    CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.size == 32 && g_tex_got.w == 8 && !memcmp(g_tex_got.first, want, 16));
    compressed(0x0DE1, 1, 0x8D64, 4, 4, 0, 8, blocks);
    CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.level == 1 && g_tex_got.size == 8 && !memcmp(g_tex_got.first, want, 8));
    CHECK(mg_gltex_block_compressed(50));
    etc1_block(one, 6, 2, 13, true);
    {
        static const u8 k_one[4][4] = { { 6, 2, 13, 1 }, { 6, 2, 13, 1 }, { 6, 2, 13, 1 }, { 6, 2, 13, 1 } };
        u8 px8[8 * 8 * 4], w8[32];
        etc1_expected(k_one, px8);
        mg_gltex_bc1(px8, 8, 8, 32, w8);
        sub(0x0DE1, 0, 4, 4, 4, 4, 0x8D64, 8, one);
        CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.w == 4 && g_tex_got.size == 8 && !memcmp(g_tex_got.first, w8, 8));
    }
    /* Storage as BC1, and a level given into it. */
    bind(0x0DE1, 51);
    storage(0x0DE1, 2, 0x8D64, 8, 8);
    CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.w == 8 && g_tex_got.level == 2);
    sub(0x0DE1, 0, 0, 0, 8, 8, 0x8D64, 32, blocks);
    CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.size == 32 && !memcmp(g_tex_got.first, want, 16));
    /* 6x6: RGBA8, the first block's colour. */
    bind(0x0DE1, 52);
    compressed(0x0DE1, 0, 0x8D64, 6, 6, 0, 32, blocks);
    CHECK(g_tex_got.internal == 0x8058 && g_tex_got.w == 6 && g_tex_got.h == 6 && g_tex_got.first[0] == 53 && g_tex_got.first[1] == 138 &&
          g_tex_got.first[2] == 206 && g_tex_got.first[3] == 255 && g_tex_got.first[12] == 53);
    CHECK(!mg_gltex_block_compressed(52));
    mg_gltex_report(report, sizeof(report));
    CHECK(strstr(report, "ETC1 decoded here: 0 MB in 5, ") != NULL);

    /* With ANGLE's lossy ETC decoding: told, and given as GL_ETC1_RGB8_LOSSY_DECODE_ANGLE, the blocks as they are. */
    mg_gltex_reset();
    g_tex_ext = "GL_EXT_texture_compression_s3tc GL_ANGLE_lossy_etc_decode";
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    get_string = (string_fn)mg_gltex_wrap("glGetString", (void *)f_get_string);
    ext = (const char *)get_string(0x1F03);
    CHECK(ext && strstr(ext, " GL_OES_compressed_ETC1_RGB8_texture") != NULL);
    bind(0x0DE1, 53);
    compressed(0x0DE1, 0, 0x8D64, 8, 8, 0, 32, blocks);
    CHECK(g_tex_got.internal == 0x9690 && !memcmp(g_tex_got.first, blocks, 16));

    /* An OpenGL that names ETC1 (and ASTC): told nothing, the counts its own, the blocks as they are. */
    mg_gltex_reset();
    g_tex_ext = "GL_EXT_texture_compression_s3tc GL_KHR_texture_compression_astc_ldr GL_OES_compressed_ETC1_RGB8_texture";
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    get_string = (string_fn)mg_gltex_wrap("glGetString", (void *)f_get_string);
    get_integerv = (integerv_fn)mg_gltex_wrap("glGetIntegerv", (void *)f_astc_get_integerv);
    CHECK((const char *)get_string(0x1F03) == g_tex_ext);
    get_integerv(0x86A2, v);
    CHECK(v[0] == 3);
    bind(0x0DE1, 54);
    compressed(0x0DE1, 0, 0x8D64, 8, 8, 0, 32, blocks);
    CHECK(g_tex_got.internal == 0x8D64 && !memcmp(g_tex_got.first, blocks, 16));

    /* No DXT (the tests' stand-in): RGBA8, the pixels worked out by hand. */
    mg_gltex_reset();
    g_tex_ext = "GL_OES_rgb8_rgba8";
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    bind(0x0DE1, 55);
    compressed(0x0DE1, 0, 0x8D64, 8, 8, 0, 32, blocks);
    CHECK(g_tex_got.internal == 0x8058 && g_tex_got.w == 8 && !memcmp(g_tex_got.first, rgba, 16));
    mg_gltex_reset();
}

const char *megler_data_dir(void);

/*
 * The flag astc-decode: an OpenGL that has ASTC itself (Mesa's freedreno) is given the app's ASTC levels decoded, as one
 * without (BC1 here, the level opaque); it is told nothing more -- its own extensions as they are, its own count of
 * compressed formats. Without the flag, the app's blocks as they are.
 */
static void test_astc_decode_flag(void)
{
    typedef void (*compressed_fn)(u32, i32, u32, i32, i32, i32, i32, const void *);
    typedef void (*bind_fn)(u32, u32);
    typedef const u8 *(*string_fn)(u32);
    typedef void (*integerv_fn)(u32, i32 *);
    const char *data = megler_data_dir();
    char flags[600], flag[600];
    u8 lum[16], blocks[64];
    i32 v[4];
    int i;
    compressed_fn compressed;
    bind_fn bind;
    string_fn get_string;
    integerv_fn get_integerv;
    FILE *f;
    say("textures: the flag astc-decode, where the OpenGL has ASTC itself");
    if (!data || !*data) {
        say("  (no data folder for the flag: not tried)");
        return;
    }
    astc_luminance(lum);
    for (i = 0; i < 4; i++) memcpy(blocks + i * 16, lum, 16);
    snprintf(flags, sizeof(flags), "%s/flags", data);
    snprintf(flag, sizeof(flag), "%s/flags/astc-decode", data);
    mg_path_mkdirs(flags);
    f = fopen(flag, "w");
    if (f) fclose(f);
    mg_gltex_reset();
    g_tex_ext = "GL_EXT_texture_compression_s3tc GL_KHR_texture_compression_astc_ldr GL_OES_compressed_ETC1_RGB8_texture";
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    get_string = (string_fn)mg_gltex_wrap("glGetString", (void *)f_get_string);
    get_integerv = (integerv_fn)mg_gltex_wrap("glGetIntegerv", (void *)f_astc_get_integerv);
    bind(0x0DE1, 60);
    compressed(0x0DE1, 0, 0x93B0, 8, 8, 0, 64, blocks);
    CHECK(g_tex_got.internal == 0x83F0 && g_tex_got.size == 32);
    CHECK((const char *)get_string(0x1F03) == g_tex_ext);
    get_integerv(0x86A2, v);
    CHECK(v[0] == 3);
    mg_path_remove(flag, NULL);
    /* Without it: the blocks as they are. */
    mg_gltex_reset();
    mg_gltex_set_host(f_astc_resolve);
    compressed = (compressed_fn)mg_gltex_wrap("glCompressedTexImage2D", (void *)f_compressed_2d);
    bind = (bind_fn)mg_gltex_wrap("glBindTexture", (void *)f_bind_texture);
    bind(0x0DE1, 61);
    compressed(0x0DE1, 0, 0x93B0, 8, 8, 0, 64, blocks);
    CHECK(g_tex_got.internal == 0x93B0 && !memcmp(g_tex_got.first, blocks, 16));
    mg_gltex_reset();
}

/* Textures packed on their way in (mg_gltex.c): what comes out of the DXT5 blocks is what went in, as near as the format allows. */
static void test_textures(void)
{
    u8 img[8 * 8 * 4], packed[64], back[16][4];
    int i, worst;
    say("textures");
    /* One colour: exact but for the five and six bits a channel has. */
    for (i = 0; i < 64; i++) {
        img[i * 4] = 200;
        img[i * 4 + 1] = 100;
        img[i * 4 + 2] = 50;
        img[i * 4 + 3] = 128;
    }
    CHECK(mg_gltex_dxt5_size(8, 8) == 64 && mg_gltex_dxt5_size(6, 2) == 32 && mg_gltex_dxt5_size(1, 1) == 16);
    mg_gltex_dxt5(img, 8, 8, 32, packed);
    dxt5_decode(packed + 48, back);
    worst = 0;
    for (i = 0; i < 16; i++) {
        if (far_apart(back[i][0], 200) > worst) worst = far_apart(back[i][0], 200);
        if (far_apart(back[i][1], 100) > worst) worst = far_apart(back[i][1], 100);
        if (far_apart(back[i][2], 50) > worst) worst = far_apart(back[i][2], 50);
        if (back[i][3] != 128) worst = 255;
    }
    CHECK(worst <= 7);
    /* Two colours side by side, opaque and clear: each pixel comes back on its own side. */
    for (i = 0; i < 16; i++) {
        bool left = (i & 3) < 2;
        img[i * 4] = left ? 255 : 0;
        img[i * 4 + 1] = 0;
        img[i * 4 + 2] = left ? 0 : 255;
        img[i * 4 + 3] = left ? 255 : 0;
    }
    mg_gltex_dxt5(img, 4, 4, 16, packed);
    dxt5_decode(packed, back);
    worst = 0;
    for (i = 0; i < 16; i++) {
        bool left = (i & 3) < 2;
        if (left ? (back[i][0] < 200 || back[i][2] > 55 || back[i][3] != 255) : (back[i][2] < 200 || back[i][0] > 55 || back[i][3] != 0)) worst++;
    }
    CHECK_INT(worst, 0);
    /* A ramp of alpha: within half a step of the eight the format has. */
    for (i = 0; i < 16; i++) {
        img[i * 4] = img[i * 4 + 1] = img[i * 4 + 2] = 90;
        img[i * 4 + 3] = (u8)(i * 17);
    }
    mg_gltex_dxt5(img, 4, 4, 16, packed);
    dxt5_decode(packed, back);
    worst = 0;
    for (i = 0; i < 16; i++)
        if (far_apart(back[i][3], i * 17) > worst) worst = far_apart(back[i][3], i * 17);
    CHECK(worst <= 19);
    /* A size that is not whole blocks: the edge is repeated, nothing past it is read (the picture is at the very end of its memory). */
    {
        u8 *edge = (u8 *)malloc(6 * 2 * 4);
        for (i = 0; i < 12; i++) {
            edge[i * 4] = edge[i * 4 + 1] = edge[i * 4 + 2] = (u8)(i < 6 ? 20 : 220);
            edge[i * 4 + 3] = 255;
        }
        mg_gltex_dxt5(edge, 6, 2, 24, packed);
        dxt5_decode(packed + 16, back);
        CHECK(far_apart(back[0][0], 20) <= 20 && far_apart(back[4][0], 220) <= 20 && back[0][3] == 255);
        free(edge);
    }
    test_etc();
    test_textures_pressed();
    test_astc();
    test_astc_uploads();
    test_astc_banded();
    test_vtf_fetch();
    test_etc1();
    test_astc_decode_flag();
}

/*
 * A film through libmediandk (ndk/mg_media.c), with a decoder that makes its
 * pictures up: the samples an extractor hands out, a codec fed with them, and
 * what comes out, in the order and with the notices an engine counts on.
 */
static int g_fake_video, g_fake_audio;
static u64 g_fake_size;

static MEGLER_CB void *fake_open(void *user, const char *path, megler_media_info *info)
{
    mg_stat st;
    (void)user;
    g_fake_size = mg_path_stat(path, &st, NULL) ? st.size : 0;
    info->width = 4;
    info->height = 2;
    info->frame_rate_num = 30;
    info->frame_rate_den = 1;
    info->sample_rate = 48000;
    info->channels = 2;
    info->duration_us = 100000;
    g_fake_video = g_fake_audio = 0;
    return &g_fake_size;
}
static MEGLER_CB int fake_video(void *user, void *media, uint8_t *rgba, int64_t *time_us)
{
    (void)user; (void)media;
    if (g_fake_video >= 3) return 0;
    memset(rgba, 10 + g_fake_video, 4 * 2 * 4);
    *time_us = g_fake_video * 33333;
    g_fake_video++;
    return 1;
}
static MEGLER_CB int fake_audio(void *user, void *media, int16_t *samples, int max_frames, int64_t *time_us)
{
    int n = 4800 - g_fake_audio < max_frames ? 4800 - g_fake_audio : max_frames;
    (void)user; (void)media;
    memset(samples, 1, (size_t)n * 4);
    *time_us = (int64_t)g_fake_audio * 1000000 / 48000;
    g_fake_audio += n;
    return n;
}
static MEGLER_CB bool fake_seek(void *user, void *media, int64_t time_us)
{
    (void)user; (void)media;
    g_fake_video = (int)(time_us * 30 / 1000000);
    g_fake_audio = (int)(time_us * 48000 / 1000000);
    return true;
}
static MEGLER_CB void fake_close(void *user, void *media) { (void)user; (void)media; }

static void test_media(const char *scratch)
{
    typedef struct { i32 offset, size; i64 time_us; u32 flags; } buffer_info;
    static const megler_media_host fake = { NULL, fake_open, fake_video, fake_audio, fake_seek, fake_close };
    void *(*ex_new)(void) = (void *(*)(void))mg_bionic_find("AMediaExtractor_new");
    int (*ex_fd)(void *, int, i64, i64) = (int (*)(void *, int, i64, i64))mg_bionic_find("AMediaExtractor_setDataSourceFd");
    u32 (*ex_count)(void *) = (u32 (*)(void *))mg_bionic_find("AMediaExtractor_getTrackCount");
    void *(*ex_format)(void *, u32) = (void *(*)(void *, u32))mg_bionic_find("AMediaExtractor_getTrackFormat");
    /* (The NDK's types: indexes and sizes are size_t, counts ssize_t, an offset off_t -- 64 bits on the 64-bit ABIs.) */
    int (*ex_select)(void *, size_t) = (int (*)(void *, size_t))mg_bionic_find("AMediaExtractor_selectTrack");
    int (*ex_unselect)(void *, size_t) = (int (*)(void *, size_t))mg_bionic_find("AMediaExtractor_unselectTrack");
    gssize (*ex_read)(void *, u8 *, size_t) = (gssize (*)(void *, u8 *, size_t))mg_bionic_find("AMediaExtractor_readSampleData");
    i64 (*ex_time)(void *) = (i64 (*)(void *))mg_bionic_find("AMediaExtractor_getSampleTime");
    int (*ex_track)(void *) = (int (*)(void *))mg_bionic_find("AMediaExtractor_getSampleTrackIndex");
    u8 (*ex_advance)(void *) = (u8 (*)(void *))mg_bionic_find("AMediaExtractor_advance");
    int (*ex_seek)(void *, i64, int) = (int (*)(void *, i64, int))mg_bionic_find("AMediaExtractor_seekTo");
    int (*ex_delete)(void *) = (int (*)(void *))mg_bionic_find("AMediaExtractor_delete");
    u8 (*fmt_string)(void *, const char *, const char **) = (u8 (*)(void *, const char *, const char **))mg_bionic_find("AMediaFormat_getString");
    u8 (*fmt_i32)(void *, const char *, i32 *) = (u8 (*)(void *, const char *, i32 *))mg_bionic_find("AMediaFormat_getInt32");
    int (*fmt_delete)(void *) = (int (*)(void *))mg_bionic_find("AMediaFormat_delete");
    void *(*codec_new)(const char *) = (void *(*)(const char *))mg_bionic_find("AMediaCodec_createDecoderByType");
    int (*codec_configure)(void *, void *, void *, void *, u32) = (int (*)(void *, void *, void *, void *, u32))mg_bionic_find("AMediaCodec_configure");
    int (*codec_start)(void *) = (int (*)(void *))mg_bionic_find("AMediaCodec_start");
    gssize (*codec_in)(void *, i64) = (gssize (*)(void *, i64))mg_bionic_find("AMediaCodec_dequeueInputBuffer");
    u8 *(*codec_in_buffer)(void *, size_t, size_t *) = (u8 *(*)(void *, size_t, size_t *))mg_bionic_find("AMediaCodec_getInputBuffer");
    int (*codec_queue)(void *, size_t, goff, size_t, u64, u32) = (int (*)(void *, size_t, goff, size_t, u64, u32))mg_bionic_find("AMediaCodec_queueInputBuffer");
    gssize (*codec_out)(void *, buffer_info *, i64) = (gssize (*)(void *, buffer_info *, i64))mg_bionic_find("AMediaCodec_dequeueOutputBuffer");
    u8 *(*codec_out_buffer)(void *, size_t, size_t *) = (u8 *(*)(void *, size_t, size_t *))mg_bionic_find("AMediaCodec_getOutputBuffer");
    int (*codec_release)(void *, size_t, u8) = (int (*)(void *, size_t, u8))mg_bionic_find("AMediaCodec_releaseOutputBuffer");
    int (*codec_delete)(void *) = (int (*)(void *))mg_bionic_find("AMediaCodec_delete");
    const char **key_mime = (const char **)mg_bionic_find("AMEDIAFORMAT_KEY_MIME");
    char *path = mg_sprintf("%s/film-source.bin", scratch);
    u8 bytes[1000], sample[64];
    void *ex, *format, *codec;
    const char *mime = NULL;
    i32 width = 0;
    int fd, video = 0, audio = 0, i;
    i64 last = -1;
    bool ordered = true;
    buffer_info info;
    say("films");
    CHECK(ex_new && ex_fd && codec_new && key_mime && !strcmp(*key_mime, "mime"));
    if (!ex_new || !codec_new) return;
    mg_media_set_host(&fake);
    for (i = 0; i < 1000; i++) bytes[i] = (u8)i;
    CHECK(mg_file_write_all(path, bytes, sizeof(bytes)));
    fd = mg_fd_open_host(path, MG_O_READ);
    ex = ex_new();
    /* A range of a larger file, as a film inside an APK is: that many bytes reach the decoder's own copy. */
    CHECK_INT(ex_fd(ex, fd, 100, 800), 0);
    CHECK_INT((int)g_fake_size, 800);
    CHECK_INT((int)ex_count(ex), 2);
    format = ex_format(ex, 0);
    CHECK(fmt_string(format, "mime", &mime) && mime && !strcmp(mime, "video/avc") && fmt_i32(format, "width", &width) && width == 4);
    fmt_delete(format);
    /* Both tracks, in order of time: three pictures, and five blocks of sound for a tenth of a second at 48 kHz. */
    ex_select(ex, 0);
    ex_select(ex, 1);
    do {
        i64 t = ex_time(ex);
        if (ex_read(ex, sample, sizeof(sample)) <= 0) break;
        if (t < last) ordered = false;
        last = t;
        if (ex_track(ex) == 0) video++;
        else audio++;
    } while (ex_advance(ex));
    CHECK(ordered);
    CHECK_INT(video, 3);
    CHECK_INT(audio, 5);
    CHECK(ex_read(ex, sample, sizeof(sample)) < 0);
    /* The pictures again through a decoder: a notice of the format first, each frame with its time, then the end. */
    ex_seek(ex, 0, 0);
    ex_unselect(ex, 1);
    codec = codec_new("video/avc");
    CHECK(codec != NULL);
    CHECK_INT(codec_configure(codec, NULL, NULL, NULL, 0), 0);
    codec_start(codec);
    CHECK_INT(codec_out(codec, &info, 0), -1);              /* nothing queued yet */
    for (;;) {
        size_t size = 0;
        i32 slot = (i32)codec_in(codec, 0), n;
        u8 *buffer = codec_in_buffer(codec, (size_t)slot, &size);
        n = (i32)ex_read(ex, buffer, size);
        if (n < 0) {
            codec_queue(codec, (size_t)slot, 0, 0, 0, 4);
            break;
        }
        codec_queue(codec, (size_t)slot, 0, (size_t)n, (u64)ex_time(ex), 0);
        ex_advance(ex);
    }
    CHECK_INT(codec_out(codec, &info, 0), -2);
    for (i = 0; i < 3; i++) {
        size_t size = 0;
        i32 slot = (i32)codec_out(codec, &info, 0);
        const u8 *frame = slot >= 0 ? codec_out_buffer(codec, (size_t)slot, &size) : NULL;
        CHECK(slot >= 0 && frame && size == 32 && frame[0] == 10 + i && info.size == 32 && info.time_us == (i64)i * 33333 && !info.flags);
        if (slot >= 0) codec_release(codec, (size_t)slot, 1);
    }
    {
        i32 slot = (i32)codec_out(codec, &info, 0);
        CHECK(slot >= 0 && (info.flags & 4) && !info.size);
        if (slot >= 0) codec_release(codec, (size_t)slot, 0);
    }
    CHECK_INT(codec_out(codec, &info, 0), -1);
    codec_delete(codec);
    /* A decoder is full after a handful of samples nobody has asked the output for, and has room again once one is. */
    ex_seek(ex, 0, 0);
    codec = codec_new("video/avc");
    codec_configure(codec, NULL, NULL, NULL, 0);
    codec_start(codec);
    for (i = 0; i < 64 && codec_in(codec, 0) == 0; i++) {
        size_t size = 0;
        u8 *buffer = codec_in_buffer(codec, 0, &size);
        codec_queue(codec, 0, 0, (size_t)ex_read(ex, buffer, size), 0, 0);
    }
    CHECK(i >= 2 && i <= 16);
    CHECK_INT(codec_in(codec, 0), -1);
    CHECK_INT(codec_out(codec, &info, 0), -2);
    CHECK(codec_out(codec, &info, 0) >= 0);
    CHECK_INT(codec_in(codec, 0), 0);
    codec_delete(codec);
    ex_delete(ex);
    mg_fd_close(fd);
    mg_media_set_host(NULL);
    free(path);
}

/*
 * What libc exports that is not a function, and calls only old or odd code makes: Android 9's 32-bit libc has the page size
 * as data (__page_size, __page_shift), for code built by NDKs that read PAGE_SIZE from it; a crash reporter built so read
 * address 0 for it here. And setpgrp, and ptrace, which an app is refused.
 */
/*
 * Anonymous memory mapped with no access is address space alone (bionic/mg_libc_mem.c): 64 MB of it commits nothing;
 * mprotect commits what it gives access to, and only that; a range with committed and uncommitted pages can be made
 * no-access, and what was written survives that and the access given back; mapped again over itself with no access
 * (MAP_FIXED) it is given back, and zero when given access again; memory mapped with access is committed at once. Where
 * the host does not say what is committed (POSIX), the behaviour alone is checked.
 */
#if MG_GUEST_CODE && !MG_ARCH_ARM32
/* g_abi_nr: the guest ABI's number of each call of syscall()'s and 32-bit ARM's (bionic/mg_syscall_abi.c). */
#include "../src/bionic/mg_syscall_abi.inc"
#endif

/* The guest ABI's number of the call 32-bit ARM numbers `arm`, which the tests below are written in; -1 where it has none. */
static long abi_nr(long arm)
{
#if MG_GUEST_CODE && !MG_ARCH_ARM32
    size_t i;
    for (i = 0; i < MG_COUNT(g_abi_nr); i++)
        if (g_abi_nr[i][1] == arm) return g_abi_nr[i][0];
    return -1;
#else
    return arm;
#endif
}

typedef long (*syscall_fn)(long, long, long, long, long, long, long);
static syscall_fn g_sys;

/* syscall() with 32-bit ARM's number of a call, as the guest's ABI numbers it (ENOSYS for one it has not). */
static long sys(long arm, long a, long b, long c, long d, long e, long f)
{
    long nr = abi_nr(arm);
    return g_sys(nr < 0 ? 100000 : nr, a, b, c, d, e, f);
}

/*
 * syscall() by number for pipes, epoll and eventfd, as Discord's media engine made its event loop (it said "syscall(359) is
 * not supported", and 357, 356, 351): each gives a descriptor that works -- a byte through the pipe, the eventfd's count,
 * the pipe's read end ready in the epoll set. Each call by the ABI's own number (ARM64 has no eventfd, epoll_wait, open or
 * unlink, only their newer forms, which take their place there).
 */
static void test_syscall_fds(const char *scratch)
{
    typedef int (*close_fn)(int);
    typedef long (*io_fn)(int, void *, size_t);
    close_fn close_ = (close_fn)mg_bionic_find("close");
    io_fn write_ = (io_fn)mg_bionic_find("write"), read_ = (io_fn)mg_bionic_find("read");
    int fds[2] = { -1, -1 }, ev, ep, ready;
    u8 b = 0;
    u64 count = 0, one = 1;
    u64 event[2] = { 1 /* EPOLLIN */, 7 }, got[2] = { 0, 0 };   /* epoll_event: events, then data at 8 (at 4 on x86_64, packed) */
    /* syscall()'s arguments are longs, addresses among them, as on the guest's ARM: a long holds an address only where
       both are 32 bits (Windows' x64 build has longs of 32 bits and addresses of 64). */
    if (sizeof(long) < sizeof(void *)) {
        say("syscall() by number: left out, a long does not hold an address on this build");
        return;
    }
    g_sys = (syscall_fn)mg_bionic_find("syscall");
    say("syscall() by number: pipe2, eventfd2, eventfd, epoll_create1, epoll_ctl, epoll_wait");
    CHECK(g_sys && close_ && write_ && read_);
    if (!g_sys || !close_ || !write_ || !read_) return;
#if MG_ARCH_X86_64
    /* (x86_64's epoll_event is packed: its data at 4.) */
    event[0] = 1 | (7ull << 32);
    event[1] = 0;
#endif
    CHECK(sys(359, (long)(mg_addr)fds, 0, 0, 0, 0, 0) == 0 && fds[0] >= 0 && fds[1] >= 0);
    b = 42;
    CHECK(write_(fds[1], &b, 1) == 1);
    ev = (int)sys(356, 0, 0, 0, 0, 0, 0);
    CHECK(ev >= 0 && write_(ev, &one, 8) == 8 && read_(ev, &count, 8) == 8 && count == 1);
    if (ev >= 0) close_(ev);
    if (abi_nr(351) >= 0) {
        ev = (int)sys(351, 3, 0, 0, 0, 0, 0);
        CHECK(ev >= 0 && read_(ev, &count, 8) == 8 && count == 3);
        if (ev >= 0) close_(ev);
    }
    ep = (int)sys(357, 0, 0, 0, 0, 0, 0);
    CHECK(ep >= 0 && sys(251, ep, 1 /* EPOLL_CTL_ADD */, fds[0], (long)(mg_addr)event, 0, 0) == 0);
    /* (epoll_wait where the ABI has it, else epoll_pwait with no mask.) */
    ready = abi_nr(252) >= 0 ? (int)sys(252, ep, (long)(mg_addr)got, 1, 0, 0, 0) : (int)sys(346, ep, (long)(mg_addr)got, 1, 0, 0, 0);
#if MG_ARCH_X86_64
    CHECK(ready == 1 && (got[0] & 1) && (got[0] >> 32) == 7);
#else
    CHECK(ready == 1 && (got[0] & 1) && got[1] == 7);
#endif
    b = 0;
    CHECK(read_(fds[0], &b, 1) == 1 && b == 42);
    {
        /* vmsplice into the pipe from two pieces and out of it into one (VLC's libvlc.so imports it, issue #28); anything
           but a pipe is EBADF. */
        typedef long (*vmsplice_fn)(int, const void *, unsigned long, unsigned);
        vmsplice_fn vmsplice_ = (vmsplice_fn)mg_bionic_find("vmsplice");
        struct { void *base; size_t len; } in[2], out[1];
        char put[] = "abcdef", got6[8] = { 0 };
        in[0].base = put;
        in[0].len = 2;
        in[1].base = put + 2;
        in[1].len = 4;
        out[0].base = got6;
        out[0].len = 6;
        say("vmsplice through the pipe");
        CHECK(vmsplice_ && vmsplice_(fds[1], in, 2, 0) == 6 && vmsplice_(fds[0], out, 1, 0) == 6 && !memcmp(got6, "abcdef", 6));
        CHECK(vmsplice_ && ep >= 0 && vmsplice_(ep, in, 1, 0) == -1);
    }
    /* umask by number, as Go's syscall.Umask asks (Haven's rclone ended on -ENOSYS taken for a mask, issue #42): the mask before. */
    say("syscall() by number: umask");
    CHECK(sys(60, 027, 0, 0, 0, 0, 0) == 022 && sys(60, 022, 0, 0, 0, 0, 0) == 027);
    {
        /*
         * Edge-triggered: every write into an eventfd or a pipe is a new edge, whether or not it was read, as Linux wakes an
         * EPOLLET waiter at each write. mio, tokio's event loop, wakes itself so, through an eventfd it never reads: only
         * its first wake was reported, and Pebrel's SSH sessions took keys late and timed out (issue #31).
         */
        typedef int (*epoll_create1_fn)(int);
        typedef int (*epoll_ctl_fn)(int, int, int, void *);
        typedef int (*epoll_wait_fn)(int, void *, int, int);
        typedef int (*eventfd_fn)(unsigned, int);
        typedef int (*pipe_fn)(int *);
        epoll_create1_fn epoll_create1_ = (epoll_create1_fn)mg_bionic_find("epoll_create1");
        epoll_ctl_fn epoll_ctl_ = (epoll_ctl_fn)mg_bionic_find("epoll_ctl");
        epoll_wait_fn epoll_wait_ = (epoll_wait_fn)mg_bionic_find("epoll_wait");
        eventfd_fn eventfd_ = (eventfd_fn)mg_bionic_find("eventfd");
        pipe_fn pipe_ = (pipe_fn)mg_bionic_find("pipe");
        u64 et[2] = { 0x80000001u /* EPOLLIN | EPOLLET, data 0 */, 0 }, seen[8];
        int e2 = -1, efd = -1, pp[2] = { -1, -1 };
        say("epoll: EPOLLET's edge at every write into an eventfd or a pipe");
        CHECK(epoll_create1_ && epoll_ctl_ && epoll_wait_ && eventfd_ && pipe_);
        if (epoll_create1_ && epoll_ctl_ && epoll_wait_ && eventfd_ && pipe_) {
            e2 = epoll_create1_(0);
            efd = eventfd_(0, 0);
            CHECK(e2 >= 0 && efd >= 0 && pipe_(pp) == 0);
            CHECK(epoll_ctl_(e2, 1, efd, et) == 0 && epoll_ctl_(e2, 1, pp[0], et) == 0 && epoll_wait_(e2, seen, 2, 0) == 0);
            CHECK(write_(efd, &one, 8) == 8 && epoll_wait_(e2, seen, 2, 0) == 1 && epoll_wait_(e2, seen, 2, 0) == 0);
            CHECK(write_(efd, &one, 8) == 8 && epoll_wait_(e2, seen, 2, 0) == 1 && epoll_wait_(e2, seen, 2, 0) == 0);
            b = 7;
            CHECK(write_(pp[1], &b, 1) == 1 && epoll_wait_(e2, seen, 2, 0) == 1 && epoll_wait_(e2, seen, 2, 0) == 0);
            CHECK(write_(pp[1], &b, 1) == 1 && epoll_wait_(e2, seen, 2, 0) == 1 && epoll_wait_(e2, seen, 2, 0) == 0);
            if (e2 >= 0) close_(e2);
            if (efd >= 0) close_(efd);
            if (pp[0] >= 0) close_(pp[0]);
            if (pp[1] >= 0) close_(pp[1]);
        }
    }
    if (ep >= 0) close_(ep);
    close_(fds[0]);
    close_(fds[1]);

    /* Files by number, as TikTok Lite's loader writes its libraries out (syscall(__NR_open)): open, write, close, open
       again, lseek, read, fstat64 (st_size at 48 in ARM's struct stat64, at 44 in x86's, whose long long is 4-aligned, and
       at 48 in the 64-bit ABIs' struct stat, 144 bytes on x86_64), syncfs (and EBADF for a descriptor not open, as Google
       Maps asks), close, unlink; and sched_getaffinity, whose raw call says the mask's size. (Each by the ABI's own number:
       openat and unlinkat where it has no open or unlink, ARM64.) */
    {
        enum { ST_SIZE_AT = MG_ARCH_X86 ? 44 : 48 };
        const char *file = "/syscall-files/written.bin";
        char back[4] = { 0 };
        u8 st[160], mask[16];
        int fd;
        mg_fs_mount("/syscall-files", scratch);
        say("syscall() by number: open, write, read, lseek, fstat64, syncfs, close, unlink, sched_getaffinity");
#define OPEN_(path, flags, mode) (abi_nr(5) >= 0 ? sys(5, (long)(mg_addr)(path), flags, mode, 0, 0, 0) \
                                                : sys(322, -100 /* AT_FDCWD */, (long)(mg_addr)(path), flags, mode, 0, 0))
        fd = (int)OPEN_(file, 01 | 0100 | 01000, 0600);   /* O_WRONLY | O_CREAT | O_TRUNC */
        CHECK(fd >= 0 && sys(4, fd, (long)(mg_addr)"megler", 6, 0, 0, 0) == 6 && sys(6, fd, 0, 0, 0, 0, 0) == 0);
        fd = (int)OPEN_(file, 0, 0);
        CHECK(fd >= 0 && sys(19, fd, 2, 0, 0, 0, 0) == 2 && sys(3, fd, (long)(mg_addr)back, 4, 0, 0, 0) == 4 && !memcmp(back, "gler", 4));
        memset(st, 0, sizeof(st));
        CHECK(fd >= 0 && sys(197, fd, (long)(mg_addr)st, 0, 0, 0, 0) == 0 && mg_rd32(st + ST_SIZE_AT) == 6);
        CHECK(fd >= 0 && sys(373, fd, 0, 0, 0, 0, 0) == 0 && sys(373, 999, 0, 0, 0, 0, 0) == -1);
        CHECK(fd >= 0 && sys(6, fd, 0, 0, 0, 0, 0) == 0
              && (abi_nr(10) >= 0 ? sys(10, (long)(mg_addr)file, 0, 0, 0, 0, 0) : sys(328, -100, (long)(mg_addr)file, 0, 0, 0, 0)) == 0);
        CHECK(OPEN_(file, 0, 0) == -1);
#undef OPEN_
        memset(mask, 0, sizeof(mask));
        CHECK(sys(242, 0, sizeof(mask), (long)(mg_addr)mask, 0, 0, 0) == 4 && mask[0] != 0 && sys(241, 0, sizeof(mask), (long)(mg_addr)mask, 0, 0, 0) == 0);
    }
}

#if defined(MG_WP81) && MG_ARCH_ARM32
static void test_wp81_code(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*munmap_fn)(void *, size_t);
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    enum { NONE = 0, RW = 3, RX = 5, PRIVATE = 2, ANONYMOUS = 32 };
    say("WP81: only live guest mappings qualify for the executable page check");
    CHECK(mmap_ && mprotect_ && munmap_);
    if (!mmap_ || !mprotect_ || !munmap_) return;
    CHECK(!mg_mmap_live_page(&mmap_));
    u8 *p = (u8 *)mmap_(NULL, 3 * MG_PAGE, RW, PRIVATE | ANONYMOUS, -1, 0);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) return;
    /* RedReader .25, guest PC 747a9a08. Also exercise the last word of an RX page. */
    mg_wr32(p + 0xa08, 0xe739f213);
    mg_wr32(p + 0xa0c, 0xe0653299);
    mg_wr32(p + MG_PAGE - 4, 0xe739f213);
    mg_wr32(p + 0x6b0, 0xe79ac00c);
    mg_wr32(p + 0x6b4, 0xe12fff3c);
    CHECK(mprotect_(p, MG_PAGE, RX) == 0);
    CHECK(mg_mmap_live_page(p + 0x6b0));
    CHECK(mprotect_(p + MG_PAGE, MG_PAGE, NONE) == 0);
    CHECK(!mg_mmap_live_page(p + MG_PAGE));
    {
        mg_addr regs[16] = {0, 0, 12, 0xa10, 12, 0x75adeb11, 0, 0, 0x1420, 11};
        u32 flags = 0x20000010;
        const u8 *last = p + MG_PAGE - 4, *pair = p + 0xa08;
        CHECK(wp_context_div(mg_rd32(last), last, 4, (mg_addr)last, regs, &flags) == (mg_addr)p + MG_PAGE);
        CHECK(regs[9] == 214 && regs[5] == 0x75adeb11 && flags == 0x20000010);
        regs[9] = 11;
        CHECK(wp_context_div(mg_rd32(pair), pair, 8, (mg_addr)pair, regs, &flags) == (mg_addr)p + 0xa10);
        CHECK(regs[9] == 214 && regs[5] == 8 && flags == 0x20000010);
    }
    CHECK(munmap_(p + MG_PAGE, MG_PAGE) == 0);
    CHECK(!mg_mmap_live_page(p + MG_PAGE));
    CHECK(mg_mmap_live_page(p + MG_PAGE - 4) && mg_mmap_live_page(p + 2 * MG_PAGE));
    CHECK(munmap_(p, 3 * MG_PAGE) == 0);
    CHECK(!mg_mmap_live_page(p + 0x6b0));
}
#endif

static void test_mmap_commit(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*munmap_fn)(void *, size_t);
    enum { NONE = 0, RW = 3, PRIVATE = 0x02, ANONYMOUS = 0x20, FIXED = 0x10, MB = 1 << 20 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    u8 *p, *q;
    i64 c, c0;
    say("mmap: no access is address space alone, committed when given access");
    CHECK(mmap_ && mprotect_ && munmap_);
    if (!mmap_ || !mprotect_ || !munmap_) return;
    /* Inline hooks must see failure, not permission to overwrite a host
     * bionic implementation. Neither request may change the host page. */
    {
        void *host_page = (void *)MG_ALIGN_DOWN((mg_addr)test_mmap_commit, (mg_addr)MG_PAGE);
        typedef int *(*errno_fn)(void);
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        CHECK(host_page && errno_);
        if (host_page && errno_) {
            CHECK(mprotect_(host_page, MG_PAGE, 5) == -1 && *errno_() == 13);
            CHECK(mprotect_(host_page, MG_PAGE, 7) == -1 && *errno_() == 13);
        }
    }
    p = (u8 *)mmap_(NULL, 64 * MB, NONE, PRIVATE | ANONYMOUS, -1, 0);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) return;
    c0 = mg_mem_committed(p, 64 * MB);
    CHECK(c0 == -1 || c0 == 0);
    CHECK(mprotect_(p + MB, MB, RW) == 0);
    c = mg_mem_committed(p, 64 * MB);
    CHECK(c == -1 || c == MB);
    say("  64 MB with no access: %lld bytes committed (-1: the host does not say); 1 MB of it given access: %lld", (long long)c0, (long long)c);
    p[MB] = 7;
    p[2 * MB - 1] = 9;
    CHECK(mprotect_(p, 64 * MB, NONE) == 0);
    CHECK(mprotect_(p + MB, MB, RW) == 0 && p[MB] == 7 && p[2 * MB - 1] == 9);
    CHECK(mmap_(p + MB, MB, NONE, PRIVATE | ANONYMOUS | FIXED, -1, 0) == p + MB);
    c = mg_mem_committed(p, 64 * MB);
    CHECK(c == -1 || c == 0);
    CHECK(mprotect_(p + MB, MB, RW) == 0 && p[MB] == 0 && p[2 * MB - 1] == 0);
    /* An address inside a page: EINVAL, and the page it is in keeps its access (Gojek's guard page at an unaligned address). */
    {
        typedef int *(*errno_fn)(void);
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        CHECK(errno_ != NULL);
        if (errno_) {
            *errno_() = 0;
            CHECK(mprotect_(p + MB + MG_PAGE + 25, MG_PAGE, NONE) == -1 && *errno_() == 22);
            p[MB + MG_PAGE] = 5;
            p[MB + 2 * MG_PAGE + 24] = 6;
            CHECK(p[MB + MG_PAGE] == 5 && p[MB + 2 * MG_PAGE + 24] == 6);
            CHECK(mprotect_(p + MB + MG_PAGE, MG_PAGE + 25, RW) == 0);
        }
    }
    CHECK(munmap_(p, 64 * MB) == 0);
    q = (u8 *)mmap_(NULL, MB, RW, PRIVATE | ANONYMOUS, -1, 0);
    CHECK(q && q != (u8 *)(mg_addr)-1);
    if (q && q != (u8 *)(mg_addr)-1) {
        c = mg_mem_committed(q, MB);
        CHECK(c == -1 || c == MB);
        CHECK(q[0] == 0 && q[MB - 1] == 0);
        munmap_(q, MB);
    }
}

/*
 * A big reservation is made of pieces on the host (bionic/mg_libc_mem.c, "pieces"): what the app unmaps of it goes back to
 * the system a piece at a time, there for another reservation at once -- Chrome's linker reserves 192 MB for its
 * libchrome.so and unmaps what the library did not take -- while access, commit and decommit go over the pieces as over
 * one reservation, and a piece unmapped in the middle leaves two mappings that both work. Tried on any host
 * (mg_mmap_set_pieces), as a 32-bit one has them.
 */
static void test_mmap_pieces(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*munmap_fn)(void *, size_t);
    enum { NONE = 0, RW = 3, PRIVATE = 0x02, ANONYMOUS = 0x20, FIXED = 0x10, MB = 1 << 20, RANGE = 40 * MB };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    u64 given = mg_mmap_pieces_given(), kept = mg_mmap_kept_unmapped();
    u8 *p, *q;
    i64 c;
    say("mmap: a big reservation is pieces, and what the app unmaps of it goes back to the system");
    CHECK(mmap_ && mprotect_ && munmap_);
    if (!mmap_ || !mprotect_ || !munmap_) return;
    mg_mmap_set_pieces(1);
    p = (u8 *)mmap_(NULL, RANGE, NONE, PRIVATE | ANONYMOUS, -1, 0);
    mg_mmap_set_pieces(-1);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) return;
    /* Access, commit and decommit over three pieces and more. */
    CHECK(mprotect_(p + MB / 2, 3 * MB, RW) == 0);
    p[MB / 2] = 1;
    p[2 * MB] = 2;
    p[3 * MB + MB / 2 - 1] = 3;
    c = mg_mem_committed(p, RANGE);
    CHECK(c == -1 || c == 3 * MB);
    CHECK(mmap_(p + MB / 2, 3 * MB, NONE, PRIVATE | ANONYMOUS | FIXED, -1, 0) == p + MB / 2);
    c = mg_mem_committed(p, RANGE);
    CHECK(c == -1 || c == 0);
    CHECK(mprotect_(p + MB / 2, 3 * MB, RW) == 0 && p[MB / 2] == 0 && p[2 * MB] == 0 && p[3 * MB + MB / 2 - 1] == 0);
    /* Its end unmapped from 5.5 MB on: the piece it keeps a page of stays, the 34 MB after it are the system's again. */
    CHECK(munmap_(p + 5 * MB + MB / 2, RANGE - 5 * MB - MB / 2) == 0);
    CHECK(mg_mmap_pieces_given() - given == RANGE - 6 * MB);
    CHECK(mg_mmap_kept_unmapped() - kept <= MB);
    q = (u8 *)mg_mem_reserve_at(p + 6 * MB, RANGE - 6 * MB);
    CHECK(q == p + 6 * MB);
    if (q) mg_mem_release(q, RANGE - 6 * MB);
    say("  40 MB reserved, the last 34.5 of it unmapped: %u MB given back, %u KB kept", (unsigned)((mg_mmap_pieces_given() - given) >> 20),
        (unsigned)((mg_mmap_kept_unmapped() - kept) >> 10));
    /* A piece in the middle: given back, and what is on either side of it works as before. */
    CHECK(munmap_(p + 2 * MB, MB) == 0);
    CHECK(mg_mmap_pieces_given() - given == RANGE - 5 * MB);
    q = (u8 *)mg_mem_reserve_at(p + 2 * MB, MB);
    CHECK(q == p + 2 * MB);
    if (q) mg_mem_release(q, MB);
    p[MB / 2] = 4;
    p[3 * MB] = 5;
    CHECK(p[MB / 2] == 4 && p[3 * MB] == 5);
    CHECK(mprotect_(p + 3 * MB, 2 * MB, RW) == 0);
    p[5 * MB - 1] = 6;
    CHECK(p[5 * MB - 1] == 6);
    /* The rest unmapped at once, over both: all of it goes back. */
    CHECK(munmap_(p, 6 * MB) == 0);
    CHECK(mg_mmap_pieces_given() - given == RANGE - 5 * MB);
    CHECK(mg_mmap_kept_unmapped() == kept);
    q = (u8 *)mg_mem_reserve_at(p, RANGE);
    CHECK(q == p);
    if (q) mg_mem_release(q, RANGE);
    /* A small reservation stays one, as before. */
    mg_mmap_set_pieces(1);
    p = (u8 *)mmap_(NULL, 4 * MB, NONE, PRIVATE | ANONYMOUS, -1, 0);
    mg_mmap_set_pieces(-1);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (p && p != (u8 *)(mg_addr)-1) {
        CHECK(munmap_(p + MB, 3 * MB) == 0 && mg_mmap_pieces_given() - given == RANGE - 5 * MB);
        CHECK(munmap_(p, MB) == 0);
    }
}

/*
 * ART's main space is pieces too where its heap has a growth limit below its capacity (bionic/mg_libc_mem.c,
 * mg_mmap_set_heap_pieces): an ashmem region named "dalvik-main space", mapped private and writable, its end made no-access
 * past the heap's starting size (RosAllocSpace) and opened again as the heap grows (MallocSpace::MoreCore), and the part
 * past the growth limit unmapped as Heap::ClampGrowthLimit unmaps it -- those pieces are the system's again, and what the
 * heap wrote below the limit is still there. A region of another name stays one reservation, as before.
 */
static void test_mmap_heap_pieces(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*close_fn)(int);
    enum { NONE = 0, RW = 3, PRIVATE = 0x02, MB = 1 << 20, CAPACITY = 40 * MB, LIMIT = 24 * MB, START = 4 * MB };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    u64 given = mg_mmap_pieces_given();
    u8 *p, *q;
    int fd;
    say("mmap: ART's main space is pieces where its heap has a growth limit, and its end goes back as the limit is clamped");
    CHECK(mmap_ && mprotect_ && munmap_ && close_);
    if (!mmap_ || !mprotect_ || !munmap_ || !close_) return;
    fd = mg_fd_shm_create("dalvik-main space", CAPACITY);
    CHECK(fd >= 0);
    if (fd < 0) return;
    mg_mmap_set_pieces(1);
    mg_mmap_set_heap_pieces(1);
    p = (u8 *)mmap_(NULL, CAPACITY, RW, PRIVATE, fd, 0);
    mg_mmap_set_heap_pieces(0);
    mg_mmap_set_pieces(-1);
    close_(fd);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) return;
    /* The heap's start, its end no-access, and the heap grown over three pieces and more. */
    CHECK(mprotect_(p + START, CAPACITY - START, NONE) == 0);
    p[0] = 1;
    p[START - 1] = 2;
    CHECK(p[MB] == 0);
    CHECK(mprotect_(p + START, 8 * MB, RW) == 0);
    p[START + 6 * MB + 5] = 3;
    /* Clamped at the growth limit: the pieces past it go back, the heap's bytes stay. */
    CHECK(munmap_(p + LIMIT, CAPACITY - LIMIT) == 0);
    CHECK(mg_mmap_pieces_given() - given == CAPACITY - LIMIT);
    q = (u8 *)mg_mem_reserve_at(p + LIMIT, CAPACITY - LIMIT);
    CHECK(q == p + LIMIT);
    if (q) mg_mem_release(q, CAPACITY - LIMIT);
    CHECK(p[0] == 1 && p[START - 1] == 2 && p[START + 6 * MB + 5] == 3);
    say("  a main space of 40 MB clamped at 24: %u MB given back", (unsigned)((mg_mmap_pieces_given() - given) >> 20));
    CHECK(munmap_(p, LIMIT) == 0);
    given = mg_mmap_pieces_given();
    /* Another of ART's spaces: one reservation, its end's addresses kept until the rest goes. */
    fd = mg_fd_shm_create("dalvik-non moving space", CAPACITY);
    CHECK(fd >= 0);
    if (fd < 0) return;
    mg_mmap_set_pieces(1);
    mg_mmap_set_heap_pieces(1);
    p = (u8 *)mmap_(NULL, CAPACITY, RW, PRIVATE, fd, 0);
    mg_mmap_set_heap_pieces(0);
    mg_mmap_set_pieces(-1);
    close_(fd);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) return;
    CHECK(munmap_(p + LIMIT, CAPACITY - LIMIT) == 0);
    CHECK(mg_mmap_pieces_given() == given);
    CHECK(munmap_(p, LIMIT) == 0);
}

/*
 * The census of the app's mappings (mg_mmap_census) says a private mapping of shared memory by its name -- each of ART's
 * spaces is one, "dalvik-main space" and the rest, all "libart.so (anonymous)" before -- with what of it is no-access and
 * what is not committed (given back by madvise).
 */
static void test_mmap_census_names(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*madvise_fn)(void *, size_t, int);
    typedef int (*close_fn)(int);
    enum { NONE = 0, RW = 3, PRIVATE = 0x02, DONTNEED = 4, MB = 1 << 20, SIZE = 32 * MB, OPEN = 8 * MB };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    madvise_fn madvise_ = (madvise_fn)mg_bionic_find("madvise");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    char line[1400];
    const char *at;
    u8 *p;
    int fd;
    say("mmap: the census of the app's mappings names ART's spaces, with what of them is no-access and not committed");
    CHECK(mmap_ && mprotect_ && munmap_ && madvise_ && close_);
    if (!mmap_ || !mprotect_ || !munmap_ || !madvise_ || !close_) return;
    fd = mg_fd_shm_create("dalvik-census space", SIZE);
    CHECK(fd >= 0);
    if (fd < 0) return;
    p = (u8 *)mmap_(NULL, SIZE, RW, PRIVATE, fd, 0);
    close_(fd);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) return;
    CHECK(mprotect_(p + OPEN, SIZE - OPEN, NONE) == 0);
    p[0] = 1;
    p[OPEN - 1] = 2;
    CHECK(madvise_(p + 2 * MB, 2 * MB, DONTNEED) == 0);
    mg_mmap_census(line, sizeof(line));
    at = strstr(line, "dalvik-census space ");
    CHECK(at != NULL);
    if (at) {
        CHECK(!strncmp(at, "dalvik-census space 8 MB (anonymous, ", 37));
        CHECK(strstr(at, "; 24 MB no access") != NULL && strstr(at, "; 24 MB no access") < strchr(at, ')'));
        /* (Where the host says what is reserved and not committed: Windows; POSIX's says nothing.) */
#if MG_HOST_WINDOWS
        CHECK(strstr(at, " MB not committed") != NULL && strstr(at, " MB not committed") < strchr(at, ')'));
#endif
    }
    say("  %.*s", at ? (int)(strchr(at, ')') ? strchr(at, ')') - at + 1 : 80) : 0, at ? at : "");
    CHECK(munmap_(p, SIZE) == 0);
}

/*
 * What is big and lasts is reserved at the top of what is free on a 32-bit host (bionic/mg_libc_mem.c, "where what is big and
 * lasts goes"), tried here on any host (mg_mmap_set_high, mg_mmap_set_pieces): a big reservation of pieces, as Chrome's
 * linker makes one for each process's libchrome.so, lies above the small reservations made after it, and given back whole --
 * as a process's copy is when the process ends -- its range is not where the small ones that follow go but where the next
 * big one does. (Windows hands out every other reservation from the bottom up; Linux places every mapping downward from the
 * top, and qemu's from the bottom, so there the small ones may take the range: that much is asked of Windows alone.)
 */
static void test_mmap_lasting(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    enum { NONE = 0, PRIVATE = 0x02, ANONYMOUS = 0x20, MB = 1 << 20, RANGE = 48 * MB, SMALL = 16 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    u8 *p, *q = NULL, *small[SMALL];
    int i, inside = 0;
    say("mmap: a big reservation lasts, at the top of what is free, and the next goes where one given back was");
    CHECK(mmap_ && munmap_);
    if (!mmap_ || !munmap_) return;
    mg_mmap_set_pieces(1);
    mg_mmap_set_high(1);
    p = (u8 *)mmap_(NULL, RANGE, NONE, PRIVATE | ANONYMOUS, -1, 0);
    mg_mmap_set_high(-1);
    mg_mmap_set_pieces(-1);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) return;
    for (i = 0; i < SMALL; i++) small[i] = (u8 *)mg_mem_reserve(MB);
    CHECK(small[0] != NULL);
#if MG_HOST_WINDOWS
    CHECK(small[0] < p);
#endif
    /* The process ends: its range unmapped whole, every piece back to the system; the small reservations made then go elsewhere. */
    CHECK(munmap_(p, RANGE) == 0);
    for (i = 0; i < SMALL; i++) {
        if (small[i]) mg_mem_release(small[i], MB);
        small[i] = (u8 *)mg_mem_reserve(MB);
        if (small[i] && small[i] + MB > p && small[i] < p + RANGE) inside++;
    }
#if MG_HOST_WINDOWS
    CHECK(inside == 0);
#endif
    mg_mmap_set_pieces(1);
    mg_mmap_set_high(1);
    q = (u8 *)mmap_(NULL, RANGE, NONE, PRIVATE | ANONYMOUS, -1, 0);
    mg_mmap_set_high(-1);
    mg_mmap_set_pieces(-1);
    CHECK(q && q != (u8 *)(mg_addr)-1);
#if MG_HOST_WINDOWS
    CHECK(q == p);
#endif
    say("  48 MB at %p, above the small reservations; given back, %d of the next %d small ones in its range, and the next 48 MB at %p",
        (void *)p, inside, SMALL, (void *)q);
    if (q && q != (u8 *)(mg_addr)-1) CHECK(munmap_(q, RANGE) == 0);
    for (i = 0; i < SMALL; i++)
        if (small[i]) mg_mem_release(small[i], MB);
    /* Not asked for at the top: a reservation as any other. */
    mg_mmap_set_high(0);
    p = (u8 *)mg_mem_reserve_lasting(MB);
    mg_mmap_set_high(-1);
    CHECK(p != NULL);
    if (p) mg_mem_release(p, MB);
}

/*
 * The two ends (bionic/mg_libc_mem.c): the app's mappings -- one as V8 asks for its pages, lined up as its address says --
 * and its views of shared memory go at the top of what is free, the core's and the system's reservations at the bottom,
 * tried here on any host (mg_mmap_set_high, mg_mmap_set_app_high); and the address map is said (mg_host_address_map). Under
 * the flag mmap-low (set_app_high(0)) an app's mapping goes where the host puts it, as before. That much is asked of
 * Windows alone: Linux places every mapping from the top down, qemu from the bottom up.
 */
static void test_mmap_two_ends(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    enum { NONE = 0, RW = 3, PRIVATE = 0x02, ANONYMOUS = 0x20, MB = 1 << 20, PAGE256 = 256 << 10 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    u8 *low, *p, *q, *v = NULL, *plain;
    void *view_base = NULL;
    mg_section *s;
    u32 high_views;
    say("mmap: the app's mappings and views at the top of what is free, the core's at the bottom; the address map");
    CHECK(mmap_ && munmap_);
    if (!mmap_ || !munmap_) return;
    low = (u8 *)mg_mem_reserve(MB);
    CHECK(low != NULL);
    mg_mmap_set_high(1);
    mg_mmap_set_app_high(1);
    p = (u8 *)mmap_(NULL, MB, RW, PRIVATE | ANONYMOUS, -1, 0);
    /* (As V8 asks for a page of its heap: no access, at an address of its own lined up on 256 KB, not followed but lined up.) */
    q = (u8 *)mmap_((void *)(mg_addr)0x23440000u, PAGE256, NONE, PRIVATE | ANONYMOUS, -1, 0);
    high_views = mg_views_high_made();
    s = mg_section_create(MB);
    if (s) v = (u8 *)mg_section_map(s, 0, MB, true, &view_base);
    mg_mmap_set_app_high(0);
    plain = (u8 *)mmap_(NULL, MB, RW, PRIVATE | ANONYMOUS, -1, 0);
    mg_mmap_set_app_high(-1);
    mg_mmap_set_high(-1);
    CHECK(p && p != (u8 *)(mg_addr)-1 && q && q != (u8 *)(mg_addr)-1 && plain && plain != (u8 *)(mg_addr)-1);
    CHECK(s != NULL && v != NULL);
    if (q && q != (u8 *)(mg_addr)-1) CHECK(((mg_addr)q & (PAGE256 - 1)) == 0);
#if MG_HOST_WINDOWS
    /* (A 64-bit host follows every address asked for, where V8's page then is.) */
    CHECK(low && p > low && (sizeof(void *) != 4 || q > low) && plain < p);
    CHECK(v > low && mg_views_high_made() == high_views + 1);
#endif
    say("  the core's reservation at %p, the app's mapping at %p, a page of V8's at %p, a view at %p; under mmap-low at %p", (void *)low,
        (void *)p, (void *)q, (void *)v, (void *)plain);
    if (p) p[MB - 1] = 1;
    mg_host_address_map("the test of the two ends", true);
    if (p && p != (u8 *)(mg_addr)-1) CHECK(munmap_(p, MB) == 0);
    if (q && q != (u8 *)(mg_addr)-1) CHECK(munmap_(q, PAGE256) == 0);
    if (plain && plain != (u8 *)(mg_addr)-1) CHECK(munmap_(plain, MB) == 0);
    if (v) mg_section_unmap(view_base, MB);
    if (s) mg_section_close(s);
    if (low) mg_mem_release(low, MB);
}

/*
 * Memory running short, the level the app is told (drivers/mg_java.c, mg_java_trim_level: onTrimMemory's RUNNING levels), on
 * the measures of X's 758 log on a Lumia 950 (the addresses free and their largest stretch every ten seconds, up to its end in
 * V8's out-of-memory crash) and of its Lumia 930 log (896 MB in use of a 900 MB limit).
 */
static void test_trim_level(void)
{
    static const struct { u32 free_mb, largest; int want; } x758[] = {
        { 808, 309, 0 }, { 593, 131, 0 }, { 433, 131, 0 }, { 301, 131, 5 }, { 231, 124, 10 }, { 212, 124, 10 },
        { 176, 117, 10 }, { 139, 79, 15 }, { 108, 37, 15 }, { 84, 6, 15 }, { 350, 20, 15 }, { 450, 10, 0 },
    };
    bool back = false;
    unsigned i;
    say("memory: the onTrimMemory level the app is told as its addresses or its limit run short");
    for (i = 0; i < MG_COUNT(x758); i++) {
        const int got = mg_java_trim_level(true, x758[i].free_mb, x758[i].largest, 0, 0, &back);
        if (got != x758[i].want) say("  %u MB free, the largest stretch %u: level %d, wanted %d", x758[i].free_mb, x758[i].largest, got, x758[i].want);
        CHECK_INT(got, x758[i].want);
    }
    /* (Room again only from 512 MB free and under 70% of the limit: between, the level told stays.) */
    CHECK_INT(mg_java_trim_level(true, 450, 300, 0, 0, &back), 0);
    CHECK(!back);
    CHECK_INT(mg_java_trim_level(true, 600, 300, 0, 0, &back), 0);
    CHECK(back);
    /* By the use against the limit: the Lumia 930's 896 of 900 MB critical, X's 768 of 1536 nothing; the worse of the two. */
    CHECK_INT(mg_java_trim_level(false, 0, 0, (u64)896 << 20, (u64)900 << 20, &back), 15);
    CHECK_INT(mg_java_trim_level(false, 0, 0, (u64)768 << 20, (u64)1536 << 20, &back), 0);
    CHECK(back);
    CHECK_INT(mg_java_trim_level(false, 0, 0, (u64)1300 << 20, (u64)1536 << 20, &back), 5);
    CHECK_INT(mg_java_trim_level(true, 301, 131, (u64)1400 << 20, (u64)1536 << 20, &back), 10);
#ifdef MG_WP81
    CHECK_INT(mg_java_trim_level(false, 0, 0, 230, 390, &back), 0);
    CHECK(back);
    CHECK_INT(mg_java_trim_level(false, 0, 0, 250, 390, &back), 0);
    CHECK(!back);
    CHECK_INT(mg_java_trim_level(false, 0, 0, 266, 390, &back), 5);
    CHECK_INT(mg_java_trim_level(false, 0, 0, 301, 390, &back), 10);
    CHECK_INT(mg_java_trim_level(false, 0, 0, 332, 390, &back), 15);
    CHECK_INT(mg_java_trim_level(true, 120, 60, 266, 390, &back), 15);
#endif
    CHECK_INT(mg_java_trim_level(false, 0, 0, 0, 0, &back), 0);
    CHECK(back);
}

/* Where abort() was asked for (mg_core_stack_said): the caller named first, as the log says it before the process ends. */
static void test_stack_said(void)
{
    char out[600];
    say("abort: its caller and the stack are said");
    mg_core_stack_said((mg_addr)(void *)test_stack_said + 8, out, sizeof(out));
    CHECK(strstr(out, ", called from ") == out && strlen(out) > 16);
    say("  %s", out);
}

/*
 * An address asked for with access, on a 32-bit host (bionic/mg_libc_mem.c, hint_followed): followed near the code that asks
 * (LuaJIT's machine code, which its jumps must reach), not far from it (V8's and Oilpan's pages at random addresses, which
 * cut up the middle of Chrome's addresses). Where the range asked for is not free there is nothing to see, and nothing is
 * checked. A 64-bit host follows every address.
 */
static void test_mmap_hint_near(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    enum { RW = 3, PRIVATE = 0x02, ANONYMOUS = 0x20, SIZE = 256 << 10, MB = 1 << 20 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    const mg_addr code = (mg_addr)(void *)test_mmap_hint_near & ~(mg_addr)(SIZE - 1);
    u8 *near_hint = (u8 *)(code + 8 * MB), *far_hint = (u8 *)(code >= 0x40000000u ? code - 0x30000000u : code + 0x30000000u), *p, *q;
    bool near_free, far_free;
    say("mmap: an address asked for with access is followed near the caller's code, not far from it");
    CHECK(mmap_ && munmap_);
    if (!mmap_ || !munmap_) return;
    q = (u8 *)mg_mem_reserve_at(near_hint, SIZE);
    near_free = q == near_hint;
    if (q) mg_mem_release(q, SIZE);
    q = (u8 *)mg_mem_reserve_at(far_hint, SIZE);
    far_free = q == far_hint;
    if (q) mg_mem_release(q, SIZE);
    p = (u8 *)mmap_(near_hint, SIZE, RW, PRIVATE | ANONYMOUS, -1, 0);
    q = (u8 *)mmap_(far_hint, SIZE, RW, PRIVATE | ANONYMOUS, -1, 0);
    CHECK(p && p != (u8 *)(mg_addr)-1 && q && q != (u8 *)(mg_addr)-1);
    if (near_free) CHECK(p == near_hint);
    if (far_free && sizeof(void *) == 4) CHECK(q != far_hint);
    if (far_free && sizeof(void *) != 4) CHECK(q == far_hint);
    say("  near the code (%p, %s): at %p; far from it (%p, %s): at %p", (void *)near_hint, near_free ? "free" : "taken", (void *)p,
        (void *)far_hint, far_free ? "free" : "taken", (void *)q);
    if (p && p != (u8 *)(mg_addr)-1) CHECK(munmap_(p, SIZE) == 0);
    if (q && q != (u8 *)(mg_addr)-1) CHECK(munmap_(q, SIZE) == 0);
}

/*
 * A file mapped read-only and shared is a view of the file (bionic/mg_libc_mem.c, mg_fd_file_map): its bytes from a
 * page's offset, none of it memory of the process's own (on Windows, where that is said); a mapping that reaches past the
 * file's end is a copy, zero past it, as before; unmapped like any other.
 */
static void test_mmap_file(const char *scratch)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*close_fn)(int);
    enum { READ = 1, SHARED = 0x01, CHUNK = 65536, LEN = 3 * 65536 + 100 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    char *path = mg_sprintf("%s/mapped.bin", scratch);
    u8 *data = (u8 *)mg_alloc(LEN), *p, *q;
    mg_file *f;
    int err = 0, fd, i;
    bool same = true;
    i64 c;
    say("mmap: a file read-only and shared is a view of the file");
    for (i = 0; i < LEN; i++) data[i] = (u8)(i * 7 + (i >> 8));
    f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, data, LEN, &err) == LEN);
    if (f) mg_file_close(f);
    fd = mg_fd_open_host(path, MG_O_READ);
    CHECK(mmap_ && munmap_ && close_ && fd >= 0);
    if (mmap_ && munmap_ && close_ && fd >= 0) {
        p = (u8 *)mmap_(NULL, 2 * CHUNK, READ, SHARED, fd, 4096);
        CHECK(p && p != (u8 *)(mg_addr)-1);
        if (p && p != (u8 *)(mg_addr)-1) {
            for (i = 0; i < 2 * CHUNK; i++)
                if (p[i] != data[4096 + i]) same = false;
            CHECK(same);
            c = mg_mem_committed(p, 2 * CHUNK);
            CHECK(c == -1 || c == 0);
            say("  128 KB of it from 4 KB on: %s; %lld bytes of the process's own (-1: the host does not say)", same ? "its bytes" : "NOT its bytes",
                (long long)c);
            CHECK(munmap_(p, 2 * CHUNK) == 0);
        }
        q = (u8 *)mmap_(NULL, CHUNK, READ, SHARED, fd, 3 * CHUNK);
        CHECK(q && q != (u8 *)(mg_addr)-1);
        if (q && q != (u8 *)(mg_addr)-1) {
            CHECK(q[0] == data[3 * CHUNK] && q[99] == data[3 * CHUNK + 99] && q[100] == 0 && q[CHUNK - 1] == 0);
            CHECK(munmap_(q, CHUNK) == 0);
        }
        /* Its end in whole pages, as ART's MemMap asks for a file (mg_libc_io.c, view_bytes): a view still, zero past the end. */
        {
            u64 files0 = 0, files1 = 0;
            mg_mmap_usage(NULL, &files0);
            q = (u8 *)mmap_(NULL, 4096, READ, SHARED, fd, 3 * CHUNK);
            mg_mmap_usage(NULL, &files1);
            CHECK(q && q != (u8 *)(mg_addr)-1 && files1 == files0);
            if (q && q != (u8 *)(mg_addr)-1) {
                CHECK(q[0] == data[3 * CHUNK] && q[99] == data[3 * CHUNK + 99] && q[100] == 0 && q[4095] == 0);
                CHECK(munmap_(q, 4096) == 0);
            }
        }
        close_(fd);
    }
    free(data);
    free(path);
}

/*
 * A private mapping of a file the Java runtime's code makes is a copy-on-write view of it (bionic/mg_libc_mem.c,
 * region.cow; the tests' mg_mmap_set_cow_any for any code): mapped read-write, its bytes are the file's and none of it the
 * process's memory (on Windows, where that is said); a page written becomes a copy of its own and keeps what was written,
 * the file and the other pages as they were, through mprotect read-only and read-write again; another such mapping of the
 * file sees the file's bytes, not what the first wrote; unmapped like any other.
 */
static void test_mmap_cow(const char *scratch)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*close_fn)(int);
    enum { READ = 1, WRITE = 2, PRIVATE = 0x02, PAGE = 4096, LEN = 5 * 4096 + 77 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    char *path = mg_sprintf("%s/cow.bin", scratch);
    u8 *data = (u8 *)mg_alloc(LEN), *back = NULL, *p, *q;
    mg_file *f;
    size_t back_size = 0;
    int err = 0, fd, i;
    bool same = true, rest = true;
    i64 c;
    say("mmap: a private mapping of a file the runtime makes is a copy-on-write view of it");
    for (i = 0; i < LEN; i++) data[i] = (u8)(i * 11 + (i >> 9));
    f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, data, LEN, &err) == LEN);
    if (f) mg_file_close(f);
    fd = mg_fd_open_host(path, MG_O_READ);
    CHECK(mmap_ && munmap_ && mprotect_ && close_ && fd >= 0);
    if (!mmap_ || !munmap_ || !mprotect_ || !close_ || fd < 0) goto out;
    mg_mmap_set_cow_any(1);
    p = (u8 *)mmap_(NULL, 4 * PAGE, READ | WRITE, PRIVATE, fd, PAGE);
    q = (u8 *)mmap_(NULL, 4 * PAGE, READ | WRITE, PRIVATE, fd, PAGE);
    mg_mmap_set_cow_any(0);
    CHECK(p && p != (u8 *)(mg_addr)-1 && q && q != (u8 *)(mg_addr)-1);
    if (p && p != (u8 *)(mg_addr)-1 && q && q != (u8 *)(mg_addr)-1) {
        for (i = 0; i < 4 * PAGE; i++)
            if (p[i] != data[PAGE + i]) same = false;
        CHECK(same);
        c = mg_mem_committed(p, 4 * PAGE);
        CHECK(c == -1 || c == 0);
        say("  16 KB of it from 4 KB on: %s; %lld bytes of the process's own (-1: the host does not say)", same ? "its bytes" : "NOT its bytes",
            (long long)c);
        /* A page written: a copy of its own, the write kept; the page before and after it the file's. */
        p[PAGE + 10] = 0xAB;
        p[PAGE + 11] = 0xCD;
        CHECK(p[PAGE + 10] == 0xAB && p[PAGE + 11] == 0xCD);
        CHECK(p[0] == data[PAGE] && p[2 * PAGE] == data[3 * PAGE] && p[PAGE + 12] == data[2 * PAGE + 12]);
        /* Read-only now: the written bytes stay, and so do the file's. */
        CHECK(mprotect_(p, 4 * PAGE, READ) == 0);
        CHECK(p[PAGE + 10] == 0xAB && p[PAGE + 11] == 0xCD && p[3 * PAGE + 5] == data[4 * PAGE + 5]);
        /* Writable again, a second page written; read-only again, both kept. */
        CHECK(mprotect_(p + 3 * PAGE, PAGE, READ | WRITE) == 0);
        p[3 * PAGE + 7] = 0x5A;
        CHECK(mprotect_(p, 4 * PAGE, READ) == 0);
        CHECK(p[3 * PAGE + 7] == 0x5A && p[PAGE + 10] == 0xAB && p[3 * PAGE + 8] == data[4 * PAGE + 8]);
        /* The other mapping: the file's bytes, not the first's writes. */
        CHECK(q[PAGE + 10] == data[2 * PAGE + 10] && q[3 * PAGE + 7] == data[4 * PAGE + 7]);
        say("  written pages copies of their own: %s; the other mapping the file's: %s", p[PAGE + 10] == 0xAB && p[3 * PAGE + 7] == 0x5A ? "yes" : "NO",
            q[PAGE + 10] == data[2 * PAGE + 10] ? "yes" : "NO");
        CHECK(munmap_(p, 4 * PAGE) == 0);
        CHECK(munmap_(q, 4 * PAGE) == 0);
    }
    /* The whole file in whole pages, as ART's MemMap maps a DEX file (mg_libc_io.c, view_bytes): a view still, zero past its end. */
    {
        u64 files0 = 0, files1 = 0;
        mg_mmap_usage(NULL, &files0);
        mg_mmap_set_cow_any(1);
        p = (u8 *)mmap_(NULL, MG_ALIGN_UP(LEN, PAGE), READ | WRITE, PRIVATE, fd, 0);
        mg_mmap_set_cow_any(0);
        mg_mmap_usage(NULL, &files1);
        CHECK(p && p != (u8 *)(mg_addr)-1 && files1 == files0);
        if (p && p != (u8 *)(mg_addr)-1) {
            CHECK(p[0] == data[0] && p[LEN - 1] == data[LEN - 1] && p[LEN] == 0 && p[MG_ALIGN_UP(LEN, PAGE) - 1] == 0);
            CHECK(munmap_(p, MG_ALIGN_UP(LEN, PAGE)) == 0);
        }
    }
    close_(fd);
    /* The file as it was. */
    back = (u8 *)mg_file_read_all(path, &back_size);
    CHECK(back && back_size == LEN);
    for (i = 0; back && i < LEN && i < (int)back_size; i++)
        if (back[i] != data[i]) rest = false;
    CHECK(rest);
out:
    free(back);
    free(data);
    free(path);
}

/*
 * A writable shared mapping of a file the Java runtime's code makes -- dex2oat's of the app's DEX in its vdex, and of its swap
 * file -- is a view of the file (bionic/mg_libc_mem.c; the tests' mg_mmap_set_shared_views_any for any code): none of it a
 * copy among the app's mappings (mg_mmap_usage) or, where the host says it, the process's own memory; what is written into
 * it is in the file at once, read through the descriptor and after the descriptor is closed; what is written through the
 * descriptor is in it; mprotect read-only and back; unmapped like any other. Any code's otherwise is a copy, as before.
 */
static bool file_has(const char *path, u64 at, const char *text);

static void test_mmap_shared_view(const char *scratch)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*close_fn)(int);
    typedef gssize (*pread_fn)(int, void *, size_t, goff);
    typedef gssize (*pwrite_fn)(int, const void *, size_t, goff);
    enum { READ = 1, WRITE = 2, SHARED = 0x01, PAGE = 4096, CHUNK = 65536, LEN = 3 * 65536 + 300 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    pread_fn pread_ = (pread_fn)mg_bionic_find("pread");
    pwrite_fn pwrite_ = (pwrite_fn)mg_bionic_find("pwrite");
    char *path = mg_sprintf("%s/shared-view.bin", scratch);
    u8 *data = (u8 *)mg_alloc(LEN), *p;
    char back[8];
    mg_file *f;
    u32 views = mg_mmap_shared_views();
    u64 files0 = 0, files1 = 0;
    int err = 0, fd, i;
    bool same = true;
    i64 c;
    say("mmap: a writable shared mapping of a file the runtime makes is a view of the file, not a copy");
    for (i = 0; i < LEN; i++) data[i] = (u8)(i * 13 + (i >> 10));
    f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, data, LEN, &err) == LEN);
    if (f) mg_file_close(f);
    fd = mg_fd_open_host(path, MG_O_READ | MG_O_WRITE);
    CHECK(mmap_ && munmap_ && mprotect_ && close_ && pread_ && pwrite_ && fd >= 0);
    if (!mmap_ || !munmap_ || !mprotect_ || !close_ || !pread_ || !pwrite_ || fd < 0) goto out;
    mg_mmap_usage(NULL, &files0);
    mg_mmap_set_shared_views_any(1);
    p = (u8 *)mmap_(NULL, 2 * CHUNK, READ | WRITE, SHARED, fd, CHUNK);
    mg_mmap_set_shared_views_any(0);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (p && p != (u8 *)(mg_addr)-1) {
        mg_mmap_usage(NULL, &files1);
        CHECK(mg_mmap_shared_views() == views + 1);
        CHECK(files1 == files0);
        for (i = 0; i < 2 * CHUNK; i++)
            if (p[i] != data[CHUNK + i]) same = false;
        CHECK(same);
        c = mg_mem_committed(p, 2 * CHUNK);
        CHECK(c == -1 || c == 0);
        /* Written into: the file's at once, through the descriptor. */
        memcpy(p + 10, "viewed", 6);
        CHECK(pread_(fd, back, 6, CHUNK + 10) == 6 && !memcmp(back, "viewed", 6));
        /* Written through the descriptor: in the view. */
        CHECK(pwrite_(fd, "fd-way", 6, CHUNK + PAGE + 3) == 6 && !memcmp(p + PAGE + 3, "fd-way", 6));
        /* Read-only and writable again, as dex2oat makes its DEX's view. */
        CHECK(mprotect_(p, 2 * CHUNK, READ) == 0 && p[10] == 'v');
        CHECK(mprotect_(p, 2 * CHUNK, READ | WRITE) == 0);
        p[2 * CHUNK - 1] = 0x5C;
        say("  128 KB of it from 64 KB on: %s; %lld bytes of the process's own (-1: the host does not say); the app's copies of files %+lld KB",
            same ? "its bytes" : "NOT its bytes", (long long)c, (long long)(files1 - files0) / 1024);
        CHECK(munmap_(p, 2 * CHUNK) == 0);
    }
    /* Its end in whole pages, as ART's MemMap asks: a view still, the file's bytes to its end and zero past it. */
    mg_mmap_set_shared_views_any(1);
    p = (u8 *)mmap_(NULL, MG_ALIGN_UP(LEN - 2 * CHUNK, PAGE), READ | WRITE, SHARED, fd, 2 * CHUNK);
    mg_mmap_set_shared_views_any(0);
    CHECK(p && p != (u8 *)(mg_addr)-1 && mg_mmap_shared_views() == views + 2);
    if (p && p != (u8 *)(mg_addr)-1) {
        CHECK(p[0] == data[2 * CHUNK] && p[LEN - 2 * CHUNK - 1] == data[LEN - 1] && p[LEN - 2 * CHUNK] == 0);
        p[CHUNK + 5] = 0x3E;
        CHECK(munmap_(p, MG_ALIGN_UP(LEN - 2 * CHUNK, PAGE)) == 0);
    }
    close_(fd);
    CHECK(file_has(path, CHUNK + 10, "viewed") && file_has(path, CHUNK + PAGE + 3, "fd-way") && file_has(path, 3 * CHUNK + 5, ">"));
    {
        u8 last = 0;
        f = mg_file_open(path, MG_O_READ, &err);
        CHECK(f && mg_file_pread(f, &last, 1, 3 * CHUNK - 1, &err) == 1 && last == 0x5C);
        if (f) mg_file_close(f);
    }
    /* Any code's, without the switch: a copy, as before (the tests' code is no runtime library). */
    fd = mg_fd_open_host(path, MG_O_READ | MG_O_WRITE);
    CHECK(fd >= 0);
    if (fd >= 0) {
        p = (u8 *)mmap_(NULL, CHUNK, READ | WRITE, SHARED, fd, 0);
        CHECK(p && p != (u8 *)(mg_addr)-1 && mg_mmap_shared_views() == views + 2);
        if (p && p != (u8 *)(mg_addr)-1) {
            mg_mmap_usage(NULL, &files1);
            CHECK(files1 >= files0 + CHUNK && p[5] == data[5]);
            CHECK(munmap_(p, CHUNK) == 0);
        }
        close_(fd);
    }
out:
    free(data);
    free(path);
}

static void test_time_monotonic_and_clocks(void)
{
    typedef int (*clock_gettime_fn)(int, void *);
    typedef int (*gettimeofday_fn)(void *, void *);
    typedef long (*time_fn)(long *);
    clock_gettime_fn clock_gettime_ = (clock_gettime_fn)mg_bionic_find("clock_gettime");
    gettimeofday_fn gettimeofday_ = (gettimeofday_fn)mg_bionic_find("gettimeofday");
    time_fn time_ = (time_fn)mg_bionic_find("time");
    u64 t0, t1, prev, ticks0, ticks1, dt_ns, dt_ticks;
    int i;
    bool mono = true;
    say("host/time: monotonic clock, mg_ticks_ns and bionic time calls are monotonic and consistent");
    prev = mg_time_monotonic_ns();
    for (i = 0; i < 50000; i++) {
        u64 cur = mg_time_monotonic_ns();
        if (cur < prev) { mono = false; break; }
        prev = cur;
    }
    CHECK(mono);
    ticks0 = mg_time_ticks();
    t0 = mg_time_monotonic_ns();
    mg_sleep_ns(20000000ull);
    t1 = mg_time_monotonic_ns();
    ticks1 = mg_time_ticks();
    dt_ns = t1 - t0;
    dt_ticks = mg_ticks_ns(ticks1 - ticks0);
    CHECK(dt_ns >= 15000000ull && dt_ns < 500000000ull);
    CHECK(dt_ticks >= 15000000ull && dt_ticks < 500000000ull);
    CHECK((dt_ticks > dt_ns ? dt_ticks - dt_ns : dt_ns - dt_ticks) < 5000000ull);
    CHECK(clock_gettime_ && gettimeofday_ && time_);
    if (clock_gettime_ && gettimeofday_ && time_) {
        g_timespec ts_m, ts_r;
        struct { long tv_sec; long tv_usec; } tv;
        u64 rt0 = mg_time_realtime_ns();
        long s = time_(NULL);
        CHECK(clock_gettime_(1 /* CLOCK_MONOTONIC */, &ts_m) == 0);
        CHECK(clock_gettime_(0 /* CLOCK_REALTIME */, &ts_r) == 0);
        CHECK(gettimeofday_(&tv, NULL) == 0);
        CHECK(ts_m.tv_nsec >= 0 && ts_m.tv_nsec < 1000000000L);
        CHECK(ts_r.tv_nsec >= 0 && ts_r.tv_nsec < 1000000000L);
        CHECK(tv.tv_usec >= 0 && tv.tv_usec < 1000000L);
        CHECK((u64)ts_r.tv_sec >= rt0 / 1000000000ull && (u64)ts_r.tv_sec <= rt0 / 1000000000ull + 2);
        CHECK(tv.tv_sec >= ts_r.tv_sec - 1 && tv.tv_sec <= ts_r.tv_sec + 1);
        CHECK(s >= ts_r.tv_sec - 1 && s <= ts_r.tv_sec + 1);
    }
}

/*
 * Shared memory's section is made only once its pages are needed (bionic/mg_libc_io.c, shm_section): made, read and grown
 * with nothing written, it holds none -- on Windows the commit of the sections the process made does not grow by its size,
 * where the host says it -- and reads as zero; written through the descriptor, what was written is there; mapped shared,
 * the mapping has it and the descriptor sees what the mapping writes; a region mapped shared twice before anything was
 * written is one memory.
 */
static void test_shm_lazy(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*close_fn)(int);
    typedef gssize (*pread_fn)(int, void *, size_t, goff);
    typedef gssize (*pwrite_fn)(int, const void *, size_t, goff);
    typedef int (*ftruncate_fn)(int, goff);
    enum { MB = 1 << 20, SIZE = 64 * MB, RW = 3, SHARED = 1 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    pread_fn pread_ = (pread_fn)mg_bionic_find("pread");
    pwrite_fn pwrite_ = (pwrite_fn)mg_bionic_find("pwrite");
    ftruncate_fn ftruncate_ = (ftruncate_fn)mg_bionic_find("ftruncate");
    u64 private0 = 0, shared0 = (u64)-1, private1 = 0, shared1 = (u64)-1;
    bool charge;
    char back[4] = { 1, 1, 1, 1 };
    u8 *p, *q;
    int fd;
    say("shared memory: its section made only once its pages are needed");
    CHECK(mmap_ && munmap_ && close_ && pread_ && pwrite_ && ftruncate_);
    if (!mmap_ || !munmap_ || !close_ || !pread_ || !pwrite_ || !ftruncate_) return;
    charge = mg_mem_commit_charge(&private0, &shared0);
    fd = mg_fd_shm_create("lazy", SIZE);
    CHECK(fd >= 0);
    if (fd < 0) return;
    CHECK(pread_(fd, back, 4, SIZE - 4) == 4 && !memcmp(back, "\0\0\0\0", 4));
    CHECK(ftruncate_(fd, SIZE + MB) == 0 && mg_fd_shm_zero(fd));
    if (charge && mg_mem_commit_charge(&private1, &shared1) && shared0 != (u64)-1 && shared1 != (u64)-1) {
        CHECK(shared1 < shared0 + 8 * MB);
        say("  65 MB of it made, read and grown: the sections' commit %+lld MB", ((long long)shared1 - (long long)shared0) >> 20);
    }
    CHECK(pwrite_(fd, "xyz", 3, 5) == 3 && !mg_fd_shm_zero(fd));
    memset(back, 0, sizeof(back));
    CHECK(pread_(fd, back, 3, 5) == 3 && !memcmp(back, "xyz", 3));
    p = (u8 *)mmap_(NULL, SIZE + MB, RW, SHARED, fd, 0);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (p && p != (u8 *)(mg_addr)-1) {
        CHECK(p[5] == 'x' && p[7] == 'z' && p[SIZE] == 0);
        p[SIZE + 9] = 7;
        CHECK(pread_(fd, back, 1, SIZE + 9) == 1 && back[0] == 7);
        CHECK(munmap_(p, SIZE + MB) == 0);
    }
    close_(fd);
    /* Mapped shared twice before anything was written: one section, one memory. */
    fd = mg_fd_shm_create("lazy-twice", MB);
    CHECK(fd >= 0);
    if (fd < 0) return;
    p = (u8 *)mmap_(NULL, MB, RW, SHARED, fd, 0);
    q = (u8 *)mmap_(NULL, MB, RW, SHARED, fd, 0);
    CHECK(p && p != (u8 *)(mg_addr)-1 && q && q != (u8 *)(mg_addr)-1 && p != q);
    if (p && p != (u8 *)(mg_addr)-1 && q && q != (u8 *)(mg_addr)-1) {
        p[100] = 42;
        CHECK(q[100] == 42 && q[101] == 0);
    }
    if (p && p != (u8 *)(mg_addr)-1) munmap_(p, MB);
    if (q && q != (u8 *)(mg_addr)-1) munmap_(q, MB);
    close_(fd);
}

/*
 * A private mapping of shared memory never written, readable and writable -- each of ART's spaces -- is committed as it is
 * touched (bionic/mg_libc_mem.c, zero_lazy_wanted): mapped, none of it among the app's mappings (mg_mmap_usage) or the
 * process's own memory, where the host says it; a page touched and the rest of its 64 KB are, zero, and counted as touched
 * first, not "touched again" (mg_mmap_given_back); read() into an untouched part (the system's write commits it first)
 * gives the file's bytes; no access and back, and madvise, as for any anonymous memory. With the tests' switch off (the
 * flag mmap-zero-committed), committed whole as it is mapped, as before.
 */
static void test_mmap_zero_lazy(const char *scratch)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*madvise_fn)(void *, size_t, int);
    typedef int (*close_fn)(int);
    typedef gssize (*read_fn)(int, void *, size_t);
    enum { NONE = 0, RW = 3, PRIVATE = 0x02, DONTNEED = 4, KB64 = 65536, MB = 1 << 20, SIZE = 16 * MB, LEN = 10000 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    madvise_fn madvise_ = (madvise_fn)mg_bionic_find("madvise");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    read_fn read_ = (read_fn)mg_bionic_find("read");
    char *path = mg_sprintf("%s/zero-lazy.bin", scratch);
    u8 *data = (u8 *)mg_alloc(LEN), *p;
    u64 anon0 = 0, anon1 = 0, anon2 = 0, mapped0 = 0, mapped1 = 0, touched0 = 0, touched1 = 0, given0 = 0, again0 = 0, given1 = 0, again1 = 0;
    mg_file *f;
    int err = 0, fd, i;
    bool same = true;
    i64 c0, c1;
    say("mmap: a private mapping of shared memory never written is committed as it is touched");
    CHECK(mmap_ && munmap_ && mprotect_ && madvise_ && close_ && read_);
    if (!mmap_ || !munmap_ || !mprotect_ || !madvise_ || !close_ || !read_) goto out;
    for (i = 0; i < LEN; i++) data[i] = (u8)(i * 3 + 1);
    f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, data, LEN, &err) == LEN);
    if (f) mg_file_close(f);
    mg_mmap_usage(&anon0, NULL);
    mg_mmap_zero_lazy(&mapped0, &touched0);
    mg_mmap_given_back(&given0, &again0);
    fd = mg_fd_shm_create("dalvik-lazy space", SIZE);
    CHECK(fd >= 0);
    if (fd < 0) goto out;
    mg_mmap_set_zero_lazy(1);
    p = (u8 *)mmap_(NULL, SIZE, RW, PRIVATE, fd, 0);
    mg_mmap_set_zero_lazy(-1);
    close_(fd);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) goto out;
    mg_mmap_usage(&anon1, NULL);
    mg_mmap_zero_lazy(&mapped1, NULL);
    c0 = mg_mem_committed(p, SIZE);
    CHECK(anon1 < anon0 + KB64 && mapped1 == mapped0 + SIZE);
    CHECK(c0 == -1 || c0 == 0);
    /* Touched: that page and the rest of its 64 KB, zero. */
    p[3 * MB + 5] = 7;
    CHECK(p[3 * MB + 5] == 7 && p[3 * MB + 6] == 0 && p[3 * MB + KB64 - 1] == 0 && p[MB] == 0);
    mg_mmap_usage(&anon2, NULL);
    mg_mmap_zero_lazy(NULL, &touched1);
    mg_mmap_given_back(&given1, &again1);
    c1 = mg_mem_committed(p, SIZE);
    CHECK(anon2 == anon1 + 2 * KB64 && touched1 == touched0 + 2 * KB64 && again1 == again0);
    CHECK(c1 == -1 || c1 == 2 * KB64);
    say("  16 MB mapped: %+lld KB of the app's mappings, %lld bytes committed (-1: the host does not say); two pages touched: %+lld KB, %lld bytes",
        (long long)(anon1 - anon0) / 1024, (long long)c0, (long long)(anon2 - anon0) / 1024, (long long)c1);
    /* read() into a part never touched: the system's write commits it first. */
    fd = mg_fd_open_host(path, MG_O_READ);
    CHECK(fd >= 0 && read_(fd, p + 8 * MB + 100, LEN) == LEN);
    if (fd >= 0) close_(fd);
    for (i = 0; i < LEN; i++)
        if (p[8 * MB + 100 + i] != data[i]) same = false;
    CHECK(same && p[8 * MB + 99] == 0);
    /* No access and back: zero; madvise: given back, zero when touched again. */
    CHECK(mprotect_(p + 12 * MB, 4 * MB, NONE) == 0 && mprotect_(p + 12 * MB, 4 * MB, RW) == 0 && p[15 * MB] == 0);
    p[15 * MB] = 9;
    CHECK(madvise_(p + 3 * MB, KB64, DONTNEED) == 0 && p[3 * MB + 5] == 0 && p[15 * MB] == 9);
    CHECK(munmap_(p, SIZE) == 0);
    /* The switch off: committed whole as it is mapped. */
    fd = mg_fd_shm_create("dalvik-committed space", SIZE);
    CHECK(fd >= 0);
    if (fd < 0) goto out;
    mg_mmap_usage(&anon0, NULL);
    mg_mmap_set_zero_lazy(0);
    p = (u8 *)mmap_(NULL, SIZE, RW, PRIVATE, fd, 0);
    mg_mmap_set_zero_lazy(-1);
    close_(fd);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (p && p != (u8 *)(mg_addr)-1) {
        mg_mmap_usage(&anon1, NULL);
        CHECK(anon1 >= anon0 + SIZE);
        CHECK(munmap_(p, SIZE) == 0);
    }
out:
    free(data);
    free(path);
}

/*
 * The compile process's census (artvm/mg_aot.c): its line for Spotify's compile at its peak, with the host's commit -- as
 * Windows says it, the sections' part and not -- and without (the layer's own count), and as it is here.
 */
static void test_aot_census(void)
{
    const u64 mb = (u64)1 << 20;
    char line[1400];
    mg_aot_census c;
    say("aot: the compile's census and its line");
    memset(&c, 0, sizeof(c));
    c.seconds = 12.34;
    c.commit_said = true;
    c.commit_private = 300 * mb;
    c.commit_shared = 2 * mb;
    c.peak_said = true;
    c.commit_peak = 574 * mb;
    c.limit = 70 * mb;
    c.anon = 200 * mb;
    c.copies = 88 * mb;
    c.zero_mapped = 560 * mb;
    c.zero_touched = 90 * mb;
    c.views_files = 120 * mb;
    c.views_shm = 1 * mb;
    c.shared_views = 3;
    c.malloc_bytes = 40 * mb;
    snprintf(c.largest, sizeof(c.largest), "dalvik-main space 66 MB (anonymous, libart.so, 1)");
    mg_aot_census_say(line, sizeof(line), "of com.spotify.music at its peak", &c);
    CHECK(strstr(line, "the compile's memory of com.spotify.music at its peak, 12.3 s in: committed 300 MB of the process's own and 2 MB of the "
                       "sections it made (at most 574 MB of its own so far), of the 70 MB Windows allows the app now; ") == line);
    CHECK(strstr(line, "; the app's mappings 200 MB anonymous and 88 MB copies of files, malloc 40 MB; ART's spaces mapped as zero so far 560 MB, 90 MB "
                       "of them touched; ") != NULL);
    CHECK(strstr(line, "; views, not committed: of files 120 MB (3 writable ones made so far), of shared memory 1 MB; the largest mappings: "
                       "dalvik-main space 66 MB (anonymous, libart.so, 1)") != NULL);
    CHECK(mg_aot_census_figure(&c) == 302 * mb);
    c.commit_shared = (u64)-1;
    CHECK(mg_aot_census_figure(&c) == 300 * mb);
    mg_aot_census_say(line, sizeof(line), "of x at its end", &c);
    CHECK(strstr(line, ", 12.3 s in: committed 300 MB of the process's own (at most 574 MB of its own so far), of the 70 MB") != NULL);
    c.commit_said = c.peak_said = false;
    c.limit = 0;
    c.largest[0] = 0;
    CHECK(mg_aot_census_figure(&c) == 328 * mb);
    mg_aot_census_say(line, sizeof(line), "of x at its start", &c);
    CHECK(strstr(line, "the compile's memory of x at its start, 12.3 s in: 328 MB as the layer counts it (the host says no commit); the app's mappings") == line);
    CHECK(strstr(line, "the largest") == NULL && strstr(line, "Windows allows") == NULL);
    /* And as it is here. */
    mg_aot_census_take(&c, true);
    mg_aot_census_say(line, sizeof(line), "of the tests now", &c);
    CHECK(strstr(line, "the compile's memory of the tests now, 0.0 s in: ") == line && strstr(line, "; the app's mappings ") != NULL);
    say("  %s", line);
}

/*
 * dex2oat's plan by the phone's memory (artvm/mg_aot.c): the HP Elite x3's 3.20 GB, the Lumia 950 XL's 2.86, the Lumia
 * 930's 1.88, the Lumia 650's 927 MB, 1.5 GB on either side, one not known; one, two and eight cores.
 */
static void test_aot_plan(void)
{
    const u64 mb = (u64)1 << 20;
    mg_aot_plan p;
    say("aot: dex2oat's plan by the phone's memory");
    /* The plan: four threads at most, two on a weak phone; the heap 64 MB to start and 512 at most, and a swap file, always. */
    mg_aot_plan_for(3277 * mb, 4, &p);
    CHECK(p.threads == 4 && p.heap_start_mb == 64 && p.heap_max_mb == 512 && p.swap && !p.weak);
    mg_aot_plan_for(2929 * mb, 8, &p);
    CHECK(p.threads == 4 && p.heap_start_mb == 64 && !p.weak);
    mg_aot_plan_for(1925 * mb, 4, &p);
    CHECK(p.threads == 4 && p.heap_start_mb == 64 && !p.weak);
    mg_aot_plan_for(927 * mb, 4, &p);
    CHECK(p.threads == 2 && p.heap_start_mb == 64 && p.heap_max_mb == 512 && p.swap && p.weak);
    say("  927 MB, 4 cores: %u threads, its heap %u MB to start and %u at most, %s", (unsigned)p.threads, (unsigned)p.heap_start_mb,
        (unsigned)p.heap_max_mb, p.swap ? "a swap file" : "no swap file");
    mg_aot_plan_for(1536 * mb, 4, &p);
    CHECK(p.weak && p.threads == 2);
    mg_aot_plan_for(1536 * mb + 1, 4, &p);
    CHECK(!p.weak && p.threads == 4);
    mg_aot_plan_for(0, 4, &p);
    CHECK(!p.weak && p.threads == 4 && p.heap_start_mb == 64);
    mg_aot_plan_for(927 * mb, 1, &p);
    CHECK(p.threads == 1);
    mg_aot_plan_for(3277 * mb, 2, &p);
    CHECK(p.threads == 2);
    mg_aot_plan_for(3277 * mb, 0, &p);
    CHECK(p.threads == 4);
}

/*
 * The compiles cut off by their process's end (artvm/mg_aot.c): the stamp's word of one, the level by how many were and
 * the flags, and the count kept in its file beside the app's code, with the APK it was for.
 */
static void test_aot_cutoffs(const char *scratch)
{
    static const char *const cut[] = { "apk 5 dex 1 filter speed: started", "apk 5 dex 1 filter speed-profile profile 2: started out of sight\n",
                                       "apk 5 dex 1 filter speed: started out of sight again", "apk 5 filter speed: compiled in 3.0 s, 10 KB; splits started" };
    static const char *const ended[] = { "apk 5 dex 1 filter speed: compiled in 57.5 s\n", "apk 5 filter quicken: dex2oat failed in 2.0 s, run interpreted and by the JIT\n",
                                         "apk 5 filter quicken: ended unfinished, run interpreted and by the JIT\n",
                                         "apk 5 filter speed: compiled in 3.0 s, 10 KB; the splits' compile ended unfinished\n" };
    char *path = mg_sprintf("%s/aot.megler-cuts", scratch);
    const char *why = NULL;
    size_t i;
    say("aot: the compiles cut off by their process's end, counted");
    /* The stamp: begun and never ended, or ended one way or another. */
    for (i = 0; i < MG_COUNT(cut); i++) CHECK(mg_aot_stamp_cut(cut[i], strlen(cut[i])));
    for (i = 0; i < MG_COUNT(ended); i++) CHECK(!mg_aot_stamp_cut(ended[i], strlen(ended[i])));
    CHECK(!mg_aot_stamp_cut(NULL, 0) && !mg_aot_stamp_cut("", 0));
    /* The level: whole, light after two cut off, none after four; the flags either way, art-aot-full first. */
    CHECK(mg_aot_level_for(0, false, false, &why) == MG_AOT_FULL && why && !why[0]);
    CHECK(mg_aot_level_for(1, false, false, &why) == MG_AOT_FULL && strstr(why, "once"));
    CHECK(mg_aot_level_for(2, false, false, &why) == MG_AOT_LIGHT && strstr(why, "twice"));
    CHECK(mg_aot_level_for(3, false, false, &why) == MG_AOT_LIGHT);
    CHECK(mg_aot_level_for(4, false, false, &why) == MG_AOT_NONE && strstr(why, "four times"));
    CHECK(mg_aot_level_for(9, false, false, &why) == MG_AOT_NONE);
    CHECK(mg_aot_level_for(9, true, false, &why) == MG_AOT_FULL && !strcmp(why, "the flag art-aot-full"));
    CHECK(mg_aot_level_for(0, false, true, &why) == MG_AOT_LIGHT && !strcmp(why, "the flag art-aot-light"));
    CHECK(mg_aot_level_for(3, true, true, &why) == MG_AOT_FULL);
    /* The count, in its file beside the app's code: none, one, two of an APK, none again (the file gone). */
    mg_path_remove(path, NULL);
    CHECK(mg_aot_cutoffs_read(path) == 0 && !mg_aot_cutoffs_of_apk(path, 153798178));
    CHECK(mg_aot_cutoffs_write(path, 1, "apk 153798178 dex 1f filter speed-profile profile 7: started out of sight"));
    CHECK(mg_aot_cutoffs_read(path) == 1 && mg_aot_cutoffs_of_apk(path, 153798178) && !mg_aot_cutoffs_of_apk(path, 153798177));
    CHECK(mg_aot_cutoffs_write(path, 2, "apk 153798178 dex 1f filter speed-profile profile 7: started out of sight again"));
    CHECK(mg_aot_cutoffs_read(path) == 2);
    CHECK(mg_aot_cutoffs_write(path, 0, NULL) && mg_aot_cutoffs_read(path) == 0);
    {
        mg_stat st;
        CHECK(!mg_path_stat(path, &st, NULL));
    }
    free(path);
}

/*
 * The host's own fonts in Android's font list (bionic/mg_libc_io.c, mg_fs_host_fonts; megler_run_config.host_fonts,
 * issue #7): the list the app reads is the root's with a family for each font whose file is there, before its end, the
 * root's own left as it was; a font's file is read where the host has it under a name of the guest's, is not opened for
 * writing, and a private read-only mapping of it -- as Skia and FreeType map a font -- is a view of the file, none of it
 * memory of the process's own (on Windows, where that is said), where a private mapping of any other file is a copy.
 */
static void test_host_fonts(const char *scratch)
{
    typedef int (*open_fn)(const char *, int, int);
    typedef gssize (*read_fn)(int, void *, size_t);
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*close_fn)(int);
    enum { READ = 1, PRIVATE = 0x02, CHUNK = 65536, LEN = 2 * 65536 + 300 };
    static const char root_list[] =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<familyset version=\"23\">\n"
        "    <family name=\"sans-serif\">\n"
        "        <font weight=\"400\" style=\"normal\">Roboto-Regular.ttf</font>\n"
        "    </family>\n"
        "</familyset>\n";
    open_fn open_ = (open_fn)mg_bionic_find("open");
    read_fn read_ = (read_fn)mg_bionic_find("read");
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    char *etc = mg_sprintf("%s/fonts-root/etc", scratch), *list = mg_sprintf("%s/fonts-root/etc/fonts.xml", scratch);
    char *dir = mg_sprintf("%s/fonts of the host", scratch), *font = mg_sprintf("%s/fonts of the host/A Font.TTC", scratch);
    char *gone = mg_sprintf("%s/fonts of the host/none.ttf", scratch), *made = mg_sprintf("%s/fonts-made/app.xml", scratch);
    u8 *data = (u8 *)mg_alloc(LEN), *p, *was;
    char said[200], text[2048];
    mg_fs_font fonts[4];
    mg_file *f;
    size_t was_size = 0;
    int err = 0, fd, i, n;
    gssize got;
    bool same = true;
    i64 c;
    say("fonts: the host's own fonts follow Android's in the font list, and are mapped as views of their files");
    CHECK(open_ && read_ && mmap_ && munmap_ && close_);
    if (!open_ || !read_ || !mmap_ || !munmap_ || !close_) return;
    for (i = 0; i < LEN; i++) data[i] = (u8)(i * 13 + (i >> 7));
    CHECK(mg_path_mkdirs(etc) && mg_path_mkdirs(dir));
    CHECK(mg_file_write_all(list, root_list, sizeof(root_list) - 1));
    f = mg_file_open(font, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, data, LEN, &err) == LEN);
    if (f) mg_file_close(f);
    /* A face of a collection for two languages; a font whose file is not there; one whose langs are no langs; the file's first face. */
    fonts[0].path = font, fonts[0].index = 2, fonts[0].langs = "ja zh-Hans";
    fonts[1].path = gone, fonts[1].index = 0, fonts[1].langs = "und-Arab";
    fonts[2].path = font, fonts[2].index = 0, fonts[2].langs = "ko\"><bad";
    fonts[3].path = font, fonts[3].index = 0, fonts[3].langs = "ko";
    n = mg_fs_host_fonts("/fonts-test", list, made, fonts, 4, said, sizeof(said));
    CHECK_INT(n, 2);
    CHECK(!strcmp(said, "ja zh-Hans, ko"));
    say("  %d of 4 fonts used, for %s", n, said);
    /* The list as the app reads it. */
    fd = open_("/fonts-test/etc/fonts.xml", 0, 0);
    CHECK(fd >= 0);
    if (fd >= 0) {
        got = read_(fd, text, sizeof(text) - 1);
        CHECK(got > (gssize)sizeof(root_list));
        text[got > 0 ? got : 0] = 0;
        CHECK(strstr(text, "<family name=\"sans-serif\">") && strstr(text, ">Roboto-Regular.ttf</font>"));
        CHECK(strstr(text, "<family lang=\"ja zh-Hans\">\n        <font weight=\"400\" style=\"normal\" index=\"2\">host/0.ttc</font>\n    </family>\n"));
        CHECK(strstr(text, "<family lang=\"ko\">\n        <font weight=\"400\" style=\"normal\">host/1.ttc</font>\n    </family>\n"));
        CHECK(!strstr(text, "bad") && !strstr(text, "und-Arab") && !strstr(text, "host/2"));
        CHECK(got > 13 && !strcmp(text + got - 13, "</familyset>\n") && strstr(text, "</familyset>") == text + got - 13);
        close_(fd);
    }
    /* The root's own list is as it was. */
    was = mg_file_read_all(list, &was_size);
    CHECK(was && was_size == sizeof(root_list) - 1 && !memcmp(was, root_list, was_size));
    free(was);
    /* The font: read, mapped as a view, not written. */
    fd = open_("/fonts-test/fonts/host/0.ttc", 0, 0);
    CHECK(fd >= 0);
    if (fd >= 0) {
        p = (u8 *)mmap_(NULL, LEN, READ, PRIVATE, fd, 0);
        CHECK(p && p != (u8 *)(mg_addr)-1);
        if (p && p != (u8 *)(mg_addr)-1) {
            for (i = 0; i < LEN; i++)
                if (p[i] != data[i]) same = false;
            CHECK(same);
            c = mg_mem_committed(p, 2 * CHUNK);
            CHECK(c == -1 || c == 0);
            say("  a private read-only mapping of a font: %s; %lld bytes of the process's own (-1: the host does not say)",
                same ? "its bytes" : "NOT its bytes", (long long)c);
            /*
             * The same bytes mapped again, through another descriptor as another of Chrome's processes maps them: the view
             * there is (bionic/mg_libc_mem.c, view_again), which stays while either mapping has it.
             */
            {
                const u32 again = mg_mmap_views_again();
                const int fd2 = open_("/fonts-test/fonts/host/0.ttc", 0, 0);
                u64 shm0 = 0, files0 = 0, shm1 = 0, files1 = 0;
                u8 *p2, *p3;
                /* (The census's views by kind, mg_mmap_view_usage: one view, its addresses counted once however many mappings share it.) */
                mg_mmap_view_usage(&shm0, &files0);
                p2 = fd2 >= 0 ? (u8 *)mmap_(NULL, LEN, READ, PRIVATE, fd2, 0) : NULL;
                CHECK(fd2 >= 0 && p2 == p && mg_mmap_views_again() == again + 1);
                mg_mmap_view_usage(&shm1, &files1);
                CHECK(files0 >= LEN && files1 == files0 && shm1 == shm0);
                say("  the app's views of files: %llu KB with the font mapped once, %llu KB with it mapped twice", (unsigned long long)(files0 >> 10),
                    (unsigned long long)(files1 >> 10));
                if (fd2 >= 0) close_(fd2);
                CHECK(munmap_(p, LEN) == 0);
                if (p2 == p) CHECK(p2[LEN - 1] == data[LEN - 1] && p2[7] == data[7]);
                /* Another part of the file is a view of its own. */
                p3 = (u8 *)mmap_(NULL, CHUNK, READ, PRIVATE, fd, 0);
                CHECK(p3 && p3 != (u8 *)(mg_addr)-1 && p3 != p);
                if (p3 && p3 != (u8 *)(mg_addr)-1) CHECK(munmap_(p3, CHUNK) == 0);
                if (p2 == p) CHECK(munmap_(p2, LEN) == 0);
                say("  mapped again: %s", p2 == p ? "the view there was" : "NOT the view there was");
            }
        }
        /* From a page's offset. */
        p = (u8 *)mmap_(NULL, CHUNK, READ, PRIVATE, fd, 4096);
        CHECK(p && p != (u8 *)(mg_addr)-1);
        if (p && p != (u8 *)(mg_addr)-1) {
            CHECK(!memcmp(p, data + 4096, CHUNK));
            CHECK(munmap_(p, CHUNK) == 0);
        }
        close_(fd);
    }
    *mg_errno_ptr() = 0;
    fd = open_("/fonts-test/fonts/host/0.ttc", 02, 0);            /* O_RDWR */
    CHECK(fd < 0 && *mg_errno_ptr() == GE_ROFS);
    if (fd >= 0) close_(fd);
    *mg_errno_ptr() = 0;
    fd = open_("/fonts-test/etc/fonts.xml", 01 | 01000, 0);       /* O_WRONLY | O_TRUNC */
    CHECK(fd < 0 && *mg_errno_ptr() == GE_ROFS);
    if (fd >= 0) close_(fd);
    /* The same file under an ordinary mount: a private mapping of it is a copy, as any file's is. */
    mg_fs_mount("/fonts-plain", dir);
    fd = open_("/fonts-plain/A Font.TTC", 0, 0);
    CHECK(fd >= 0);
    if (fd >= 0) {
        p = (u8 *)mmap_(NULL, 2 * CHUNK, READ, PRIVATE, fd, 0);
        CHECK(p && p != (u8 *)(mg_addr)-1);
        if (p && p != (u8 *)(mg_addr)-1) {
            CHECK(!memcmp(p, data, 2 * CHUNK));
            c = mg_mem_committed(p, 2 * CHUNK);
            CHECK(c == -1 || c >= 2 * CHUNK);
            CHECK(munmap_(p, 2 * CHUNK) == 0);
        }
        close_(fd);
    }
    /* Asked again, as at the app's next start: the same list. And with no font that is there, no list of Megler's. */
    was = mg_file_read_all(made, &was_size);
    n = mg_fs_host_fonts("/fonts-test", list, made, fonts, 4, said, sizeof(said));
    CHECK_INT(n, 2);
    {
        size_t now_size = 0;
        u8 *now = mg_file_read_all(made, &now_size);
        CHECK(was && now && now_size == was_size && !memcmp(was, now, now_size));
        free(now);
    }
    free(was);
    CHECK_INT(mg_fs_host_fonts("/fonts-none", list, made, fonts + 1, 2, said, sizeof(said)), 0);
    CHECK(said[0] == 0 && open_("/fonts-none/etc/fonts.xml", 0, 0) < 0);
    CHECK_INT(mg_fs_host_fonts("/fonts-none", gone, made, fonts, 4, said, sizeof(said)), 0);
    free(data);
    free(etc);
    free(list);
    free(dir);
    free(font);
    free(gone);
    free(made);
}

/*
 * Android's own names of its fonts for Chinese, Japanese and Korean under the root's fonts (bionic/mg_libc_io.c,
 * k_android_font_names; issue #25: Shattered Pixel Dungeon opens /system/fonts/NotoSansSC-Regular.otf and the rest by path and
 * drew no Chinese): each the first of the host's fonts for that language, opened, stat'ed and listed as any file of the root;
 * DroidSansFallback.ttf the Simplified Chinese one; a name the root has a file of its own by kept as the root's; none for a
 * language the host has no font of, and no NotoSansCJK-Regular.ttc, whose faces by number no file of the host's has.
 */
static void test_host_font_names(const char *scratch)
{
    typedef int (*open_fn)(const char *, int, int);
    typedef gssize (*read_fn)(int, void *, size_t);
    typedef int (*close_fn)(int);
    typedef int (*stat_fn)(const char *, void *);
    typedef void *(*opendir_fn)(const char *);
    typedef int (*closedir_fn)(void *);
    typedef struct t_dirent {
        u64 d_ino;
        i64 d_off;
        u16 d_reclen;
        u8 d_type;
        char d_name[256];
    } t_dirent;
    typedef t_dirent *(*readdir_fn)(void *);
    static const struct {
        const char *name;
        char first;                        /* the first byte of the file it is: 'S' Simplified, 'T' Traditional, 'K' Korean, 'R' the root's; 0 none */
    } want[] = {
        { "NotoSansSC-Regular.otf", 'S' }, { "NotoSansHans-Regular.otf", 'R' }, { "NotoSansTC-Regular.otf", 'T' }, { "NotoSansHant-Regular.otf", 'T' },
        { "NotoSansJP-Regular.otf", 0 }, { "NotoSansKR-Regular.otf", 'K' }, { "DroidSansFallback.ttf", 'S' }, { "DroidSansFallbackFull.ttf", 'S' },
        { "NotoSansCJK-Regular.ttc", 0 }, { "Roboto-Regular.ttf", 'R' },
    };
    open_fn open_ = (open_fn)mg_bionic_find("open");
    read_fn read_ = (read_fn)mg_bionic_find("read");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    stat_fn stat_ = (stat_fn)mg_bionic_find("stat");
    opendir_fn opendir_ = (opendir_fn)mg_bionic_find("opendir");
    readdir_fn readdir_ = (readdir_fn)mg_bionic_find("readdir");
    closedir_fn closedir_ = (closedir_fn)mg_bionic_find("closedir");
    char *root = mg_sprintf("%s/names-root", scratch), *etc = mg_sprintf("%s/names-root/etc", scratch), *fonts_dir = mg_sprintf("%s/names-root/fonts", scratch);
    char *list = mg_sprintf("%s/names-root/etc/fonts.xml", scratch), *made = mg_sprintf("%s/fonts-made/names.xml", scratch);
    char *sc = mg_sprintf("%s/host fonts/msyh.ttc", scratch), *tc = mg_sprintf("%s/host fonts/msjh.ttc", scratch), *ko = mg_sprintf("%s/host fonts/malgun.ttf", scratch);
    char *hans = mg_sprintf("%s/names-root/fonts/NotoSansHans-Regular.otf", scratch), *roboto = mg_sprintf("%s/names-root/fonts/Roboto-Regular.ttf", scratch);
    char *host_dir = mg_sprintf("%s/host fonts", scratch), said[200], guest[200];
    static const char root_list[] = "<familyset version=\"23\">\n</familyset>\n";
    mg_fs_font fonts[4];
    u8 st[256];
    int i, n, listed = 0, wanted = 0;
    say("fonts: Android's names of its fonts for Chinese, Japanese and Korean are the host's fonts of those languages");
    CHECK(open_ && read_ && close_ && stat_ && opendir_ && readdir_ && closedir_);
    if (!open_ || !read_ || !close_ || !stat_ || !opendir_ || !readdir_ || !closedir_) return;
    CHECK(mg_path_mkdirs(etc) && mg_path_mkdirs(fonts_dir) && mg_path_mkdirs(host_dir));
    CHECK(mg_file_write_all(list, root_list, sizeof(root_list) - 1));
    CHECK(mg_file_write_all(sc, "S-font", 6) && mg_file_write_all(tc, "T-font", 6) && mg_file_write_all(ko, "K-font", 6));
    CHECK(mg_file_write_all(hans, "R-font", 6) && mg_file_write_all(roboto, "R-font", 6));
    /* The root as /system is: its folder mounted, and the host's fonts given as the shell gives them (Microsoft YaHei UI is face 1). */
    mg_fs_mount("/names-test", root);
    fonts[0].path = sc, fonts[0].index = 1, fonts[0].langs = "zh-Hans";
    fonts[1].path = tc, fonts[1].index = 1, fonts[1].langs = "zh-Hant zh-Bopo";
    fonts[2].path = ko, fonts[2].index = 0, fonts[2].langs = "ko";
    fonts[3].path = tc, fonts[3].index = 0, fonts[3].langs = "und-Hani zh-Hans";
    n = mg_fs_host_fonts("/names-test", list, made, fonts, 4, said, sizeof(said));
    CHECK_INT(n, 4);
    for (i = 0; i < (int)MG_COUNT(want); i++) {
        char got[8];
        gssize r = -1;
        int fd;
        snprintf(guest, sizeof(guest), "/names-test/fonts/%s", want[i].name);
        fd = open_(guest, 0, 0);
        memset(got, 0, sizeof(got));
        if (fd >= 0) {
            r = read_(fd, got, 6);
            close_(fd);
        }
        if (want[i].first) CHECK(fd >= 0 && r == 6 && got[0] == want[i].first && stat_(guest, st) == 0);
        else CHECK(fd < 0 && stat_(guest, st) != 0);
        say("  %s: %s", want[i].name, fd >= 0 ? got : "none");
    }
    /* The listing of the root's fonts has each name that is there, once. */
    {
        void *d = opendir_("/names-test/fonts");
        t_dirent *e;
        CHECK(d != NULL);
        while (d && (e = readdir_(d)) != NULL) {
            for (i = 0; i < (int)MG_COUNT(want); i++)
                if (!strcmp(e->d_name, want[i].name)) {
                    listed++;
                    CHECK(want[i].first != 0);
                }
        }
        if (d) closedir_(d);
        for (i = 0; i < (int)MG_COUNT(want); i++)
            if (want[i].first) wanted++;
        CHECK_INT(listed, wanted);
    }
    /* The fonts are the host's own files, and are not written. */
    *mg_errno_ptr() = 0;
    i = open_("/names-test/fonts/NotoSansSC-Regular.otf", 02, 0);
    CHECK(i < 0 && *mg_errno_ptr() == GE_ROFS);
    if (i >= 0) close_(i);
    free(root);
    free(etc);
    free(fonts_dir);
    free(list);
    free(made);
    free(sc);
    free(tc);
    free(ko);
    free(hans);
    free(roboto);
    free(host_dir);
}

/*
 * A file mapped shared shows what is written to it through a descriptor afterwards (bionic/mg_libc_mem.c,
 * mg_mem_file_written), as a kernel's mapping of a file does. Bolt (Psiphon's database, in WhatsApp's libgojni.so) maps
 * its file read-only and shared, from a descriptor open for writing, past the file's end; writes it with pwrite, and
 * reads its new meta page through the mapping; grows the file and writes past the old end. LMDB writes its meta page
 * through a second descriptor. The pages stay read-only (where the host says), one the app unmapped is left alone, and a
 * writable mapping's bytes written back by msync reach a read-only mapping of the file too.
 */
static void test_mmap_file_written(const char *scratch)
{
    typedef int (*open_fn)(const char *, int, int);
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*msync_fn)(void *, size_t, int);
    typedef int (*close_fn)(int);
    typedef int (*unlink_fn)(const char *);
    typedef gssize (*pwrite_fn)(int, const void *, size_t, goff);
    typedef gssize (*write_fn)(int, const void *, size_t);
    typedef goff (*lseek_fn)(int, goff, int);
    typedef int (*ftruncate_fn)(int, goff);
    enum { READ = 1, RW = 3, SHARED = 0x01, PAGE = 4096 };
    open_fn open_ = (open_fn)mg_bionic_find("open");
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    msync_fn msync_ = (msync_fn)mg_bionic_find("msync");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    unlink_fn unlink_ = (unlink_fn)mg_bionic_find("unlink");
    pwrite_fn pwrite_ = (pwrite_fn)mg_bionic_find("pwrite");
    write_fn write_ = (write_fn)mg_bionic_find("write");
    lseek_fn lseek_ = (lseek_fn)mg_bionic_find("lseek");
    ftruncate_fn ftruncate_ = (ftruncate_fn)mg_bionic_find("ftruncate");
    const char *file = "/syscall-files/bolt.db";
    u8 *p, *w;
    int fd, fd2, prot = -1;
    bool committed = false;
    say("mmap: a file mapped shared shows what is written to it afterwards, through any descriptor of it");
    mg_fs_mount("/syscall-files", scratch);
    CHECK(open_ && mmap_ && munmap_ && msync_ && close_ && unlink_ && pwrite_ && write_ && lseek_ && ftruncate_);
    if (!open_ || !mmap_ || !munmap_ || !msync_ || !close_ || !unlink_ || !pwrite_ || !write_ || !lseek_ || !ftruncate_) return;
    fd = open_(file, 02 | 0100 | 01000, 0600);                   /* O_RDWR | O_CREAT | O_TRUNC */
    CHECK(fd >= 0);
    if (fd < 0) return;
    CHECK(ftruncate_(fd, 3 * PAGE) == 0 && pwrite_(fd, "meta0", 5, PAGE) == 5);
    p = (u8 *)mmap_(NULL, 4 * PAGE, READ, SHARED, fd, 0);         /* past the end, as Bolt maps */
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (p && p != (u8 *)(mg_addr)-1) {
        CHECK(!memcmp(p + PAGE, "meta0", 5));
        CHECK(pwrite_(fd, "meta1", 5, PAGE) == 5 && !memcmp(p + PAGE, "meta1", 5));
        /* Across a page's edge, and by write() at the descriptor's offset. */
        CHECK(pwrite_(fd, "edge", 4, 2 * PAGE - 2) == 4 && !memcmp(p + 2 * PAGE - 2, "edge", 4));
        CHECK(lseek_(fd, 100, 0) == 100 && write_(fd, "seq", 3) == 3 && !memcmp(p + 100, "seq", 3));
        /* Grown, and written past the old end, through another descriptor of the file. */
        fd2 = open_(file, 02, 0);
        CHECK(fd2 >= 0 && ftruncate_(fd2, 4 * PAGE) == 0 && pwrite_(fd2, "grow", 4, 3 * PAGE) == 4);
        if (fd2 >= 0) close_(fd2);
        CHECK(!memcmp(p + 3 * PAGE, "grow", 4));
        if (mg_mem_page_state(p + PAGE, &committed, &prot)) CHECK(committed && prot == MG_PROT_R);
        /* A page unmapped is left alone; the others still follow. */
        CHECK(munmap_(p + 2 * PAGE, PAGE) == 0);
        CHECK(pwrite_(fd, "gone", 4, 2 * PAGE + 8) == 4 && pwrite_(fd, "meta2", 5, PAGE) == 5 && !memcmp(p + PAGE, "meta2", 5));
        CHECK(munmap_(p, 2 * PAGE) == 0 && munmap_(p + 3 * PAGE, PAGE) == 0);
    }
    /* A writable shared mapping's bytes, written back by msync, in a read-only mapping of the file. */
    w = (u8 *)mmap_(NULL, PAGE, RW, SHARED, fd, 0);
    p = (u8 *)mmap_(NULL, PAGE, READ, SHARED, fd, 0);
    CHECK(w && w != (u8 *)(mg_addr)-1 && p && p != (u8 *)(mg_addr)-1);
    if (w && w != (u8 *)(mg_addr)-1 && p && p != (u8 *)(mg_addr)-1) {
        CHECK(!memcmp(w + 100, "seq", 3));
        memcpy(w + 200, "mapped", 6);
        CHECK(msync_(w, PAGE, 4 /* MS_SYNC */) == 0 && !memcmp(p + 200, "mapped", 6));
        /* And what is written to the file, in both. */
        CHECK(pwrite_(fd, "both", 4, 300) == 4 && !memcmp(w + 300, "both", 4) && !memcmp(p + 300, "both", 4));
        munmap_(w, PAGE);
        munmap_(p, PAGE);
    }
    CHECK(!mg_mem_file_copies());
    close_(fd);
    unlink_(file);
}

/*
 * A writable shared file mapping is written back with the mappings' lock let go (bionic/mg_libc_mem.c, write_back_out):
 * while a write-back reads and writes its file, another thread maps and unmaps memory -- which takes that lock -- and the
 * hang report finds nobody holding it. The write-back read every such file and wrote it under the lock, which every mmap,
 * munmap, mprotect and madvise of the app's and the fault handler wait for (Viber's hang report on 0.1.0.669 named the
 * write-back thread as its holder). msync, the 5-second pass, the suspension's and munmap each write back so, and the
 * file has the bytes.
 */
typedef void *(*wb_mmap_fn)(void *, size_t, int, int, int, goff);
typedef int (*wb_munmap_fn)(void *, size_t);
static wb_mmap_fn g_wb_mmap;
static wb_munmap_fn g_wb_munmap;
static volatile i32 g_wb_calls, g_wb_mapped, g_wb_lock_free;

static MG_HOSTCB void wb_mapper(void *arg)
{
    u8 *p = (u8 *)g_wb_mmap(NULL, 65536, 3, 0x22, -1, 0);        /* PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS */
    (void)arg;
    if (p && p != (u8 *)(mg_addr)-1) {
        p[0] = 1;
        if (g_wb_munmap(p, 65536) == 0) mg_atomic_xchg(&g_wb_mapped, 1);
    }
}

/* At the first write-back of each step, as it is about to read and write its file: the lock free, and another thread's mmap through. */
static void wb_io_hook(void)
{
    mg_hold_seen seen;
    mg_thread *t;
    int i;
    if (mg_atomic_add(&g_wb_calls, 1) != 1) return;
    g_wb_lock_free = !mg_mem_lock_look(&seen);
    g_wb_mapped = 0;
    t = mg_thread_start(wb_mapper, NULL, 256u * 1024u, "wb-mapper");
    for (i = 0; i < 1000 && t && !g_wb_mapped; i++) mg_sleep_ns(2000000ull);
    /* (Not joined: had the write-back held the lock, the other thread would wait for it, and this one for that.) */
    if (t) mg_thread_detach(t);
}

/* Whether the file at `path` holds `text` at `at`. */
static bool file_has(const char *path, u64 at, const char *text)
{
    char buf[64];
    size_t n = strlen(text);
    int err = 0;
    mg_file *f = mg_file_open(path, MG_O_READ, &err);
    bool same;
    if (!f) return false;
    same = mg_file_pread(f, buf, (u32)n, at, &err) == (i64)n && !memcmp(buf, text, n);
    mg_file_close(f);
    return same;
}

static void test_mmap_write_back_unlocked(const char *scratch)
{
    typedef int (*open_fn)(const char *, int, int);
    typedef int (*msync_fn)(void *, size_t, int);
    typedef int (*close_fn)(int);
    typedef int (*unlink_fn)(const char *);
    typedef int (*ftruncate_fn)(int, goff);
    enum { RW = 3, SHARED = 0x01, PAGE = 4096 };
    open_fn open_ = (open_fn)mg_bionic_find("open");
    msync_fn msync_ = (msync_fn)mg_bionic_find("msync");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    unlink_fn unlink_ = (unlink_fn)mg_bionic_find("unlink");
    ftruncate_fn ftruncate_ = (ftruncate_fn)mg_bionic_find("ftruncate");
    char *host = mg_sprintf("%s/store.bin", scratch);
    const char *file = "/write-back-files/store.bin";
    u8 *w;
    int fd;
    say("mmap: a shared file mapping is written back with the mappings' lock let go");
    g_wb_mmap = (wb_mmap_fn)mg_bionic_find("mmap");
    g_wb_munmap = (wb_munmap_fn)mg_bionic_find("munmap");
    mg_fs_mount("/write-back-files", scratch);
    CHECK(open_ && msync_ && close_ && unlink_ && ftruncate_ && g_wb_mmap && g_wb_munmap);
    if (!open_ || !msync_ || !close_ || !unlink_ || !ftruncate_ || !g_wb_mmap || !g_wb_munmap) {
        free(host);
        return;
    }
    fd = open_(file, 02 | 0100 | 01000, 0600);                    /* O_RDWR | O_CREAT | O_TRUNC */
    CHECK(fd >= 0 && ftruncate_(fd, 3 * PAGE) == 0);
    w = fd >= 0 ? (u8 *)g_wb_mmap(NULL, 3 * PAGE, RW, SHARED, fd, 0) : NULL;
    if (fd >= 0) close_(fd);                                      /* the mapping holds the file apart */
    CHECK(w && w != (u8 *)(mg_addr)-1);
    if (w && w != (u8 *)(mg_addr)-1) {
        mg_mem_write_back_io_hook = wb_io_hook;
        /* msync. */
        memcpy(w + 10, "msync'd", 7);
        g_wb_calls = 0;
        CHECK(msync_(w, 3 * PAGE, 4 /* MS_SYNC */) == 0);
        say("  msync: the write-back's file read and written %s the mappings' lock, another thread's mmap and munmap %s", g_wb_lock_free ? "without" : "UNDER",
            g_wb_mapped ? "through meanwhile" : "NOT THROUGH");
        CHECK(g_wb_calls >= 1 && g_wb_lock_free && g_wb_mapped && file_has(host, 10, "msync'd"));
        /* The 5-second pass. */
        memcpy(w + PAGE + 5, "the pass", 8);
        g_wb_calls = 0;
        mg_mem_write_back_all(4u << 20);
        CHECK(g_wb_calls >= 1 && g_wb_lock_free && g_wb_mapped && file_has(host, PAGE + 5, "the pass"));
        /* The suspension's, which waits no longer than it is told. */
        memcpy(w + 2 * PAGE + 7, "suspended", 9);
        g_wb_calls = 0;
        CHECK(mg_mem_write_back_all_until(mg_time_monotonic_ns() + 5000000000ull));
        CHECK(g_wb_calls >= 1 && g_wb_lock_free && g_wb_mapped && file_has(host, 2 * PAGE + 7, "suspended"));
        /* munmap: the pages to the file first, then gone. */
        memcpy(w + 100, "unmapped", 8);
        g_wb_calls = 0;
        CHECK(g_wb_munmap(w, 3 * PAGE) == 0);
        CHECK(g_wb_calls >= 1 && g_wb_lock_free && g_wb_mapped && file_has(host, 100, "unmapped") && file_has(host, 10, "msync'd"));
        mg_mem_write_back_io_hook = NULL;
    }
    CHECK(!mg_mem_file_copies());
    unlink_(file);
    free(host);
}

/*
 * The mappings' lock is never held waiting for the descriptors' lock (bionic/mg_libc_io.c, io_lock_wanted). A thread that
 * holds the descriptors' lock and meets a page the app gave back with madvise -- a pipe's bytes copied into a buffer there --
 * is mended by the fault handler, which takes the mappings' lock. The write-back took its hold of its file under the
 * mappings' lock, and mmap of a shared file its hold of the descriptor's, and each hold took the descriptors' lock: such a
 * thread and a fault's waited for each other for good, and every mmap, munmap, mprotect, madvise and descriptor of the app's
 * after them. Here a pipe is read into a page given back; then this thread holds the descriptors' lock, as a pipe's read
 * holds it while it copies, while msync writes back on another thread: the write-back lets the mappings' lock go before it
 * waits, another thread's mmap goes through meanwhile, and a page given back, touched by this thread with the descriptors'
 * lock held, is mended. (Should the write-back hold the mappings' lock the while, the page is not touched -- that would stand
 * still for good -- and the test fails.) Neither mmap of a shared file nor msync, the 5-second pass, the suspension's or
 * munmap takes the descriptors' lock under the mappings' lock.
 */
typedef int (*lo_msync_fn)(void *, size_t, int);
static lo_msync_fn g_lo_msync;
static u8 *g_lo_map;
static volatile i32 g_lo_past, g_lo_done;

static void lo_io_hook(void) { mg_atomic_xchg(&g_lo_past, 1); }

static MG_HOSTCB void lo_msync_thread(void *arg)
{
    (void)arg;
    g_lo_msync(g_lo_map, 3 * 4096, 4 /* MS_SYNC */);
    mg_atomic_xchg(&g_lo_done, 1);
}

static void test_mmap_lock_order(const char *scratch)
{
    typedef int (*open_fn)(const char *, int, int);
    typedef int (*close_fn)(int);
    typedef int (*unlink_fn)(const char *);
    typedef int (*ftruncate_fn)(int, goff);
    typedef int (*madvise_fn)(void *, size_t, int);
    typedef int (*pipe_fn)(int *);
    typedef gssize (*read_fn)(int, void *, size_t);
    typedef gssize (*write_fn)(int, const void *, size_t);
    enum { READ = 1, RW = 3, SHARED = 0x01, PRIVATE = 0x02, ANONYMOUS = 0x20, DONTNEED = 4, PAGE = 4096, BLOCK = 65536 };
    open_fn open_ = (open_fn)mg_bionic_find("open");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    unlink_fn unlink_ = (unlink_fn)mg_bionic_find("unlink");
    ftruncate_fn ftruncate_ = (ftruncate_fn)mg_bionic_find("ftruncate");
    madvise_fn madvise_ = (madvise_fn)mg_bionic_find("madvise");
    pipe_fn pipe_ = (pipe_fn)mg_bionic_find("pipe");
    read_fn read_ = (read_fn)mg_bionic_find("read");
    write_fn write_ = (write_fn)mg_bionic_find("write");
    char *host = mg_sprintf("%s/lock-order.bin", scratch);
    const char *file = "/lock-order-files/lock-order.bin";
    u8 *w = NULL, *ro = NULL;
    volatile u8 *g = NULL;
    int fd = -1, fds[2] = { -1, -1 }, i;
    u32 before, taken;
    mg_thread *t;
    mg_hold_seen seen;
    bool stuck = false, mapped = false, touched = false, piped = false;
    u32 stuck_owner = 0;
    say("mmap: the mappings' lock is never held waiting for the descriptors' lock");
    g_wb_mmap = (wb_mmap_fn)mg_bionic_find("mmap");
    g_wb_munmap = (wb_munmap_fn)mg_bionic_find("munmap");
    g_lo_msync = (lo_msync_fn)mg_bionic_find("msync");
    CHECK(open_ && close_ && unlink_ && ftruncate_ && madvise_ && pipe_ && read_ && write_ && g_wb_mmap && g_wb_munmap && g_lo_msync);
    if (!open_ || !close_ || !unlink_ || !ftruncate_ || !madvise_ || !pipe_ || !read_ || !write_ || !g_wb_mmap || !g_wb_munmap || !g_lo_msync) {
        free(host);
        return;
    }
    mg_fs_mount("/lock-order-files", scratch);
    before = mg_fd_lock_taken_under_mappings();
    fd = open_(file, 02 | 0100 | 01000, 0600);                    /* O_RDWR | O_CREAT | O_TRUNC */
    CHECK(fd >= 0 && ftruncate_(fd, 3 * PAGE) == 0);
    if (fd >= 0) {
        /* A writable one, written back, and a read-only copy kept in step: mmap holds the file for each. */
        w = (u8 *)g_wb_mmap(NULL, 3 * PAGE, RW, SHARED, fd, 0);
        ro = (u8 *)g_wb_mmap(NULL, PAGE, READ, SHARED, fd, 0);
        close_(fd);
    }
    if (w == (u8 *)(mg_addr)-1) w = NULL;
    if (ro == (u8 *)(mg_addr)-1) ro = NULL;
    CHECK(w && ro);
    /* Two blocks of 64 KB of anonymous memory, written, then given back. */
    g = (volatile u8 *)g_wb_mmap(NULL, 2 * BLOCK, RW, PRIVATE | ANONYMOUS, -1, 0);
    if (g == (volatile u8 *)(mg_addr)-1) g = NULL;
    CHECK(g != NULL);
    if (!w || !ro || !g) goto done;
    memset((void *)g, 0x5A, 2 * BLOCK);
    CHECK(madvise_((void *)g, 2 * BLOCK, DONTNEED) == 0);
    /* A pipe read into a page of the first block: the bytes copied with the descriptors' lock held, the fault mended meanwhile. */
    CHECK(pipe_(fds) == 0);
    if (fds[0] >= 0 && fds[1] >= 0) {
        piped = write_(fds[1], "piped", 5) == 5 && read_(fds[0], (void *)(g + 3 * PAGE + 10), 5) == 5;
        piped = piped && !memcmp((const void *)(g + 3 * PAGE + 10), "piped", 5) && g[3 * PAGE + 9] == 0 && g[3 * PAGE + 15] == 0;
        close_(fds[0]);
        close_(fds[1]);
    }
    say("  a pipe read into a page given back: %s", piped ? "its bytes" : "NOT ITS BYTES");
    CHECK(piped);
    /* The descriptors' lock held while msync writes back on another thread. */
    memcpy(w + 50, "held", 4);
    g_lo_map = w;
    g_lo_past = g_lo_done = 0;
    mg_mem_write_back_io_hook = lo_io_hook;
    mg_fd_lock();
    t = mg_thread_start(lo_msync_thread, NULL, 256u * 1024u, "lock-order-msync");
    /* Until the write-back is past the mappings' lock (its hook), or 0.4 s at least: the 5-second pass's write-back may hold
       the write-backs' lock meanwhile and wait for this thread itself, letting go nothing but the mappings' lock either. */
    for (i = 0; t && i < 200 && !g_lo_past && !stuck; i++) {
        mg_sleep_ns(2000000ull);
        if (mg_mem_lock_look(&seen) && seen.held_ns >= 200000000ull) {
            stuck = true;
            stuck_owner = seen.owner;
        }
    }
    if (t && !stuck) {
        mg_thread *m;
        int k;
        /* Its pages copied and the mappings' lock let go, it is on to its file and to letting its hold go, which waits for this
           thread (or it waits behind the pass's write-back, which does): another thread maps and unmaps meanwhile, and this
           one touches a page given back, in the second block. */
        g_wb_mapped = 0;
        m = mg_thread_start(wb_mapper, NULL, 256u * 1024u, "lock-order-mapper");
        for (k = 0; m && k < 1000 && !g_wb_mapped; k++) mg_sleep_ns(2000000ull);
        if (m) mg_thread_detach(m);
        mapped = g_wb_mapped != 0;
        touched = g[BLOCK + 100] == 0;
        g[BLOCK + 200] = 0x42;
        touched = touched && g[BLOCK + 200] == 0x42 && g[BLOCK + 201] == 0;
    }
    mg_fd_unlock();
    for (i = 0; t && i < 2500 && !g_lo_done; i++) mg_sleep_ns(2000000ull);
    if (t) {
        /* (Not joined while it has not ended: the test goes on either way.) */
        if (g_lo_done) mg_thread_join(t);
        else mg_thread_detach(t);
    }
    mg_mem_write_back_io_hook = NULL;
    if (stuck)
        say("  the descriptors' lock held: the mappings' lock HELD 0.2 s by host thread %u, which waits for it -- a fault on a page given "
            "back meanwhile would stand still for good", (unsigned)stuck_owner);
    else
        say("  the descriptors' lock held while msync wrote back on another thread: the mappings' lock %s, another thread's mmap %s, a "
            "page given back touched %s", g_lo_past ? "let go before it waited" : "free (it waited behind the 5-second pass's write-back)",
            mapped ? "through" : "NOT THROUGH", touched ? "and mended" : "NOT MENDED");
    CHECK(t != NULL && !stuck && mapped && touched && g_lo_done && file_has(host, 50, "held"));
    /* The other write-backs, and munmap's. */
    memcpy(w + PAGE + 20, "the pass", 8);
    mg_mem_write_back_all(4u << 20);
    CHECK(file_has(host, PAGE + 20, "the pass") && !memcmp(ro + 50, "held", 4));
    memcpy(w + 2 * PAGE + 30, "suspended", 9);
    CHECK(mg_mem_write_back_all_until(mg_time_monotonic_ns() + 5000000000ull) && file_has(host, 2 * PAGE + 30, "suspended"));
    memcpy(w + 70, "unmapped", 8);
    CHECK(g_wb_munmap(ro, PAGE) == 0 && g_wb_munmap(w, 3 * PAGE) == 0 && file_has(host, 70, "unmapped"));
    ro = w = NULL;
done:
    taken = mg_fd_lock_taken_under_mappings() - before;
    say("  the descriptors' lock taken under the mappings' lock: %u times", (unsigned)taken);
    CHECK_INT(taken, 0);
    if (ro) g_wb_munmap(ro, PAGE);
    if (w) g_wb_munmap(w, 3 * PAGE);
    if (g) g_wb_munmap((void *)g, 2 * BLOCK);
    CHECK(!mg_mem_file_copies());
    unlink_(file);
    free(host);
}

/*
 * What Zalo's libraries import of libc, libm and libz that was not there (each a stub that ended the app when called): POSIX
 * regular expressions (bionic/mg_regex.c), zlib's gzip files on the guest's files (bionic/mg_libz.c), j0 and j1,
 * eventfd_read and eventfd_write, fchmodat.
 */
typedef struct t_regex {
    int re_magic;
    size_t re_nsub;
    const char *re_endp;
    void *re_g;
} t_regex;
/* (regoff_t is an off_t: 32 bits in 32-bit Android, 64 in 64-bit.) */
typedef struct t_regmatch {
    goff so, eo;
} t_regmatch;

/* regexec of `pattern` (cflags) on `subject`: its result, and the first two matches' places as "so-eo so-eo" in `out`. */
static int regex_run(const char *pattern, int cflags, const char *subject, int eflags, char *out, size_t out_size)
{
    typedef int (*regcomp_fn)(t_regex *, const char *, int);
    typedef int (*regexec_fn)(const t_regex *, const char *, size_t, t_regmatch *, int);
    typedef void (*regfree_fn)(t_regex *);
    regcomp_fn comp = (regcomp_fn)mg_bionic_find("regcomp");
    regexec_fn exec = (regexec_fn)mg_bionic_find("regexec");
    regfree_fn rfree = (regfree_fn)mg_bionic_find("regfree");
    t_regex re;
    t_regmatch m[4];
    int r;
    if (out_size) out[0] = 0;
    if (!comp || !exec || !rfree) return -100;
    memset(&re, 0, sizeof(re));
    r = comp(&re, pattern, cflags);
    if (r) return -r;
    memset(m, 0xff, sizeof(m));
    if (eflags & 4) {          /* REG_STARTEND: the range in m[0] */
        m[0].so = 2;
        m[0].eo = (i32)strlen(subject) - 2;
    }
    r = exec(&re, subject, 4, m, eflags);
    if (r == 0) snprintf(out, out_size, "%d-%d %d-%d %d-%d", (int)m[0].so, (int)m[0].eo, (int)m[1].so, (int)m[1].eo, (int)m[2].so, (int)m[2].eo);
    rfree(&re);
    return r;
}

/*
 * What a walk (ftw, nftw) told its function, in the order told: "path what base level", what being F (a file), D (a
 * directory entered), R (one not read), P (one left) or N (no stat); and what was wrong about a call (`bad`): a stat that
 * is not the file's, a name that does not start where it is said to, a working directory that is not the file's.
 */
typedef struct t_ftw {
    int base, level;
} t_ftw;
static struct {
    char told[16][96];
    int count, bad, stop_at;
    bool chdir;
    int (*stat)(const char *, void *);
    char *(*getcwd)(char *, size_t);
    int (*remove)(const char *);
} g_walk;

static void walk_begin(int stop_at, bool chdir, int (*remove_)(const char *))
{
    memset(g_walk.told, 0, sizeof(g_walk.told));
    g_walk.count = g_walk.bad = 0;
    g_walk.stop_at = stop_at;
    g_walk.chdir = chdir;
    g_walk.remove = remove_;
}

/* Where in the order told a line is, -1 when it was not told. */
static int walk_has(const char *line)
{
    int i;
    for (i = 0; i < g_walk.count && i < 16; i++)
        if (!strcmp(g_walk.told[i], line)) return i;
    return -1;
}

static int walk_told(const char *path, const void *st, int what, t_ftw *f)
{
    u8 now[256];
    char cwd[128];
    const char *slash = strrchr(path, '/');
    if (g_walk.count < 16)
        snprintf(g_walk.told[g_walk.count], sizeof(g_walk.told[0]), "%s %c %d %d", path, what >= 0 && what < 5 ? "FDRPN"[what] : '?',
                 f ? f->base : -1, f ? f->level : -1);
    /* (The stat up to the times, which every ABI's has in its first 56 bytes; not of what the walk is removing.) */
    memset(now, 0, sizeof(now));
    if (!g_walk.remove && (!st || g_walk.stat(path, now) != 0 || memcmp(now, st, 56))) g_walk.bad++;
    if (f && f->base > 0 && path[f->base - 1] != '/') g_walk.bad++;
    if (f && f->level > 0 && (!slash || f->base != (int)(slash + 1 - path))) g_walk.bad++;
    if (g_walk.chdir && f && f->level > 0 &&
        (!g_walk.getcwd(cwd, sizeof(cwd)) || strlen(cwd) != (size_t)(f->base - 1) || strncmp(cwd, path, (size_t)(f->base - 1))))
        g_walk.bad++;
    if (g_walk.remove && g_walk.remove(path) != 0) g_walk.bad++;
    return g_walk.count++ == g_walk.stop_at ? 77 : 0;
}
static int walk_told3(const char *path, const void *st, int what) { return walk_told(path, st, what, NULL); }

/*
 * Surface control composed into a window (ndk/mg_ndk.c): a window of the test's own, 8 x 4 pixels, whose software buffer
 * the composition fills, two layers under it with hardware buffers of two colours -- one scaled up to the whole window by its
 * geometry, one above it by its z order, placed by its position and clipped by the window -- and the transaction's callbacks,
 * committed then complete, with stats that name both layers. Then one layer hidden, and the window drawn again without it.
 */
typedef struct sc_window_buf {
    i32 width, height, stride, format;
    void *bits;
    u32 reserved[6];
} sc_window_buf;
static u32 g_sc_pixels[8 * 4];
static int g_sc_posts, g_sc_locks;
static void sc_win_size(const mg_nwindow *w, int *width, int *height) { (void)w; *width = 8; *height = 4; }
static bool sc_win_valid(const mg_nwindow *w) { (void)w; return true; }
static int sc_win_lock(mg_nwindow *w, void *buffer, i32 *dirty)
{
    sc_window_buf *b = (sc_window_buf *)buffer;
    (void)w;
    (void)dirty;
    memset(b, 0, sizeof(*b));
    b->width = 8, b->height = 4, b->stride = 8, b->format = 1;
    b->bits = g_sc_pixels;
    g_sc_locks++;
    return 0;
}
static int sc_win_unlock(mg_nwindow *w) { (void)w; g_sc_posts++; return 0; }
static const mg_nwindow_ops k_sc_window = { sc_win_size, sc_win_valid, sc_win_lock, sc_win_unlock, NULL, NULL, NULL, NULL, NULL, NULL };
/* A window that composes its layers itself (a SurfaceView's, on the graphics processor): what it was given, and whether it takes it. */
static int g_sc_composed, g_sc_compose_n, g_sc_compose_w, g_sc_compose_h;
static bool g_sc_compose_takes;
static mg_nwindow_layer g_sc_layers[4];
static bool sc_win_compose(mg_nwindow *w, const mg_nwindow_layer *layers, int n, int width, int height)
{
    (void)w;
    g_sc_composed++;
    g_sc_compose_n = n;
    g_sc_compose_w = width;
    g_sc_compose_h = height;
    memset(g_sc_layers, 0, sizeof(g_sc_layers));
    if (n > 0) memcpy(g_sc_layers, layers, sizeof(*layers) * (size_t)(n < 4 ? n : 4));
    return g_sc_compose_takes;
}
static const mg_nwindow_ops k_sc_gpu_window = { sc_win_size, sc_win_valid, sc_win_lock, sc_win_unlock, NULL, NULL, NULL, NULL, NULL, sc_win_compose };
static bool sc_layer_is(int i, void *buffer, i32 l, i32 t, i32 r, i32 b, i32 dl, i32 dt, i32 dr, i32 db)
{
    const mg_nwindow_layer *x = &g_sc_layers[i];
    return x->buffer == buffer && x->src[0] == l && x->src[1] == t && x->src[2] == r && x->src[3] == b && x->dst[0] == dl && x->dst[1] == dt &&
           x->dst[2] == dr && x->dst[3] == db;
}
typedef struct sc_heard {
    int commits, completes, order, controls, fences;
    i64 latch;
} sc_heard;
static sc_heard g_sc_heard;
static void sc_told(void *ctx, void *stats, bool complete)
{
    typedef void (*controls_fn)(void *, void ***, size_t *);
    typedef void (*release_fn)(void **);
    typedef int (*fence_fn)(void *, void *);
    typedef int (*present_fn)(void *);
    typedef i64 (*latch_fn)(void *);
    controls_fn controls = (controls_fn)mg_bionic_find("ASurfaceTransactionStats_getASurfaceControls");
    release_fn release = (release_fn)mg_bionic_find("ASurfaceTransactionStats_releaseASurfaceControls");
    fence_fn fence = (fence_fn)mg_bionic_find("ASurfaceTransactionStats_getPreviousReleaseFenceFd");
    present_fn present = (present_fn)mg_bionic_find("ASurfaceTransactionStats_getPresentFenceFd");
    latch_fn latch = (latch_fn)mg_bionic_find("ASurfaceTransactionStats_getLatchTime");
    void **list = NULL;
    size_t n = 0, i;
    (void)ctx;
    if (complete) {
        g_sc_heard.completes++;
        if (g_sc_heard.commits) g_sc_heard.order++;
    } else {
        g_sc_heard.commits++;
    }
    if (!controls || !release || !fence || !present || !latch) return;
    controls(stats, &list, &n);
    g_sc_heard.controls = (int)n;
    for (i = 0; i < n; i++)
        if (fence(stats, list[i]) != -1) g_sc_heard.fences++;
    if (present(stats) != -1) g_sc_heard.fences++;
    g_sc_heard.latch = latch(stats);
    release(list);
}
static void sc_committed(void *ctx, void *stats) { sc_told(ctx, stats, false); }
static void sc_completed(void *ctx, void *stats) { sc_told(ctx, stats, true); }

static void test_surface_control(void)
{
    typedef struct { u32 width, height, layers, format; u64 usage; u32 stride, rfu0; u64 rfu1; } desc_t;
    typedef struct { i32 left, top, right, bottom; } rect_t;
    typedef int (*alloc_fn)(const desc_t *, void **);
    typedef void (*ref_fn)(void *);
    typedef int (*lock_fn)(void *, u64, int, const void *, void **);
    typedef int (*unlock_fn)(void *, int *);
    typedef void *(*from_window_fn)(void *, const char *);
    typedef void *(*create_fn)(void *, const char *);
    typedef void *(*tcreate_fn)(void);
    typedef void (*t1_fn)(void *);
    typedef void (*buffer_fn)(void *, void *, void *, int);
    typedef void (*geometry_fn)(void *, void *, const rect_t *, const rect_t *, i32);
    typedef void (*pos_fn)(void *, void *, i32, i32);
    typedef void (*int_fn)(void *, void *, i32);
    typedef void (*cb_fn)(void *, void *, void (*)(void *, void *));
    alloc_fn allocate = (alloc_fn)mg_bionic_find("AHardwareBuffer_allocate");
    ref_fn release = (ref_fn)mg_bionic_find("AHardwareBuffer_release");
    lock_fn lock = (lock_fn)mg_bionic_find("AHardwareBuffer_lock");
    unlock_fn unlock = (unlock_fn)mg_bionic_find("AHardwareBuffer_unlock");
    from_window_fn from_window = (from_window_fn)mg_bionic_find("ASurfaceControl_createFromWindow");
    create_fn create = (create_fn)mg_bionic_find("ASurfaceControl_create");
    t1_fn sc_release = (t1_fn)mg_bionic_find("ASurfaceControl_release");
    tcreate_fn tcreate = (tcreate_fn)mg_bionic_find("ASurfaceTransaction_create");
    t1_fn apply = (t1_fn)mg_bionic_find("ASurfaceTransaction_apply"), tdelete = (t1_fn)mg_bionic_find("ASurfaceTransaction_delete");
    buffer_fn set_buffer = (buffer_fn)mg_bionic_find("ASurfaceTransaction_setBuffer");
    geometry_fn set_geometry = (geometry_fn)mg_bionic_find("ASurfaceTransaction_setGeometry");
    pos_fn set_position = (pos_fn)mg_bionic_find("ASurfaceTransaction_setPosition");
    int_fn set_z = (int_fn)mg_bionic_find("ASurfaceTransaction_setZOrder"), set_visible = (int_fn)mg_bionic_find("ASurfaceTransaction_setVisibility");
    cb_fn on_commit = (cb_fn)mg_bionic_find("ASurfaceTransaction_setOnCommit"), on_complete = (cb_fn)mg_bionic_find("ASurfaceTransaction_setOnComplete");
    void (*reparent)(void *, void *, void *) = (void (*)(void *, void *, void *))mg_bionic_find("ASurfaceTransaction_reparent");
    desc_t want = { 4, 2, 1, 1, 0x33, 0, 0, 0 };   /* R8G8B8A8, CPU read and write often */
    void *red = NULL, *blue = NULL, *root, *under, *over, *t;
    u32 *px;
    mg_nwindow *w;
    rect_t src = { 0, 0, 4, 2 }, dst = { 0, 0, 8, 4 };
    int i;
    say("surface control: layers of a window composed into it, and the transaction's callbacks");
    CHECK(allocate && release && lock && unlock && from_window && create && sc_release && tcreate && apply && tdelete && set_buffer && set_geometry &&
          set_position && set_z && set_visible && on_commit && on_complete);
    if (!allocate || !release || !lock || !unlock || !from_window || !create || !sc_release || !tcreate || !apply || !tdelete || !set_buffer ||
        !set_geometry || !set_position || !set_z || !set_visible || !on_commit || !on_complete)
        return;
    CHECK(allocate(&want, &red) == 0 && allocate(&want, &blue) == 0);
    if (!red || !blue) return;
    CHECK(lock(red, 0x30, -1, NULL, (void **)&px) == 0);
    for (i = 0; i < 8; i++) px[i] = 0xFF0000FFu;    /* R, G, B, A in memory: red */
    unlock(red, NULL);
    CHECK(lock(blue, 0x30, -1, NULL, (void **)&px) == 0);
    for (i = 0; i < 8; i++) px[i] = 0xFFFF0000u;    /* blue */
    unlock(blue, NULL);
    w = mg_nwindow_create(8, 4);
    w->ops = &k_sc_window;
    memset(g_sc_pixels, 0x55, sizeof(g_sc_pixels));
    memset(&g_sc_heard, 0, sizeof(g_sc_heard));
    root = from_window(w, "root");
    under = create(root, "under");
    over = create(root, "over");
    CHECK(root && under && over && create(NULL, "none") == NULL);
    t = tcreate();
    set_buffer(t, under, red, -1);
    set_geometry(t, under, &src, &dst, 0);       /* 4 x 2 scaled up to the whole window */
    set_buffer(t, over, blue, -1);
    set_position(t, over, 6, 3);                 /* its 4 x 2 at (6, 3): two pixels of it within the window */
    set_z(t, over, 1);
    on_commit(t, NULL, sc_committed);
    on_complete(t, NULL, sc_completed);
    apply(t);
    CHECK(g_sc_posts == 1 && g_sc_locks == 1);
    CHECK(g_sc_pixels[0] == 0xFF0000FFu && g_sc_pixels[5 + 2 * 8] == 0xFF0000FFu && g_sc_pixels[0 + 3 * 8] == 0xFF0000FFu);
    CHECK(g_sc_pixels[6 + 3 * 8] == 0xFFFF0000u && g_sc_pixels[7 + 3 * 8] == 0xFFFF0000u && g_sc_pixels[5 + 3 * 8] == 0xFF0000FFu);
    CHECK(g_sc_heard.commits == 1 && g_sc_heard.completes == 1 && g_sc_heard.order == 1);
    CHECK(g_sc_heard.controls == 2 && g_sc_heard.fences == 0 && g_sc_heard.latch > 0);
    /* The layer under hidden: the window drawn again, cleared where it was, the other layer as it was. */
    set_visible(t, under, 0);
    apply(t);
    CHECK(g_sc_posts == 2 && g_sc_pixels[0] == 0 && g_sc_pixels[6 + 3 * 8] == 0xFFFF0000u);
    CHECK(g_sc_heard.commits == 1 && g_sc_heard.completes == 1);  /* (callbacks are a transaction's once) */
    /* The other taken out of the tree (Chromium's way of removing an overlay): the window it left is drawn again without it. */
    if (reparent) {
        reparent(t, over, NULL);
        apply(t);
        CHECK(g_sc_posts == 3 && g_sc_pixels[6 + 3 * 8] == 0);
    }
    tdelete(t);
    sc_release(over);
    sc_release(under);
    sc_release(root);
    mg_nwindow_release(w);

    /*
     * A window that composes its layers itself, on the graphics processor (a SurfaceView's: drivers/mg_java_ndk.c): given the
     * layers, the lowest first, each with the part of its buffer and its place in the window, and its software buffer never
     * locked -- where every frame of Chrome's page went through it, read back and copied (Megler 778). Where it cannot take a
     * frame, the frame is copied into its software buffer as before.
     */
    say("surface control: a window that composes its layers on the graphics processor is given them, its software buffer not locked");
    w = mg_nwindow_create(8, 4);
    w->ops = &k_sc_gpu_window;
    memset(g_sc_pixels, 0x55, sizeof(g_sc_pixels));
    g_sc_posts = g_sc_locks = g_sc_composed = 0;
    g_sc_compose_takes = true;
    root = from_window(w, "root");
    under = create(root, "under");
    over = create(root, "over");
    t = tcreate();
    set_buffer(t, under, red, -1);
    set_geometry(t, under, &src, &dst, 0);
    set_buffer(t, over, blue, -1);
    set_position(t, over, 6, 3);
    set_z(t, over, 1);
    apply(t);
    CHECK(g_sc_composed == 1 && g_sc_locks == 0 && g_sc_posts == 0 && g_sc_pixels[0] == 0x55555555u);
    CHECK(g_sc_compose_n == 2 && g_sc_compose_w == 8 && g_sc_compose_h == 4);
    CHECK(sc_layer_is(0, red, 0, 0, 4, 2, 0, 0, 8, 4) && sc_layer_is(1, blue, 0, 0, 4, 2, 6, 3, 10, 5));
    /* Hidden, a layer is not given; reordered, the order is the new one. */
    set_visible(t, under, 0);
    apply(t);
    CHECK(g_sc_composed == 2 && g_sc_compose_n == 1 && sc_layer_is(0, blue, 0, 0, 4, 2, 6, 3, 10, 5));
    set_visible(t, under, 1);
    set_z(t, over, -1);
    apply(t);
    CHECK(g_sc_composed == 3 && g_sc_compose_n == 2 && sc_layer_is(0, blue, 0, 0, 4, 2, 6, 3, 10, 5) && sc_layer_is(1, red, 0, 0, 4, 2, 0, 0, 8, 4));
    /* Not taken: copied into the software buffer, the red layer now over the blue one. */
    g_sc_compose_takes = false;
    set_z(t, over, 1);
    apply(t);
    CHECK(g_sc_composed == 4 && g_sc_locks == 1 && g_sc_posts == 1);
    CHECK(g_sc_pixels[0] == 0xFF0000FFu && g_sc_pixels[6 + 3 * 8] == 0xFFFF0000u && g_sc_pixels[5 + 3 * 8] == 0xFF0000FFu);
    tdelete(t);
    sc_release(over);
    sc_release(under);
    sc_release(root);
    mg_nwindow_release(w);
    release(red);
    release(blue);
}

static void test_libc_gaps(const char *scratch)
{
    enum { EXT = 1, ICASE = 2, NOSUB = 4, NEWLINE = 8 };
    char out[96];
    say("regcomp and regexec: extended and basic, the leftmost longest, subexpressions, classes, flags, errors");
    CHECK(regex_run("a|ab", EXT, "xxab", 0, out, sizeof(out)) == 0 && !strncmp(out, "2-4", 3));
    CHECK(regex_run("^([a-z]+)@([a-z]+)\\.com$", EXT, "bob@mail.com", 0, out, sizeof(out)) == 0 && !strcmp(out, "0-12 0-3 4-8"));
    CHECK(regex_run("\\(ab\\)*c\\1", 0, "ababcab", 0, out, sizeof(out)) == 0 && !strncmp(out, "0-7 2-4", 7));
    CHECK(regex_run("hello", ICASE, "Say HELLO", 0, out, sizeof(out)) == 0 && !strncmp(out, "4-9", 3));
    CHECK(regex_run("^b", NEWLINE, "a\nb", 0, out, sizeof(out)) == 0 && !strncmp(out, "2-3", 3));
    CHECK(regex_run("^b", 0, "a\nb", 0, out, sizeof(out)) == 1);
    CHECK(regex_run("x{2,3}", EXT, "xxxx", 0, out, sizeof(out)) == 0 && !strncmp(out, "0-3", 3));
    CHECK(regex_run("x\\{2\\}", 0, "axxx", 0, out, sizeof(out)) == 0 && !strncmp(out, "1-3", 3));
    CHECK(regex_run("[[:digit:]]+", EXT, "ab123c", 0, out, sizeof(out)) == 0 && !strncmp(out, "2-5", 3));
    CHECK(regex_run("[^[:space:]]+", EXT, "  hi ", 0, out, sizeof(out)) == 0 && !strncmp(out, "2-4", 3));
    CHECK(regex_run("[]a]+", EXT, "x]a]", 0, out, sizeof(out)) == 0 && !strncmp(out, "1-4", 3));
    CHECK(regex_run("[a-c-]+", EXT, "zb-cq", 0, out, sizeof(out)) == 0 && !strncmp(out, "1-4", 3));
    CHECK(regex_run("\\bcat\\b", EXT, "concat cat", 0, out, sizeof(out)) == 0 && !strncmp(out, "7-10", 4));
    CHECK(regex_run("(a*)+b", EXT, "aab", 0, out, sizeof(out)) == 0 && !strncmp(out, "0-3", 3));
    CHECK(regex_run("b+", EXT | NOSUB, "abbbc", 0, out, sizeof(out)) == 0);
    CHECK(regex_run("^abc$", EXT, "xxabcxx", 4 /* REG_STARTEND */, out, sizeof(out)) == 0 && !strncmp(out, "2-5", 3));
    CHECK(regex_run("abc", EXT, "abd", 0, out, sizeof(out)) == 1);
    CHECK(regex_run("", EXT, "anything", 0, out, sizeof(out)) == 0 && !strncmp(out, "0-0", 3));
    /* The errors, as bionic's numbers. */
    CHECK(regex_run("a(", EXT, "a", 0, out, sizeof(out)) == -8);
    CHECK(regex_run("[a", EXT, "a", 0, out, sizeof(out)) == -7);
    CHECK(regex_run("a{2,1}", EXT, "a", 0, out, sizeof(out)) == -10);
    CHECK(regex_run("\\(a\\)\\2", 0, "aa", 0, out, sizeof(out)) == -6);
    CHECK(regex_run("[[:foo:]]", EXT, "a", 0, out, sizeof(out)) == -4);
    CHECK(regex_run("a\\", EXT, "a", 0, out, sizeof(out)) == -5);
    {
        typedef size_t (*regerror_fn)(int, const t_regex *, char *, size_t);
        regerror_fn err = (regerror_fn)mg_bionic_find("regerror");
        char text[16];
        CHECK(err && err(1, NULL, text, sizeof(text)) == strlen("regexec() failed to match") + 1 && !strcmp(text, "regexec() faile"));
    }
    /* A long subject: one byte's repetition takes no stack a byte; a nested one gives up a path too deep, and returns. */
    {
        enum { N = 200000 };
        char *big = (char *)mg_alloc(N + 2);
        memset(big, 'a', N);
        big[N] = 'b';
        CHECK(regex_run(".*b", EXT, big, 0, out, sizeof(out)) == 0 && !strncmp(out, "0-200001", 8));
        big[N] = 'a';
        CHECK(regex_run("(a|b)*c", EXT, big, 0, out, sizeof(out)) == 1);
        free(big);
    }

    say("gzip files on the guest's files: written, read back by lines, rewound; a plain file read as it is");
    {
        typedef void *(*gzopen_fn)(const char *, const char *);
        typedef int (*gzputs_fn)(void *, const char *);
        typedef int (*gzwrite_fn)(void *, const void *, unsigned);
        typedef char *(*gzgets_fn)(void *, char *, int);
        typedef int (*gzfile_fn)(void *);
        typedef int (*open_fn)(const char *, int, int);
        typedef long (*io_fn)(int, void *, size_t);
        typedef int (*close_fn)(int);
        gzopen_fn gzopen_ = (gzopen_fn)mg_bionic_find("gzopen");
        gzputs_fn gzputs_ = (gzputs_fn)mg_bionic_find("gzputs");
        gzwrite_fn gzwrite_ = (gzwrite_fn)mg_bionic_find("gzwrite");
        gzgets_fn gzgets_ = (gzgets_fn)mg_bionic_find("gzgets");
        gzfile_fn gzclose_ = (gzfile_fn)mg_bionic_find("gzclose"), gzeof_ = (gzfile_fn)mg_bionic_find("gzeof");
        gzfile_fn gzrewind_ = (gzfile_fn)mg_bionic_find("gzrewind"), gzdirect_ = (gzfile_fn)mg_bionic_find("gzdirect");
        open_fn open_ = (open_fn)mg_bionic_find("open");
        io_fn read_ = (io_fn)mg_bionic_find("read"), write_ = (io_fn)mg_bionic_find("write");
        close_fn close_ = (close_fn)mg_bionic_find("close");
        const char *gz = "/syscall-files/log.gz", *plain = "/syscall-files/plain.txt";
        char line[64];
        u8 head[2] = { 0, 0 };
        void *f;
        int fd;
        mg_fs_mount("/syscall-files", scratch);
        CHECK(gzopen_ && gzputs_ && gzwrite_ && gzgets_ && gzclose_ && gzeof_ && gzrewind_ && gzdirect_ && open_ && read_ && write_ && close_);
        if (gzopen_ && gzputs_ && gzwrite_ && gzgets_ && gzclose_ && gzeof_ && gzrewind_ && gzdirect_ && open_ && read_ && write_ && close_) {
            f = gzopen_(gz, "wb6");
            CHECK(f && gzputs_(f, "line one\n") == 9 && gzwrite_(f, "line two\n", 9) == 9 && gzclose_(f) == 0);
            fd = open_(gz, 0, 0);
            CHECK(fd >= 0 && read_(fd, head, 2) == 2 && head[0] == 0x1f && head[1] == 0x8b);
            if (fd >= 0) close_(fd);
            f = gzopen_(gz, "rb");
            CHECK(f != NULL);
            if (f) {
                CHECK(gzgets_(f, line, sizeof(line)) && !strcmp(line, "line one\n"));
                CHECK(gzgets_(f, line, sizeof(line)) && !strcmp(line, "line two\n"));
                CHECK(!gzgets_(f, line, sizeof(line)) && gzeof_(f));
                CHECK(gzrewind_(f) == 0 && gzgets_(f, line, sizeof(line)) && !strcmp(line, "line one\n") && !gzdirect_(f));
                CHECK(gzclose_(f) == 0);
            }
            fd = open_(plain, 01 | 0100 | 01000, 0600);
            CHECK(fd >= 0 && write_(fd, "as it is\n", 9) == 9);
            if (fd >= 0) close_(fd);
            f = gzopen_(plain, "rb");
            CHECK(f && gzgets_(f, line, sizeof(line)) && !strcmp(line, "as it is\n") && gzdirect_(f));
            if (f) gzclose_(f);
        }
    }

    say("j0 and j1, erfcl and its like, eventfd_read and eventfd_write, eventfd and memfd_create refusing unknown flags, fchmodat");
    {
        typedef gdouble (*d_fn)(gdouble);                /* (as guest code calls them: softfp's bits on 32-bit ARM) */
        typedef int (*eventfd_fn)(unsigned, int);
        typedef int (*efd_read_fn)(int, u64 *);
        typedef int (*efd_write_fn)(int, u64);
        typedef int (*fchmodat_fn)(int, const char *, unsigned, int);
        typedef int (*close_fn)(int);
        d_fn j0_ = (d_fn)mg_bionic_find("j0"), j1_ = (d_fn)mg_bionic_find("j1");
        eventfd_fn eventfd_ = (eventfd_fn)mg_bionic_find("eventfd");
        efd_read_fn efd_read = (efd_read_fn)mg_bionic_find("eventfd_read");
        efd_write_fn efd_write = (efd_write_fn)mg_bionic_find("eventfd_write");
        fchmodat_fn fchmodat_ = (fchmodat_fn)mg_bionic_find("fchmodat");
        close_fn close_ = (close_fn)mg_bionic_find("close");
        u64 v = 0;
        int fd;
        CHECK(j0_ && j1_ && eventfd_ && efd_read && efd_write && fchmodat_ && close_);
        if (j0_ && j1_) {
#define J0(x) mg_gd(j0_(mg_gdb(x)))
#define J1(x) mg_gd(j1_(mg_gdb(x)))
            CHECK(fabs(J0(0) - 1) < 1e-15 && fabs(J0(1) - 0.7651976865579666) < 1e-12 && fabs(J0(-3) - J0(3)) < 1e-15);
            CHECK(fabs(J0(10) - -0.2459357644513483) < 1e-10 && fabs(J0(20) - 0.1670246643405831) < 1e-10);
            CHECK(fabs(J1(1) - 0.4400505857449335) < 1e-12 && fabs(J1(-1) + 0.4400505857449335) < 1e-12 && fabs(J1(15) - 0.2051040386135228) < 1e-10);
#undef J0
#undef J1
        }
        {
            /* The long double ones (imo Lite's call engine, libimostream.so, imports erfcl): gldouble, computed in double. */
            typedef gldouble (*l_fn)(gldouble);
            l_fn erfl_ = (l_fn)mg_bionic_find("erfl"), erfcl_ = (l_fn)mg_bionic_find("erfcl");
            l_fn tgammal_ = (l_fn)mg_bionic_find("tgammal"), lgammal_ = (l_fn)mg_bionic_find("lgammal");
            CHECK(erfl_ && erfcl_ && tgammal_ && lgammal_);
            if (erfl_ && erfcl_ && tgammal_ && lgammal_) {
#define L(fn, x) mg_gld(fn(mg_gldb(x)))
                CHECK(fabs(L(erfcl_, 0.5) - 0.4795001221869535) < 1e-12 && fabs(L(erfl_, 0.5) - 0.5204998778130465) < 1e-12);
                CHECK(L(erfcl_, 0.0) == 1.0 && fabs(L(erfcl_, -2.0) - 1.9953222650189527) < 1e-12);
                CHECK(fabs(L(tgammal_, 5.0) - 24.0) < 1e-9 && fabs(L(lgammal_, 10.0) - 12.801827480081469) < 1e-9);
#undef L
            }
        }
        if (eventfd_ && efd_read && efd_write && close_) {
            typedef int (*memfd_fn)(const char *, unsigned);
            typedef long (*syscall_fn)(long, ...);
            memfd_fn memfd_ = (memfd_fn)mg_bionic_find("memfd_create");
            syscall_fn syscall_ = (syscall_fn)mg_bionic_find("syscall");
            fd = eventfd_(0, 0);
            CHECK(fd >= 0 && efd_write(fd, 5) == 0 && efd_write(fd, 2) == 0 && efd_read(fd, &v) == 0 && v == 7);
            if (fd >= 0) close_(fd);
            /*
             * Flags the kernel does not know are refused with EINVAL, as Linux refuses them: Chrome's Mojo asks
             * eventfd2(0, ~0) and memfd_create("", ~0) whether the kernel has them and CHECKs that the answer is EINVAL.
             */
            CHECK(eventfd_(0, ~0) == -1 && *mg_errno_ptr() == 22);
            fd = eventfd_(0, 1 | 04000 | 02000000);         /* EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC */
            CHECK(fd >= 0);
            if (fd >= 0) close_(fd);
            CHECK(memfd_ && syscall_);
            if (memfd_ && syscall_) {
                CHECK(memfd_("", ~0u) == -1 && *mg_errno_ptr() == 22);
                /* (By its number too, as Mojo calls it: 385 on 32-bit ARM.) */
                if (MG_ARCH_ARM32) CHECK(syscall_(385, "", ~0u) == -1 && *mg_errno_ptr() == 22 && syscall_(356, 0, ~0) == -1 && *mg_errno_ptr() == 22);
                fd = memfd_("mojo_channel_linux", 1 | 2);     /* MFD_CLOEXEC | MFD_ALLOW_SEALING */
                CHECK(fd >= 0);
                if (fd >= 0) close_(fd);
            }
        }
        if (fchmodat_) CHECK(fchmodat_(-100, "/syscall-files/log.gz", 0644, 0) == 0 && fchmodat_(-100, "/syscall-files/none", 0644, 0) == -1);
    }

    say("surface control: every function Chromium 158 loads by dlsym when the platform says it is Android 14");
    {
        /* (ui/gfx/android/android_surface_control_compat.cc: one missing is a LOG(FATAL); Chrome 158 ended on fromJava.) */
        static const char *const names[] = {
            "ASurfaceControl_createFromWindow", "ASurfaceControl_create", "ASurfaceControl_fromJava", "ASurfaceControl_release",
            "ASurfaceTransaction_create", "ASurfaceTransaction_delete", "ASurfaceTransaction_apply", "ASurfaceTransaction_setOnComplete",
            "ASurfaceTransaction_setOnCommit", "ASurfaceTransaction_reparent", "ASurfaceTransaction_setVisibility",
            "ASurfaceTransaction_setZOrder", "ASurfaceTransaction_setBuffer", "ASurfaceTransaction_setGeometry",
            "ASurfaceTransaction_setPosition", "ASurfaceTransaction_setScale", "ASurfaceTransaction_setCrop",
            "ASurfaceTransaction_setBufferTransparency", "ASurfaceTransaction_setDamageRegion", "ASurfaceTransaction_setBufferDataSpace",
            "ASurfaceTransaction_setHdrMetadata_cta861_3", "ASurfaceTransaction_setHdrMetadata_smpte2086",
            "ASurfaceTransaction_setExtendedRangeBrightness", "ASurfaceTransaction_setFrameRate", "ASurfaceTransaction_setFrameTimeline",
            "ASurfaceTransactionStats_getPresentFenceFd", "ASurfaceTransactionStats_getLatchTime",
            "ASurfaceTransactionStats_getASurfaceControls", "ASurfaceTransactionStats_releaseASurfaceControls",
            "ASurfaceTransactionStats_getPreviousReleaseFenceFd", "ASurfaceTransaction_setEnableBackPressure",
        };
        size_t i;
        for (i = 0; i < MG_COUNT(names); i++) {
            CHECK(mg_bionic_find(names[i]) != NULL);
            if (!mg_bionic_find(names[i])) say("  not there: %s", names[i]);
        }
        {
            typedef void *(*from_java_fn)(void *, void *);
            from_java_fn from_java = (from_java_fn)mg_bionic_find("ASurfaceControl_fromJava");
            if (from_java) CHECK(from_java(NULL, NULL) == NULL);
        }
    }
    test_surface_control();

    say("getgrgid, getgrnam and initgroups: the app's one group, none other (Jetpack Joyride's libmortargame.so imports them)");
    {
        typedef struct { char *name, *passwd; u32 gid; char **mem; } t_group;
        typedef t_group *(*getgrgid_fn)(u32);
        typedef t_group *(*getgrnam_fn)(const char *);
        typedef int (*initgroups_fn)(const char *, u32);
        typedef int *(*errno_fn)(void);
        getgrgid_fn getgrgid_ = (getgrgid_fn)mg_bionic_find("getgrgid");
        getgrnam_fn getgrnam_ = (getgrnam_fn)mg_bionic_find("getgrnam");
        initgroups_fn initgroups_ = (initgroups_fn)mg_bionic_find("initgroups");
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        t_group *g;
        CHECK(getgrgid_ && getgrnam_ && initgroups_ && errno_);
        if (getgrgid_ && getgrnam_ && initgroups_ && errno_) {
            g = getgrgid_(10100);
            CHECK(g && g->gid == 10100 && g->name && !strcmp(g->name, "u0_a100") && g->mem && !g->mem[0]);
            CHECK(getgrgid_(0) == NULL);
            g = getgrnam_("u0_a100");
            CHECK(g && g->gid == 10100);
            CHECK(getgrnam_("root") == NULL);
            CHECK(initgroups_("u0_a100", 10100) == 0);
            CHECK(initgroups_("root", 0) == -1 && *errno_() == GE_PERM);
        }
    }

    say("time64.h's localtime64, gmtime64, ctime64_r; getdtablesize, getresuid, tkill and tgkill by a thread's id");
    {
        /* (GameMaker's libyoyo.so imports localtime64 and gmtime64, issue #99; Unity's libmono.so getdtablesize, getresuid and
           tkill, issue #53: each was "not provided".) */
        typedef struct { int sec, min, hour, mday, mon, year, wday, yday, isdst; glong gmtoff; const char *zone; } tm_t;
        typedef tm_t *(*tm64_fn)(const i64 *);
        typedef char *(*ctime64_r_fn)(const i64 *, char *);
        typedef char *(*asctime_r_fn)(const tm_t *, char *);
        typedef int (*int_fn)(void);
        typedef int (*res_fn)(u32 *, u32 *, u32 *);
        typedef int (*tkill_fn)(int, int);
        typedef int (*tgkill_fn)(int, int, int);
        typedef int *(*errno_fn)(void);
        tm64_fn gmtime64_ = (tm64_fn)mg_bionic_find("gmtime64"), localtime64_ = (tm64_fn)mg_bionic_find("localtime64");
        ctime64_r_fn ctime64_r_ = (ctime64_r_fn)mg_bionic_find("ctime64_r");
        asctime_r_fn asctime64_r_ = (asctime_r_fn)mg_bionic_find("asctime64_r");
        int_fn getdtablesize_ = (int_fn)mg_bionic_find("getdtablesize"), gettid_ = (int_fn)mg_bionic_find("gettid"), getpid_ = (int_fn)mg_bionic_find("getpid");
        res_fn getresuid_ = (res_fn)mg_bionic_find("getresuid"), getresgid_ = (res_fn)mg_bionic_find("getresgid");
        tkill_fn tkill_ = (tkill_fn)mg_bionic_find("tkill");
        tgkill_fn tgkill_ = (tgkill_fn)mg_bionic_find("tgkill");
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        CHECK(gmtime64_ && localtime64_ && ctime64_r_ && asctime64_r_ && mg_bionic_find("ctime64") && mg_bionic_find("asctime64") &&
              mg_bionic_find("timelocal64") && getdtablesize_ && gettid_ && getpid_ && getresuid_ && getresgid_ && tkill_ && tgkill_ && errno_);
        if (gmtime64_ && localtime64_ && ctime64_r_ && asctime64_r_) {
            i64 t = 2208988800ll;                         /* 2040-01-01 00:00:00 UTC, past a 32-bit time_t */
            char buf[32];
            tm_t *tm = gmtime64_(&t);
            CHECK(tm && tm->year == 140 && tm->mon == 0 && tm->mday == 1 && tm->hour == 0 && tm->wday == 0);
            CHECK(tm && asctime64_r_(tm, buf) && !strcmp(buf, "Sun Jan  1 00:00:00 2040\n"));
            CHECK(localtime64_(&t) != NULL && ctime64_r_(&t, buf) == buf && strlen(buf) == 25);
        }
        if (getdtablesize_ && getresuid_ && getresgid_) {
            u32 r = 0, e = 0, s = 0;
            CHECK(getdtablesize_() == 1024);
            CHECK(getresuid_(&r, &e, &s) == 0 && r == 10100 && e == 10100 && s == 10100);
            CHECK(getresgid_(&r, &e, &s) == 0 && r == 10100);
        }
        if (tkill_ && tgkill_ && gettid_ && getpid_ && errno_) {
            /* Signal 0 asks whether the thread is there: this one is, an id no thread has is not (ESRCH). */
            CHECK(tkill_(gettid_(), 0) == 0 && tgkill_(getpid_(), gettid_(), 0) == 0);
            CHECK(tkill_(32700, 0) == -1 && *errno_() == GE_SRCH);
            CHECK(tkill_(gettid_(), 65) == -1 && *errno_() == GE_INVAL);
        }
    }

    say("ftw and nftw: a tree told before and after its directories, from inside them, stopped, removed by the walk; linkat, chroot, killpg");
    {
        typedef int (*nftw_fn)(const char *, int (*)(const char *, const void *, int, t_ftw *), int, int);
        typedef int (*ftw_fn)(const char *, int (*)(const char *, const void *, int), int);
        typedef int (*path_fn)(const char *);
        typedef int (*mkdir_fn)(const char *, int);
        typedef int (*open_fn)(const char *, int, int);
        typedef long (*io_fn)(int, void *, size_t);
        typedef int (*close_fn)(int);
        typedef int (*stat_fn)(const char *, void *);
        typedef char *(*getcwd_fn)(char *, size_t);
        typedef int (*linkat_fn)(int, const char *, int, const char *, int);
        typedef int (*killpg_fn)(int, int);
        typedef int (*getpgid_fn)(int);
        typedef int *(*errno_fn)(void);
        nftw_fn nftw_ = (nftw_fn)mg_bionic_find("nftw");
        ftw_fn ftw_ = (ftw_fn)mg_bionic_find("ftw");
        path_fn chdir_ = (path_fn)mg_bionic_find("chdir"), chroot_ = (path_fn)mg_bionic_find("chroot"), remove_ = (path_fn)mg_bionic_find("remove");
        mkdir_fn mkdir_ = (mkdir_fn)mg_bionic_find("mkdir");
        open_fn open_ = (open_fn)mg_bionic_find("open");
        io_fn write_ = (io_fn)mg_bionic_find("write");
        close_fn close_ = (close_fn)mg_bionic_find("close");
        stat_fn stat_ = (stat_fn)mg_bionic_find("stat");
        getcwd_fn getcwd_ = (getcwd_fn)mg_bionic_find("getcwd");
        linkat_fn linkat_ = (linkat_fn)mg_bionic_find("linkat");
        killpg_fn killpg_ = (killpg_fn)mg_bionic_find("killpg");
        getpgid_fn getpgid_ = (getpgid_fn)mg_bionic_find("getpgid");
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        static const char *const dirs[] = { "/syscall-files/walk", "/syscall-files/walk/sub", "/syscall-files/walk/sub/deep", "/syscall-files/walk/empty" };
        static const char *const files[] = { "/syscall-files/walk/a.txt", "/syscall-files/walk/sub/b.txt", "/syscall-files/walk/sub/deep/c.txt" };
        char home[128], before[128], after[128];
        u8 st[256];
        int i, fd, made = 0;
        mg_fs_mount("/syscall-files", scratch);
        CHECK(nftw_ && ftw_ && mg_bionic_find("nftw64") && mg_bionic_find("ftw64") && chdir_ && chroot_ && remove_ && mkdir_ && open_ && write_ &&
              close_ && stat_ && getcwd_ && linkat_ && killpg_ && getpgid_ && errno_);
        if (nftw_ && ftw_ && chdir_ && chroot_ && remove_ && mkdir_ && open_ && write_ && close_ && stat_ && getcwd_ && linkat_ && killpg_ &&
            getpgid_ && errno_) {
            g_walk.stat = stat_;
            g_walk.getcwd = getcwd_;
            for (i = 0; i < 4; i++) mkdir_(dirs[i], 0700);
            for (i = 0; i < 3; i++) {
                fd = open_(files[i], 01 | 0100 | 01000, 0600);
                if (fd >= 0 && write_(fd, "walked", 6) == 6) made++;
                if (fd >= 0) close_(fd);
            }
            CHECK(made == 3);

            /* A directory before what is in it; each told once, with where its name starts and how deep it is. */
            walk_begin(-1, false, NULL);
            CHECK(nftw_("/syscall-files/walk", walk_told, 8, 0) == 0 && g_walk.count == 7 && !g_walk.bad);
            CHECK(walk_has("/syscall-files/walk D 15 0") == 0 && walk_has("/syscall-files/walk/a.txt F 20 1") > 0);
            CHECK(walk_has("/syscall-files/walk/empty D 20 1") > 0);
            CHECK(walk_has("/syscall-files/walk/sub D 20 1") > 0 && walk_has("/syscall-files/walk/sub/b.txt F 24 2") > walk_has("/syscall-files/walk/sub D 20 1"));
            CHECK(walk_has("/syscall-files/walk/sub/deep D 24 2") > walk_has("/syscall-files/walk/sub D 20 1"));
            CHECK(walk_has("/syscall-files/walk/sub/deep/c.txt F 29 3") > walk_has("/syscall-files/walk/sub/deep D 24 2"));
            /* A path that ends in a slash: the names follow it, its own name is the nothing after it. */
            walk_begin(-1, false, NULL);
            CHECK(nftw_("/syscall-files/walk/sub/", walk_told, 8, 0) == 0 && g_walk.count == 4 && !g_walk.bad);
            CHECK(walk_has("/syscall-files/walk/sub/ D 24 0") == 0 && walk_has("/syscall-files/walk/sub/b.txt F 24 1") > 0 &&
                  walk_has("/syscall-files/walk/sub/deep/c.txt F 29 2") > 0);
            /* What the function answers ends the walk and is its result. */
            walk_begin(2, false, NULL);
            CHECK(nftw_("/syscall-files/walk", walk_told, 8, 0) == 77 && g_walk.count == 3);
            /* ftw: the same walk, its function told no more than the path, the stat and what it is. */
            walk_begin(-1, false, NULL);
            CHECK(ftw_("/syscall-files/walk", walk_told3, 8) == 0 && g_walk.count == 7 && !g_walk.bad);
            CHECK(walk_has("/syscall-files/walk D -1 -1") == 0 && walk_has("/syscall-files/walk/sub/deep/c.txt F -1 -1") > 0);
            /* A file is walked as itself; no descriptors to walk with, or nothing at the path, and nothing is told. */
            walk_begin(-1, false, NULL);
            CHECK(nftw_("/syscall-files/walk/a.txt", walk_told, 8, 0) == 0 && g_walk.count == 1 && walk_has("/syscall-files/walk/a.txt F 20 0") == 0);
            walk_begin(-1, false, NULL);
            CHECK(nftw_("/syscall-files/walk", walk_told, 0, 0) == -1 && *errno_() == GE_INVAL && g_walk.count == 0);
            CHECK(nftw_("/syscall-files/walk/none", walk_told, 8, 0) == -1 && *errno_() == GE_NOENT && g_walk.count == 0);
            CHECK(ftw_("/syscall-files/walk/none", walk_told3, 8) == -1 && *errno_() == GE_NOENT && g_walk.count == 0);
            /* FTW_CHDIR (8): each file told from inside its directory, the directory the walk began in the one it ends in. */
            CHECK(getcwd_(home, sizeof(home)) && chdir_("/syscall-files") == 0 && getcwd_(before, sizeof(before)) != NULL);
            walk_begin(-1, true, NULL);
            CHECK(nftw_("/syscall-files/walk", walk_told, 8, 8) == 0 && g_walk.count == 7 && !g_walk.bad);
            CHECK(getcwd_(after, sizeof(after)) && !strcmp(before, after) && !strcmp(after, "/syscall-files"));
            walk_begin(4, true, NULL);
            CHECK(nftw_("/syscall-files/walk", walk_told, 8, 8) == 77 && getcwd_(after, sizeof(after)) && !strcmp(before, after));
            /* FTW_DEPTH (4): a directory after what is in it, which is how a tree is removed -- by the function, as it goes. */
            walk_begin(-1, true, remove_);
            CHECK(nftw_("/syscall-files/walk", walk_told, 8, 4 | 8 | 1) == 0 && g_walk.count == 7 && !g_walk.bad);
            CHECK(walk_has("/syscall-files/walk P 15 0") == 6 && walk_has("/syscall-files/walk/empty P 20 1") >= 0);
            CHECK(walk_has("/syscall-files/walk/sub/deep P 24 2") > walk_has("/syscall-files/walk/sub/deep/c.txt F 29 3") &&
                  walk_has("/syscall-files/walk/sub/deep/c.txt F 29 3") >= 0);
            CHECK(walk_has("/syscall-files/walk/sub P 20 1") > walk_has("/syscall-files/walk/sub/deep P 24 2") &&
                  walk_has("/syscall-files/walk/sub P 20 1") > walk_has("/syscall-files/walk/sub/b.txt F 24 2"));
            CHECK(chdir_("/syscall-files/walk") == -1 && *errno_() == GE_NOENT && getcwd_(after, sizeof(after)) && !strcmp(before, after));
            CHECK(chdir_(home) == 0);

            /* No second name for a file, no other root, and one process group: the process's own. */
            CHECK(linkat_(-100, "/syscall-files/plain.txt", -100, "/syscall-files/second.txt", 0) == -1 && *errno_() == GE_PERM);
            CHECK(stat_("/syscall-files/second.txt", st) == -1);
            CHECK(chroot_("/syscall-files") == -1 && *errno_() == GE_PERM);
            CHECK(chroot_("/syscall-files/nowhere") == -1 && *errno_() == GE_NOENT);
            CHECK(chroot_("/syscall-files/plain.txt") == -1 && *errno_() == GE_NOTDIR);
            CHECK(killpg_(0, 0) == 0 && killpg_(getpgid_(0), 0) == 0);
            CHECK(killpg_(getpgid_(0) + 1, 0) == -1 && *errno_() == GE_SRCH);
            CHECK(killpg_(-1, 0) == -1 && *errno_() == GE_INVAL);
        }
    }

    say("mkdirat, openat, renameat, fchownat, symlinkat, fstatat, unlinkat relative to a directory's descriptor, as remove_all calls them");
    {
        /* (libc++'s std::filesystem::remove_all removes each entry by name relative to its directory's descriptor: Messenger's
           start ended in "in remove_all: No such file or directory" while unlinkat took the name relative to the current
           directory, issue #3.) */
        typedef int (*mkdir_fn)(const char *, int);
        typedef int (*open_fn)(const char *, int, int);
        typedef int (*openat_fn)(int, const char *, int, int);
        typedef int (*at_fn)(int, const char *, int);
        typedef int (*renameat_fn)(int, const char *, int, const char *);
        typedef int (*symlinkat_fn)(const char *, int, const char *);
        typedef int (*fchownat_fn)(int, const char *, int, int, int);
        typedef int (*fstatat_fn)(int, const char *, void *, int);
        typedef int (*stat_fn)(const char *, void *);
        typedef int (*close_fn)(int);
        typedef int *(*errno_fn)(void);
        mkdir_fn mkdir_ = (mkdir_fn)mg_bionic_find("mkdir");
        open_fn open_ = (open_fn)mg_bionic_find("open");
        openat_fn openat_ = (openat_fn)mg_bionic_find("openat");
        at_fn mkdirat_ = (at_fn)mg_bionic_find("mkdirat"), unlinkat_ = (at_fn)mg_bionic_find("unlinkat");
        renameat_fn renameat_ = (renameat_fn)mg_bionic_find("renameat");
        symlinkat_fn symlinkat_ = (symlinkat_fn)mg_bionic_find("symlinkat");
        fchownat_fn fchownat_ = (fchownat_fn)mg_bionic_find("fchownat");
        fstatat_fn fstatat_ = (fstatat_fn)mg_bionic_find("fstatat64");
        stat_fn stat_ = (stat_fn)mg_bionic_find("stat");
        close_fn close_ = (close_fn)mg_bionic_find("close");
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        u8 st[256];
        int dfd, fd;
        mg_fs_mount("/syscall-files", scratch);
        CHECK(mkdir_ && open_ && openat_ && mkdirat_ && unlinkat_ && renameat_ && symlinkat_ && fchownat_ && fstatat_ && stat_ && close_ &&
              errno_ && mg_bionic_find("scandirat"));
        if (mkdir_ && open_ && openat_ && mkdirat_ && unlinkat_ && renameat_ && symlinkat_ && fchownat_ && fstatat_ && stat_ && close_ && errno_) {
            mkdir_("/syscall-files/at", 0700);
            dfd = open_("/syscall-files/at", 0, 0);
            CHECK(dfd >= 0);
            CHECK(mkdirat_(dfd, "sub", 0700) == 0 && stat_("/syscall-files/at/sub", st) == 0);
            fd = openat_(dfd, "f.txt", 01 | 0100, 0600);
            CHECK(fd >= 0);
            if (fd >= 0) close_(fd);
            CHECK(renameat_(dfd, "f.txt", dfd, "sub/g.txt") == 0 && stat_("/syscall-files/at/sub/g.txt", st) == 0 &&
                  stat_("/syscall-files/at/f.txt", st) == -1);
            CHECK(fchownat_(dfd, "sub/g.txt", 10100, 10100, 0) == 0);
            CHECK(fchownat_(dfd, "none", 10100, 10100, 0) == -1 && *errno_() == GE_NOENT);
            CHECK(fstatat_(dfd, "", st, 0x1000) == 0);                                  /* AT_EMPTY_PATH: the directory itself */
            CHECK(symlinkat_("g.txt", dfd, "sub/link") == -1 && *errno_() == GE_PERM);
            CHECK(symlinkat_("g.txt", 999, "link") == -1 && *errno_() == GE_BADF);
            CHECK(unlinkat_(dfd, "sub/g.txt", 1) == -1 && *errno_() == GE_INVAL);       /* no flag but AT_REMOVEDIR */
            CHECK(unlinkat_(dfd, "sub/g.txt", 0) == 0 && stat_("/syscall-files/at/sub/g.txt", st) == -1);
            CHECK(unlinkat_(dfd, "sub", 0x200) == 0 && stat_("/syscall-files/at/sub", st) == -1);
            CHECK(unlinkat_(999, "sub", 0) == -1 && *errno_() == GE_BADF);
            if (dfd >= 0) close_(dfd);
            CHECK(unlinkat_(-100, "/syscall-files/at", 0x200) == 0);
        }
    }

    say("strptime: an HTTP date, the composite and the twelve-hour conversions, what follows from a date; __pwrite_chk, f*xattr, tmpnam");
    {
        typedef struct { int sec, min, hour, mday, mon, year, wday, yday, isdst; glong gmtoff; const char *zone; } t_tm;
        typedef char *(*strptime_fn)(const char *, const char *, t_tm *);
        typedef gtime (*timegm_fn)(t_tm *);
        typedef gssize (*pwrite_chk_fn)(int, const void *, size_t, goff, size_t);
        typedef gssize (*pread_fn)(int, void *, size_t, goff);
        typedef int (*open_fn)(const char *, int, int);
        typedef int (*close_fn)(int);
        typedef gssize (*fsetx_fn)(int, const char *, const void *, size_t, int);
        typedef gssize (*fgetx_fn)(int, const char *, void *, size_t);
        typedef int (*fremovex_fn)(int, const char *);
        typedef char *(*tmpnam_fn)(char *);
        typedef int *(*errno_fn)(void);
        strptime_fn strptime_ = (strptime_fn)mg_bionic_find("strptime");
        timegm_fn timegm_ = (timegm_fn)mg_bionic_find("timegm");
        pwrite_chk_fn pwrite_chk_ = (pwrite_chk_fn)mg_bionic_find("__pwrite_chk");
        pread_fn pread_ = (pread_fn)mg_bionic_find("pread");
        open_fn open_ = (open_fn)mg_bionic_find("open");
        close_fn close_ = (close_fn)mg_bionic_find("close");
        fsetx_fn fsetx_ = (fsetx_fn)mg_bionic_find("fsetxattr");
        fgetx_fn fgetx_ = (fgetx_fn)mg_bionic_find("fgetxattr");
        fremovex_fn fremovex_ = (fremovex_fn)mg_bionic_find("fremovexattr");
        tmpnam_fn tmpnam_ = (tmpnam_fn)mg_bionic_find("tmpnam");
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        t_tm tm;
        const char *end;
        char buf[16], first[64], own[64];
        int fd;
        CHECK(strptime_ && mg_bionic_find("strptime_l") && timegm_ && pwrite_chk_ && pread_ && open_ && close_ && fsetx_ && fgetx_ && fremovex_ &&
              mg_bionic_find("flistxattr") && tmpnam_ && errno_);
        if (strptime_ && timegm_) {
            /* The Date header of an HTTP answer (RFC 1123), as Google Drive reads it: the whole text, and the day of the
               week and of the year worked out from the date. */
            memset(&tm, 0, sizeof(tm));
            tm.wday = 9;
            end = strptime_("Tue, 17 Nov 2026 08:06:45 GMT", "%a, %d %b %Y %H:%M:%S GMT", &tm);
            CHECK(end && !*end && tm.year == 126 && tm.mon == 10 && tm.mday == 17 && tm.hour == 8 && tm.min == 6 && tm.sec == 45);
            CHECK(tm.wday == 2 && tm.yday == 320 && timegm_(&tm) == (gtime)1794902805);
            /* An offset from UTC, with and without a colon, and Z; the zone's name. */
            memset(&tm, 0, sizeof(tm));
            end = strptime_("2026-11-17T08:06:45+0300", "%Y-%m-%dT%H:%M:%S%z", &tm);
            CHECK(end && !*end && tm.gmtoff == 10800 && tm.year == 126 && tm.mon == 10 && tm.mday == 17);
            end = strptime_("-05:30|", "%z", &tm);
            CHECK(end && *end == '|' && tm.gmtoff == -19800);
            tm.gmtoff = 7;
            end = strptime_("12:00 Z 13:01 UTC", "%H:%M %z %H:%M %Z", &tm);
            CHECK(end && !*end && tm.gmtoff == 0 && tm.hour == 13 && tm.min == 1 && tm.zone && !strcmp(tm.zone, "UTC"));
            CHECK(strptime_("+3", "%z", &tm) == NULL && strptime_("+0560", "%z", &tm) == NULL);
            /* The composite conversions; a leap second; the names whole and in lower case; spaces of the format for any of the text's. */
            memset(&tm, 0, sizeof(tm));
            end = strptime_("1999-12-31 23:59:60", "%F %T", &tm);
            CHECK(end && !*end && tm.year == 99 && tm.mon == 11 && tm.mday == 31 && tm.hour == 23 && tm.min == 59 && tm.sec == 60 && tm.wday == 5 &&
                  tm.yday == 364);
            memset(&tm, 0, sizeof(tm));
            end = strptime_("friday   december 31 23:59 1999x", "%A %B %d %R %Y", &tm);
            CHECK(end && *end == 'x' && tm.year == 99 && tm.mon == 11 && tm.mday == 31 && tm.hour == 23 && tm.min == 59 && tm.wday == 5);
            memset(&tm, 0, sizeof(tm));
            end = strptime_("Thu Feb 29 01:02:03 2024", "%c", &tm);
            CHECK(end && !*end && tm.year == 124 && tm.mon == 1 && tm.mday == 29 && tm.hour == 1 && tm.min == 2 && tm.sec == 3 && tm.wday == 4 && tm.yday == 59);
            memset(&tm, 0, sizeof(tm));
            end = strptime_("11/17/26", "%D", &tm);
            CHECK(end && !*end && tm.year == 126 && tm.mon == 10 && tm.mday == 17 && tm.wday == 2);
            /* Two digits of a year alone and with their century; the year's day gives the month and its day. */
            memset(&tm, 0, sizeof(tm));
            CHECK(strptime_("01/02/69", "%d/%m/%y", &tm) && tm.year == 69 && tm.mon == 1 && tm.mday == 1 && tm.wday == 6 && tm.yday == 31);
            CHECK(strptime_("01/02/68", "%d/%m/%y", &tm) && tm.year == 168 && tm.wday == 3);
            memset(&tm, 0, sizeof(tm));
            CHECK(strptime_("2026", "%C%y", &tm) && tm.year == 126);
            memset(&tm, 0, sizeof(tm));
            end = strptime_("2024 060", "%Y %j", &tm);
            CHECK(end && !*end && tm.year == 124 && tm.yday == 59 && tm.mon == 1 && tm.mday == 29 && tm.wday == 4);
            /* The twelve-hour clock, its half before or after the hour. */
            memset(&tm, 0, sizeof(tm));
            CHECK(strptime_("12:05 am", "%I:%M %p", &tm) && tm.hour == 0 && tm.min == 5);
            CHECK(strptime_("12:05 PM", "%I:%M %p", &tm) && tm.hour == 12);
            CHECK(strptime_("PM 7:30", "%p %I:%M", &tm) && tm.hour == 19 && tm.min == 30);
            CHECK(strptime_("07:30:15 AM", "%r", &tm) && tm.hour == 7 && tm.sec == 15);
            /* A day of one digit after spaces, a literal '%', and where the text stops being read. */
            memset(&tm, 0, sizeof(tm));
            end = strptime_("sep  5 %rest", "%b %e%n%%", &tm);
            CHECK(end && !strcmp(end, "rest") && tm.mon == 8 && tm.mday == 5);
            /* What does not match is NULL: a number out of its limits, no such name, another separator, a conversion unknown, a format ending in '%'. */
            CHECK(strptime_("32", "%d", &tm) == NULL && strptime_("Xyz", "%a", &tm) == NULL && strptime_("2026/11", "%Y-%m", &tm) == NULL);
            CHECK(strptime_("5", "%Q", &tm) == NULL && strptime_("5", "%d%", &tm) == NULL && strptime_("", "%d", &tm) == NULL);
        }
        mg_fs_mount("/syscall-files", scratch);
        if (pwrite_chk_ && pread_ && open_ && close_ && fsetx_ && fgetx_ && fremovex_ && errno_) {
            fd = open_("/syscall-files/chk.bin", 2 | 0100 | 01000, 0600);
            CHECK(fd >= 0 && pwrite_chk_(fd, "abcdef", 6, 0, 6) == 6 && pwrite_chk_(fd, "XY", 2, 2, 2) == 2);
            memset(buf, 0, sizeof(buf));
            CHECK(pread_(fd, buf, 6, 0) == 6 && !memcmp(buf, "abXYef", 6));
            /* No extended attributes on these files, by a descriptor as by a path. */
            *errno_() = 0;
            CHECK(fsetx_(fd, "user.megler", "x", 1, 0) == -1 && *errno_() == GE_OPNOTSUPP);
            *errno_() = 0;
            CHECK(fgetx_(fd, "user.megler", buf, sizeof(buf)) == -1 && *errno_() == GE_OPNOTSUPP);
            *errno_() = 0;
            CHECK(fremovex_(fd, "user.megler") == -1 && *errno_() == GE_OPNOTSUPP);
            if (fd >= 0) close_(fd);
        }
        if (tmpnam_) {
            /* A name no file has under the temporary directory: in the function's own buffer, then in the caller's, another one. */
            char *name = tmpnam_(NULL);
            CHECK(name && !strncmp(name, "/data/local/tmp/tmp.", 20) && strlen(name) == 30);
            snprintf(first, sizeof(first), "%s", name ? name : "");
            CHECK(tmpnam_(own) == own && !strncmp(own, "/data/local/tmp/tmp.", 20) && strcmp(own, first) != 0);
        }
    }
}

/*
 * libm's rounding to a whole number, which the core works out on the bits (bionic/mg_libm.c), against the host's libm,
 * whose results IEEE 754 decides (to nearest, the default mode): every exponent of a float and of a double, with the
 * fractions a rounding decides at -- just under, at and just over a half, the largest, an odd and an even whole part --
 * both signs, zeros, denormals, infinities and NaNs, and random bits. The integer ones where the result has room.
 */
static u32 g_round_seed = 12345;
static u32 round_rand(void)
{
    g_round_seed = g_round_seed * 1664525u + 1013904223u;
    return g_round_seed;
}

static int rounding_floats(u32 *out)
{
    int n = 0, e, s, j;
    for (e = 0; e < 256; e++) {
        u32 picks[16];
        int np = 0, k = 150 - e;
        picks[np++] = 0;
        picks[np++] = 1;
        picks[np++] = 0x7FFFFF;
        picks[np++] = 0x400000;
        picks[np++] = 0x3FFFFF;
        picks[np++] = 0x400001;
        if (k >= 1 && k <= 23) {
            /* (k bits of fraction below the units: the half is bit k - 1; the unit's bit k is the last of the whole part.) */
            u32 half = 1u << (k - 1);
            picks[np++] = half;
            picks[np++] = half - 1;
            picks[np++] = half + 1;
            picks[np++] = (half << 1) | half;
            picks[np++] = (half << 1) | (half - 1);
            picks[np++] = (half << 1) - 1;
        }
        picks[np++] = round_rand();
        picks[np++] = round_rand();
        for (s = 0; s < 2; s++)
            for (j = 0; j < np; j++) out[n++] = ((u32)s << 31) | ((u32)e << 23) | (picks[j] & 0x7FFFFFu);
    }
    for (j = 0; j < 1000; j++) out[n++] = round_rand();
    return n;
}

static int rounding_doubles(u64 *out)
{
    int n = 0, e, s, j;
    for (e = 0; e < 2048; e++) {
        u64 picks[16];
        int np = 0, k = 1075 - e;
        picks[np++] = 0;
        picks[np++] = 1;
        picks[np++] = 0xFFFFFFFFFFFFFull;
        picks[np++] = 0x8000000000000ull;
        picks[np++] = 0x7FFFFFFFFFFFFull;
        picks[np++] = 0x8000000000001ull;
        if (k >= 1 && k <= 52) {
            u64 half = 1ull << (k - 1);
            picks[np++] = half;
            picks[np++] = half - 1;
            picks[np++] = half + 1;
            picks[np++] = (half << 1) | half;
            picks[np++] = (half << 1) | (half - 1);
            picks[np++] = (half << 1) - 1;
        }
        picks[np++] = ((u64)round_rand() << 32) | round_rand();
        for (s = 0; s < 2; s++)
            for (j = 0; j < np; j++) out[n++] = ((u64)s << 63) | ((u64)e << 52) | (picks[j] & 0xFFFFFFFFFFFFFull);
    }
    for (j = 0; j < 1000; j++) out[n++] = ((u64)round_rand() << 32) | round_rand();
    return n;
}

#if defined(__APPLE__)
/*
 * iOS 6's libm as the reference, but where it is wrong (an iPad 2 with iOS 6.1.3, FPSCR's FZ off): its floor and ceil make
 * a denormal number zero first (floorf of the smallest negative one -0, not -1), and its rint and nearbyint lose the sign
 * of a negative number that rounds to zero (rintf(-0.3) +0). The answers C asks for, where it is.
 */
static float ios_floorf(float x) { return x != 0 && fabsf(x) < FLT_MIN ? (x < 0 ? -1.0f : 0.0f) : floorf(x); }
static float ios_ceilf(float x) { return x != 0 && fabsf(x) < FLT_MIN ? (x > 0 ? 1.0f : -0.0f) : ceilf(x); }
static float ios_rintf(float x) { float r = rintf(x); return r == 0 ? copysignf(0.0f, x) : r; }
static float ios_nearbyintf(float x) { float r = nearbyintf(x); return r == 0 ? copysignf(0.0f, x) : r; }
static double ios_floor(double x) { return x != 0 && fabs(x) < DBL_MIN ? (x < 0 ? -1.0 : 0.0) : floor(x); }
static double ios_ceil(double x) { return x != 0 && fabs(x) < DBL_MIN ? (x > 0 ? 1.0 : -0.0) : ceil(x); }
static double ios_rint(double x) { double r = rint(x); return r == 0 ? copysign(0.0, x) : r; }
static double ios_nearbyint(double x) { double r = nearbyint(x); return r == 0 ? copysign(0.0, x) : r; }
#endif

static void test_libm_rounding(void)
{
    typedef gfloat (*ff_fn)(gfloat);
    typedef gdouble (*dd_fn)(gdouble);
    typedef glong (*lf_fn)(gfloat);
    typedef glong (*ld_fn)(gdouble);
    typedef i64 (*llf_fn)(gfloat);
    typedef i64 (*lld_fn)(gdouble);
    static const char *const fnames[] = { "floorf", "ceilf", "truncf", "roundf", "rintf", "nearbyintf" };
    static const char *const dnames[] = { "floor", "ceil", "trunc", "round", "rint", "nearbyint" };
#if defined(__APPLE__)
    float (*const fref[])(float) = { ios_floorf, ios_ceilf, truncf, roundf, ios_rintf, ios_nearbyintf };
    double (*const dref[])(double) = { ios_floor, ios_ceil, trunc, round, ios_rint, ios_nearbyint };
#else
    float (*const fref[])(float) = { floorf, ceilf, truncf, roundf, rintf, nearbyintf };
    double (*const dref[])(double) = { floor, ceil, trunc, round, rint, nearbyint };
#endif
    u32 *fv = (u32 *)mg_alloc(sizeof(u32) * 20000);
    u64 *dv = (u64 *)mg_alloc(sizeof(u64) * 70000);
    int nf = rounding_floats(fv), nd = rounding_doubles(dv), i, f;
    say("libm's rounding on the bits: %d floats and %d doubles, against the host's", nf, nd);
    for (f = 0; f < 6; f++) {
        ff_fn fn = (ff_fn)mg_bionic_find(fnames[f]);
        dd_fn dn = (dd_fn)mg_bionic_find(dnames[f]);
        int bad = 0;
        CHECK(fn && dn);
        if (!fn || !dn) continue;
        for (i = 0; i < nf; i++) {
            float want = fref[f](mg_f(fv[i])), got = mg_gf(fn(mg_gfb(mg_f(fv[i]))));
            if (isnan(want) ? !isnan(got) : mg_fb(got) != mg_fb(want)) {
                if (!bad++) say("  %s(%08x) = %08x, the host's %08x", fnames[f], (unsigned)fv[i], (unsigned)mg_fb(got), (unsigned)mg_fb(want));
            }
        }
        CHECK_INT(bad, 0);
        bad = 0;
        for (i = 0; i < nd; i++) {
            double want = dref[f](mg_d(dv[i])), got = mg_gd(dn(mg_gdb(mg_d(dv[i]))));
            if (isnan(want) ? !isnan(got) : mg_db(got) != mg_db(want)) {
                if (!bad++)
                    say("  %s(%08x%08x) = %08x%08x, the host's %08x%08x", dnames[f], (unsigned)(dv[i] >> 32), (unsigned)dv[i],
                        (unsigned)(mg_db(got) >> 32), (unsigned)mg_db(got), (unsigned)(mg_db(want) >> 32), (unsigned)mg_db(want));
            }
        }
        CHECK_INT(bad, 0);
    }
    {
        lf_fn lroundf_ = (lf_fn)mg_bionic_find("lroundf"), lrintf_ = (lf_fn)mg_bionic_find("lrintf");
        ld_fn lround_ = (ld_fn)mg_bionic_find("lround"), lrint_ = (ld_fn)mg_bionic_find("lrint");
        llf_fn llroundf_ = (llf_fn)mg_bionic_find("llroundf"), llrintf_ = (llf_fn)mg_bionic_find("llrintf");
        lld_fn llround_ = (lld_fn)mg_bionic_find("llround"), llrint_ = (lld_fn)mg_bionic_find("llrint");
        int bad = 0;
        CHECK(lroundf_ && lrintf_ && lround_ && lrint_ && llroundf_ && llrintf_ && llround_ && llrint_);
        if (lroundf_ && lrintf_ && lround_ && lrint_ && llroundf_ && llrintf_ && llround_ && llrint_) {
            /* (In the range of a 32-bit long, which every guest's long holds, and of a 64-bit one; out of it, C's conversion.) */
            for (i = 0; i < nf; i++) {
                float x = mg_f(fv[i]);
                gfloat g = mg_gfb(x);
                if (!(fabsf(x) < 2147483520.0f)) continue;
                if (lroundf_(g) != (glong)lroundf(x) || lrintf_(g) != (glong)lrintf(x) || llroundf_(g) != (i64)llroundf(x) || llrintf_(g) != (i64)llrintf(x)) {
                    if (!bad++)
                        say("  lroundf, lrintf, llroundf, llrintf(%08x) = %ld %ld %lld %lld, the host's %ld %ld %lld %lld", (unsigned)fv[i], (long)lroundf_(g),
                            (long)lrintf_(g), (long long)llroundf_(g), (long long)llrintf_(g), (long)lroundf(x), (long)lrintf(x), (long long)llroundf(x),
                            (long long)llrintf(x));
                }
            }
            for (i = 0; i < nd; i++) {
                double x = mg_d(dv[i]);
                gdouble g = mg_gdb(x);
                if (!(fabs(x) < 2147483647.0)) continue;
                if (lround_(g) != (glong)lround(x) || lrint_(g) != (glong)lrint(x) || llround_(g) != (i64)llround(x) || llrint_(g) != (i64)llrint(x)) {
                    if (!bad++)
                        say("  lround, lrint, llround, llrint(%08x%08x) = %ld %ld %lld %lld, the host's %ld %ld %lld %lld", (unsigned)(dv[i] >> 32), (unsigned)dv[i],
                            (long)lround_(g), (long)lrint_(g), (long long)llround_(g), (long long)llrint_(g), (long)lround(x), (long)lrint(x),
                            (long long)llround(x), (long long)llrint(x));
                }
            }
            for (i = 0; i < nf; i++) {
                float x = mg_f(fv[i]);
                if (!(fabsf(x) < 9.2e18f)) continue;
                if (llroundf_(mg_gfb(x)) != (i64)llroundf(x) || llrintf_(mg_gfb(x)) != (i64)llrintf(x)) {
                    if (!bad++) say("  llroundf, llrintf(%08x) wrong", (unsigned)fv[i]);
                }
            }
            for (i = 0; i < nd; i++) {
                double x = mg_d(dv[i]);
                if (!(fabs(x) < 9.2e18)) continue;
                if (llround_(mg_gdb(x)) != (i64)llround(x) || llrint_(mg_gdb(x)) != (i64)llrint(x)) {
                    if (!bad++) say("  llround, llrint(%08x%08x) wrong", (unsigned)(dv[i] >> 32), (unsigned)dv[i]);
                }
            }
            CHECK_INT(bad, 0);
            /* A few by name: halves, the sign of a zero, a whole number of 2^23 and more. */
            CHECK_INT(lroundf_(mg_gfb(-2.5f)), -3);
            CHECK_INT(lrintf_(mg_gfb(-2.5f)), -2);
            CHECK_INT(lrintf_(mg_gfb(3.5f)), 4);
            CHECK_INT(lroundf_(mg_gfb(0.49999997f)), 0);
            CHECK_INT(lroundf_(mg_gfb(8388609.0f)), 8388609);
            CHECK_INT(lroundf_(mg_gfb(-1073741824.0f)), -1073741824);
            CHECK(llroundf_(mg_gfb(1099511627776.0f)) == 1099511627776ll);
            CHECK(llround_(mg_gdb(-4503599627370497.0)) == -4503599627370497ll);
            CHECK_INT(lround_(mg_gdb(-2147483648.0)), (glong)-2147483647 - 1);
        }
        {
            ff_fn roundf_ = (ff_fn)mg_bionic_find("roundf"), ceilf_ = (ff_fn)mg_bionic_find("ceilf"), floorf_ = (ff_fn)mg_bionic_find("floorf");
            if (roundf_ && ceilf_ && floorf_) {
                CHECK(mg_fb(mg_gf(roundf_(mg_gfb(-0.25f)))) == 0x80000000u);
                CHECK(mg_fb(mg_gf(ceilf_(mg_gfb(-0.5f)))) == 0x80000000u);
                CHECK(mg_gf(floorf_(mg_gfb(-0.5f))) == -1.0f);
                CHECK(mg_gf(roundf_(mg_gfb(-0.5f))) == -1.0f);
                CHECK(isnan(mg_gf(roundf_(mg_gfb(mg_f(0x7FA00000u))))) && (mg_fb(mg_gf(roundf_(mg_gfb(mg_f(0x7FA00000u))))) & 0x00400000u));
            }
        }
    }
    free(fv);
    free(dv);
}

/*
 * Anonymous memory given back with madvise (MADV_DONTNEED, bionic/mg_libc_mem.c) is the system's again -- decommitted, where
 * the host says what is -- and still the app's: a page of it touched is zero, read or written; one the system itself writes
 * into (a file read into it) is read into; made no-access and given access again it is zero; what was not given back keeps
 * what it had; an address off a page is refused, as Linux refuses it.
 */
static void test_mmap_madvise(const char *scratch)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int (*madvise_fn)(void *, size_t, int);
    typedef gssize (*read_fn)(int, void *, size_t);
    typedef int (*close_fn)(int);
    enum { NONE = 0, RW = 3, PRIVATE = 0x02, ANONYMOUS = 0x20, DONTNEED = 4, MB = 1 << 20, FILE_BYTES = 8000 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    madvise_fn madvise_ = (madvise_fn)mg_bionic_find("madvise");
    read_fn read_ = (read_fn)mg_bionic_find("read");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    char *path = mg_sprintf("%s/madvised.bin", scratch);
    u8 *data = (u8 *)mg_alloc(FILE_BYTES), *p;
    mg_file *f;
    int err = 0, fd, i;
    bool same = true;
    i64 before, after;
    u64 anon0 = 0, anon1 = 0, anon2 = 0, anon3 = 0;
    say("mmap: anonymous memory given back with madvise is the system's again, and zero when touched");
    CHECK(mmap_ && munmap_ && mprotect_ && madvise_ && read_ && close_);
    if (!mmap_ || !munmap_ || !mprotect_ || !madvise_ || !read_ || !close_) goto done;
    mg_mmap_usage(&anon0, NULL);
    p = (u8 *)mmap_(NULL, 4 * MB, RW, PRIVATE | ANONYMOUS, -1, 0);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) goto done;
    memset(p, 0x5A, 4 * MB);
    mg_mmap_usage(&anon1, NULL);
    before = mg_mem_committed(p, 4 * MB);
    CHECK(madvise_(p + MB, 2 * MB, DONTNEED) == 0);
    after = mg_mem_committed(p, 4 * MB);
    CHECK(before == -1 || (before == 4 * MB && after == 2 * MB));
    /* What the frames line says of the app's mappings (mg_mmap_usage): the 4 MB mapped, less the 2 MB given back. */
    mg_mmap_usage(&anon2, NULL);
    CHECK(anon1 - anon0 == 4 * MB && anon1 - anon2 == 2 * MB);
    say("  4 MB written, 2 MB of it given back: %lld bytes committed before, %lld after (-1: the host does not say)", (long long)before,
        (long long)after);
    CHECK(p[0] == 0x5A && p[MB - 1] == 0x5A && p[3 * MB] == 0x5A && p[4 * MB - 1] == 0x5A);
    /* Read, then written: the page and those given back of its 64 KB are committed again, zero. */
    CHECK(p[MB] == 0 && p[MB + 4095] == 0);
    p[MB + 20 * 4096 + 7] = 1;
    CHECK(p[MB + 20 * 4096 + 7] == 1 && p[MB + 20 * 4096 + 8] == 0);
    after = mg_mem_committed(p, 4 * MB);
    CHECK(after == -1 || (after > 2 * MB && after < 3 * MB));
    /* The system writes into a page given back: a file read into it, past a page's start. */
    for (i = 0; i < FILE_BYTES; i++) data[i] = (u8)(i * 13 + 1);
    f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, data, FILE_BYTES, &err) == FILE_BYTES);
    if (f) mg_file_close(f);
    fd = mg_fd_open_host(path, MG_O_READ);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(read_(fd, p + 2 * MB + 100, FILE_BYTES) == FILE_BYTES);
        for (i = 0; i < FILE_BYTES; i++)
            if (p[2 * MB + 100 + i] != data[i]) same = false;
        CHECK(same && p[2 * MB + 99] == 0 && p[2 * MB + 100 + FILE_BYTES] == 0);
        close_(fd);
    }
    say("  a file read by the system into a page given back: %s", same ? "its bytes" : "NOT its bytes");
    /* Given back, made no-access, given access again: zero, committed by mprotect. */
    memset(p, 0x6B, MB);
    CHECK(madvise_(p, MB, DONTNEED) == 0 && mprotect_(p, MB, NONE) == 0 && mprotect_(p, MB, RW) == 0);
    CHECK(p[0] == 0 && p[MB - 1] == 0);
    CHECK(madvise_(p + 100, 4096, DONTNEED) == -1);
    /*
     * A page the app has and did not make no-access, decommitted with nothing marking it given back (the way one of the
     * layer's decommits once left a page of PartitionAlloc's on the phone): touched, it is committed again, zero, and the
     * log says so -- not a fault that ends the app.
     */
    p[3 * MB + 8192] = 0x77;
    CHECK(mg_mem_decommit(p + 3 * MB + 8192, MG_PAGE));
    CHECK(p[3 * MB + 8192] == 0);
    p[3 * MB + 8192] = 0x78;
    CHECK(p[3 * MB + 8192] == 0x78 && p[3 * MB] == 0x5A);
    CHECK(munmap_(p, 4 * MB) == 0);
    mg_mmap_usage(&anon3, NULL);
    CHECK(anon3 == anon0);
#if MG_GUEST_LP64
    /*
     * A mapping of 4 GB or more, with no access, as Chromium's PartitionAlloc reserves its 16 GB pools on a 64-bit
     * processor: a page given access far into it is written, given back, and written again -- committed again, zero.
     * Its size was once taken as its lower 32 bits (MG_ALIGN_UP), 0, and the page given back was none of the app's.
     */
    {
        size_t pool = (size_t)16 << 30, at = ((size_t)8 << 30) + 0x358000;
        u8 *q = (u8 *)mmap_(NULL, pool, NONE, PRIVATE | ANONYMOUS, -1, 0);
        CHECK(q && q != (u8 *)(mg_addr)-1);
        if (q && q != (u8 *)(mg_addr)-1) {
            CHECK(mprotect_(q + at, 16384, RW) == 0);
            q[at + 0x800] = 7;
            CHECK(madvise_(q + at, 16384, DONTNEED) == 0);
            q[at + 0x800] = 9;
            CHECK(q[at + 0x800] == 9 && q[at + 0x801] == 0);
            CHECK(munmap_(q, pool) == 0);
        }
        say("  16 GB with no access, a page 8 GB in given access, given back and written again: %s",
            q && q != (u8 *)(mg_addr)-1 ? "done" : "NOT MAPPED");
    }
#endif
done:
    free(data);
    free(path);
}

/*
 * A fault on a page that is there, committed and writable, by the time the handler looks (mg_mmap_fix_fault): another
 * thread repaired it, and the instruction runs again; three times running at one address on a thread, the fourth is the
 * app's own. Faults at that address further apart than 50 ms are each a race of their own: Chrome's renderer met its
 * fourth such race in Speedometer a second apart from the third, and ended (0.1.0.798). Windows' host only, which can say
 * whether a page is committed.
 */
#if MG_HOST_WINDOWS
bool mg_mmap_fix_fault(mg_addr address, bool write, bool exec, mg_addr pc);
static void test_fault_races_apart(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    enum { RW = 3, PRIVATE = 0x02, ANONYMOUS = 0x20 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    u8 *p;
    mg_addr at;
    int i, apart = 0;
    say("mmap: a fault on a page another thread repaired runs again; the fourth running at one address is the app's, faults apart are not");
    CHECK(mmap_ && munmap_);
    if (!mmap_ || !munmap_) return;
    p = (u8 *)mmap_(NULL, 65536, RW, PRIVATE | ANONYMOUS, -1, 0);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (!p || p == (u8 *)(mg_addr)-1) return;
    p[0x1bfc] = 1;
    at = (mg_addr)(p + 0x1bfc);
    CHECK(mg_mmap_fix_fault(at, true, false, 0) && mg_mmap_fix_fault(at, true, false, 0) && mg_mmap_fix_fault(at, true, false, 0));
    CHECK(!mg_mmap_fix_fault(at, true, false, 0));
    for (i = 0; i < 6; i++) {
        mg_sleep_ns(60000000ull);
        if (mg_mmap_fix_fault(at, true, false, 0)) apart++;
    }
    CHECK_INT(apart, 6);
    /* (And at another address the count starts again.) */
    CHECK(mg_mmap_fix_fault(at + 4, true, false, 0));
    CHECK(munmap_(p, 65536) == 0);
}
#endif

static MG_HOSTCB void count_entry(const char *name, bool is_dir, void *user)
{
    (void)is_dir;
    if (strcmp(name, "config.fb")) say("  unexpected entry %s", name);
    (*(int *)user)++;
}

static void write_whole(const char *path, const char *text)
{
    int err = 0;
    mg_file *f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    CHECK(f && mg_file_write(f, text, strlen(text), &err) == (i64)strlen(text));
    if (f) mg_file_close(f);
}

static bool reads_as(mg_file *f, const char *text)
{
    char got[16] = { 0 };
    int err = 0;
    return f && mg_file_pread(f, got, strlen(text), 0, &err) == (i64)strlen(text) && !memcmp(got, text, strlen(text));
}

/* ------------------------------------------------------------------ inotify */

typedef int (*ino_init1_fn)(int);
typedef int (*ino_add_fn)(int, const char *, u32);
typedef int (*ino_rm_fn)(int, int);
typedef int (*ino_open_fn)(const char *, int, int);
typedef long (*ino_io_fn)(int, void *, size_t);
typedef int (*ino_fd_fn)(int);
typedef int (*ino_path_fn)(const char *);
typedef int (*ino_mkdir_fn)(const char *, int);
typedef int (*ino_rename_fn)(const char *, const char *);
typedef int (*ino_poll_fn)(void *, unsigned, int);
typedef int (*ino_ioctl_fn)(int, unsigned, void *);
typedef int *(*ino_errno_fn)(void);

static struct {
    ino_init1_fn init1;
    ino_add_fn add;
    ino_rm_fn rm;
    ino_open_fn open;
    ino_io_fn read, write;
    ino_fd_fn close;
    ino_path_fn unlink;
    ino_mkdir_fn mkdir;
    ino_rename_fn rename;
    ino_errno_fn err;
} INO;

/*
 * The events an inotify has queued, read at once (not waiting), as "wd:mask:name" joined by spaces (the mask in hex, the
 * name left out where there is none), with each move's cookie in `cookies` (0 for the rest): "" when there are none.
 */
static void ino_events(int fd, char *out, size_t cap, u32 *cookies, int ncookies)
{
    u8 buf[1024];
    long n = INO.read(fd, buf, sizeof(buf)), at = 0;
    int k = 0;
    size_t used = 0;
    out[0] = 0;
    while (n > 0 && at + 16 <= n) {
        i32 wd;
        u32 mask, cookie, len;
        memcpy(&wd, buf + at, 4);
        memcpy(&mask, buf + at + 4, 4);
        memcpy(&cookie, buf + at + 8, 4);
        memcpy(&len, buf + at + 12, 4);
        if (cookies && k < ncookies) cookies[k] = cookie;
        k++;
        used += (size_t)snprintf(out + used, cap - used, "%s%d:%x%s%s", used ? " " : "", (int)wd, (unsigned)mask, len ? ":" : "",
                                 len ? (const char *)buf + at + 16 : "");
        if (used >= cap) break;
        at += 16 + (long)len;
    }
}

typedef struct ino_waiter {
    const char *path;
    volatile i32 ready;
    i32 wd, mask, got;
} ino_waiter;

/* Firebase Cloud Messaging's C++ thread, as libmortargame.so has it: inotify_init, a watch on the file the Java side writes
   for IN_CLOSE_WRITE alone, and a read that waits for the event. */
static MG_HOSTCB void ino_wait_thread(void *arg)
{
    ino_waiter *w = (ino_waiter *)arg;
    u8 buf[0x110];
    int fd = INO.init1(0), wd = fd >= 0 ? INO.add(fd, w->path, 0x8 /* IN_CLOSE_WRITE */) : -1;
    long n;
    mg_atomic_xchg(&w->ready, 1);
    n = wd >= 0 ? INO.read(fd, buf, sizeof(buf)) : -1;
    if (n >= 16) {
        memcpy(&w->wd, buf, 4);
        memcpy(&w->mask, buf + 4, 4);
    }
    w->got = (i32)n;
    if (fd >= 0) INO.close(fd);
}

/*
 * inotify (bionic/mg_libc_io.c): the events of what the app's own calls do to files and directories, as Linux queues them.
 * Jetpack Joyride's Firebase Cloud Messaging asserted that inotify_init gave a descriptor and ended in abort() at every
 * start (0.1.0.681): here a thread waits in its read as Firebase's does while another writes the file and closes it, and
 * the rest is what a watch says of files made, written, closed, moved and removed, and of directories.
 */
static void test_inotify(const char *scratch)
{
    ino_poll_fn poll_ = (ino_poll_fn)mg_bionic_find("poll");
    ino_ioctl_fn ioctl_ = (ino_ioctl_fn)mg_bionic_find("ioctl");
    const char *dir = "/inotify-files/msg", *store = "/inotify-files/msg/STORAGE", *moved = "/inotify-files/msg/STORAGE2";
    char *host_dir = mg_sprintf("%s/inotify", scratch), got[512];
    u32 cookies[4];
    int fd, wd_dir, wd_file, f, avail = 0;
    mg_pollfd p;
    say("inotify: files made, written, closed, moved and removed, as watches on them and their directory are told; a read that waits for them");
    INO.init1 = (ino_init1_fn)mg_bionic_find("inotify_init1");
    INO.add = (ino_add_fn)mg_bionic_find("inotify_add_watch");
    INO.rm = (ino_rm_fn)mg_bionic_find("inotify_rm_watch");
    INO.open = (ino_open_fn)mg_bionic_find("open");
    INO.read = (ino_io_fn)mg_bionic_find("read");
    INO.write = (ino_io_fn)mg_bionic_find("write");
    INO.close = (ino_fd_fn)mg_bionic_find("close");
    INO.unlink = (ino_path_fn)mg_bionic_find("unlink");
    INO.mkdir = (ino_mkdir_fn)mg_bionic_find("mkdir");
    INO.rename = (ino_rename_fn)mg_bionic_find("rename");
    INO.err = (ino_errno_fn)mg_bionic_find("__errno");
    CHECK(INO.init1 && INO.add && INO.rm && INO.open && INO.read && INO.write && INO.close && INO.unlink && INO.mkdir && INO.rename && INO.err &&
          poll_ && ioctl_ && mg_bionic_find("inotify_init"));
    if (!(INO.init1 && INO.add && INO.rm && INO.open && INO.read && INO.write && INO.close && INO.unlink && INO.mkdir && INO.rename && INO.err &&
          poll_ && ioctl_)) {
        free(host_dir);
        return;
    }
    mg_path_mkdirs(host_dir);
    mg_fs_mount("/inotify-files", host_dir);
    CHECK(INO.mkdir(dir, 0700) == 0);

    /* Firebase's thread: waiting in read() until the Java side's file is written and closed. */
    {
        ino_waiter w;
        mg_thread *t;
        memset(&w, 0, sizeof(w));
        w.path = store;
        f = INO.open(store, 01 | 0100, 0600);       /* O_WRONLY | O_CREAT: the file is there before the watch, as Firebase makes it */
        CHECK(f >= 0);
        if (f >= 0) INO.close(f);
        t = mg_thread_start(ino_wait_thread, &w, 256u * 1024u, "inotify-waiter");
        while (!w.ready) mg_sleep_ns(1000000ull);
        mg_sleep_ns(50000000ull);
        CHECK(w.got == 0);                            /* still waiting */
        f = INO.open(store, 01 | 02000, 0);         /* O_WRONLY | O_APPEND */
        CHECK(f >= 0 && INO.write(f, "message", 7) == 7);
        if (f >= 0) INO.close(f);
        /* (Ten seconds at most: a read that is never woken fails the check and is left waiting, not the tests.) */
        {
            int waited;
            for (waited = 0; waited < 1000 && !w.got; waited++) mg_sleep_ns(10000000ull);
        }
        CHECK(w.got == 16 && w.wd == 1 && w.mask == 0x8);
        if (w.got) mg_thread_join(t);
        else mg_thread_detach(t);
    }

    fd = INO.init1(04000 | 02000000);                /* IN_NONBLOCK | IN_CLOEXEC */
    CHECK(fd >= 0);
    CHECK(INO.init1(1) == -1 && *INO.err() == GE_INVAL);
    CHECK(INO.read(fd, got, sizeof(got)) == -1 && *INO.err() == GE_AGAIN);
    CHECK(INO.add(fd, "/inotify-files/msg/missing", 0xFFF) == -1 && *INO.err() == GE_NOENT);
    CHECK(INO.add(fd, store, 0x01000000 | 0x8) == -1 && *INO.err() == GE_NOTDIR);     /* IN_ONLYDIR */
    CHECK(INO.add(fd, store, 0) == -1 && *INO.err() == GE_INVAL);
    CHECK(INO.add(42, store, 0x8) == -1);

    /* A watch on the directory: a file made, written and closed in it, with its name. */
    wd_dir = INO.add(fd, dir, 0x100 | 0x200 | 0x40 | 0x80 | 0x8 | 0x01000000);    /* CREATE DELETE MOVED_FROM MOVED_TO CLOSE_WRITE ONLYDIR */
    CHECK(wd_dir >= 1);
    f = INO.open("/inotify-files/msg/new", 01 | 0100, 0600);
    CHECK(f >= 0 && INO.write(f, "x", 1) == 1);
    if (f >= 0) INO.close(f);
    ino_events(fd, got, sizeof(got), NULL, 0);
    {
        char want[128];
        snprintf(want, sizeof(want), "%d:100:new %d:8:new", wd_dir, wd_dir);
        CHECK(!strcmp(got, want));
        if (strcmp(got, want)) say("  inotify: \"%s\", expected \"%s\"", got, want);
    }

    /* And one on the file: its writes, merged as the last unread event, and its close, told to the directory's first. */
    wd_file = INO.add(fd, store, 0x2 | 0x8);          /* MODIFY CLOSE_WRITE */
    CHECK(wd_file >= 1 && wd_file != wd_dir);
    CHECK(INO.add(fd, store, 0x20000000 | 0x10) == wd_file);      /* IN_MASK_ADD: CLOSE_NOWRITE too, the same watch */
    CHECK(INO.add(fd, store, 0x10000000 | 0x10) == -1 && *INO.err() == GE_EXIST);   /* IN_MASK_CREATE */
    f = INO.open(store, 01 | 02000, 0);
    CHECK(f >= 0 && INO.write(f, "a", 1) == 1 && INO.write(f, "b", 1) == 1);
    p.fd = fd;
    p.events = MG_POLLIN;
    p.revents = 0;
    CHECK(poll_(&p, 1, 0) == 1 && (p.revents & MG_POLLIN));
    CHECK(ioctl_(fd, 0x541B /* FIONREAD */, &avail) == 0 && avail == 16);
    if (f >= 0) INO.close(f);
    f = INO.open(store, 0, 0);                        /* read only: IN_CLOSE_NOWRITE at its close */
    if (f >= 0) INO.close(f);
    {
        char want[160];
        u8 small[20];
        snprintf(want, sizeof(want), "%d:2 %d:8:STORAGE %d:8 %d:10", wd_file, wd_dir, wd_file, wd_file);
        /* (A buffer too small for the first record: EINVAL, the record left for the next read.) */
        CHECK(INO.read(fd, small, 15) == -1 && *INO.err() == GE_INVAL);
        ino_events(fd, got, sizeof(got), NULL, 0);
        CHECK(!strcmp(got, want));
        if (strcmp(got, want)) say("  inotify: \"%s\", expected \"%s\"", got, want);
        CHECK(poll_(&p, 1, 0) == 0);
    }

    /* Moved: the directory's two events with one cookie; the file's watch goes with it, and its writes are told there. */
    CHECK(INO.rename(store, moved) == 0);
    ino_events(fd, got, sizeof(got), cookies, 4);
    {
        char want[160];
        snprintf(want, sizeof(want), "%d:40:STORAGE %d:80:STORAGE2", wd_dir, wd_dir);
        CHECK(!strcmp(got, want) && cookies[0] && cookies[0] == cookies[1]);
        if (strcmp(got, want)) say("  inotify: \"%s\", expected \"%s\"", got, want);
    }
    f = INO.open(moved, 01 | 02000, 0);
    CHECK(f >= 0 && INO.write(f, "c", 1) == 1);
    if (f >= 0) INO.close(f);
    ino_events(fd, got, sizeof(got), NULL, 0);
    {
        char want[160];
        snprintf(want, sizeof(want), "%d:2 %d:8:STORAGE2 %d:8", wd_file, wd_dir, wd_file);
        CHECK(!strcmp(got, want));
        if (strcmp(got, want)) say("  inotify: \"%s\", expected \"%s\"", got, want);
    }

    /* Removed: the directory told, the file's watch ended (IN_IGNORED). A directory made in the watched one is one (IN_ISDIR). */
    CHECK(INO.unlink(moved) == 0);
    CHECK(INO.mkdir("/inotify-files/msg/sub", 0700) == 0);
    ino_events(fd, got, sizeof(got), NULL, 0);
    {
        char want[160];
        snprintf(want, sizeof(want), "%d:200:STORAGE2 %d:8000 %d:40000100:sub", wd_dir, wd_file, wd_dir);
        CHECK(!strcmp(got, want));
        if (strcmp(got, want)) say("  inotify: \"%s\", expected \"%s\"", got, want);
    }
    CHECK(INO.rm(fd, wd_file) == -1 && *INO.err() == GE_INVAL);

    /* Taken off: IN_IGNORED, and nothing more of the directory. A one-shot watch tells once. */
    CHECK(INO.rm(fd, wd_dir) == 0);
    f = INO.open("/inotify-files/msg/after", 01 | 0100, 0600);
    if (f >= 0) INO.close(f);
    ino_events(fd, got, sizeof(got), NULL, 0);
    {
        char want[64];
        snprintf(want, sizeof(want), "%d:8000", wd_dir);
        CHECK(!strcmp(got, want));
        if (strcmp(got, want)) say("  inotify: \"%s\", expected \"%s\"", got, want);
    }
    {
        int once = INO.add(fd, dir, 0x100 | 0x80000000);     /* CREATE, ONESHOT */
        char want[96];
        f = INO.open("/inotify-files/msg/one", 01 | 0100, 0600);
        if (f >= 0) INO.close(f);
        f = INO.open("/inotify-files/msg/two", 01 | 0100, 0600);
        if (f >= 0) INO.close(f);
        ino_events(fd, got, sizeof(got), NULL, 0);
        snprintf(want, sizeof(want), "%d:100:one %d:8000", once, once);
        CHECK(once >= 1 && !strcmp(got, want));
        if (strcmp(got, want)) say("  inotify: \"%s\", expected \"%s\"", got, want);
    }
    INO.close(fd);

    /* By number, as libc's own (ARM's 360, 317 and 318, each ABI's own number). */
    if (sizeof(long) >= sizeof(void *) && (g_sys = (syscall_fn)mg_bionic_find("syscall")) != NULL) {
        int sfd = (int)sys(360, 0, 0, 0, 0, 0, 0), swd = sfd >= 0 ? (int)sys(317, sfd, (long)(mg_addr)dir, 0x100, 0, 0, 0) : -1;
        CHECK(sfd >= 0 && swd >= 1 && sys(318, sfd, swd, 0, 0, 0, 0) == 0);
        if (sfd >= 0) INO.close(sfd);
    }
    free(host_dir);
}

/*
 * A rename over a file that is open and mapped replaces it, as on Android, and whoever had the old file keeps it: Google's
 * GmsCore writes its Chimera config so, opening the new one and moving it over the live one it has mapped. Windows refuses
 * that move; the host puts the old file aside (mg_host_win32.c, replace_in_use), and the folder lists, and is removed, as
 * if it were gone.
 */
static void test_rename_in_use(const char *scratch)
{
    char *dir = mg_sprintf("%s/replace", scratch), *live = mg_sprintf("%s/config.fb", dir), *pending = mg_sprintf("%s/config.fb.pending", dir);
    mg_file *old_file, *now, *moved;
    void *base = NULL;
    size_t mapped = 0;
    const u8 *view;
    int err = 0, entries = 0;
    say("rename: over a file that is open and mapped, which keeps its old content for those who have it");
    mg_path_mkdirs(dir);
    write_whole(live, "old config");
    old_file = mg_file_open(live, MG_O_READ, &err);
    view = old_file ? (const u8 *)mg_file_map(old_file, 0, 10, &base, &mapped) : NULL;
    CHECK(old_file && view);
    write_whole(pending, "new config");
    moved = mg_file_open(pending, MG_O_READ, &err);
    CHECK(moved != NULL);
    CHECK(mg_path_rename(pending, live, &err));
    now = mg_file_open(live, MG_O_READ, &err);
    CHECK(reads_as(now, "new config") && reads_as(moved, "new config"));
    CHECK(reads_as(old_file, "old config") && view && !memcmp(view, "old config", 10));
    CHECK(mg_path_list(dir, count_entry, &entries, &err) && entries == 1);
    /* And again over the one just moved there, which is open twice now. */
    write_whole(pending, "3rd config");
    CHECK(mg_path_rename(pending, live, &err));
    CHECK(reads_as(now, "new config"));
    if (now) mg_file_close(now);
    now = mg_file_open(live, MG_O_READ, &err);
    CHECK(reads_as(now, "3rd config"));
    entries = 0;
    CHECK(mg_path_list(dir, count_entry, &entries, &err) && entries == 1);
    if (now) mg_file_close(now);
    if (moved) mg_file_close(moved);
    if (view) mg_section_unmap(base, mapped);
    if (old_file) mg_file_close(old_file);
    /* With nothing left open, a listing removes what was put aside, and the folder can go. */
    entries = 0;
    CHECK(mg_path_list(dir, count_entry, &entries, &err) && entries == 1);
    CHECK(mg_path_remove(live, &err));
    CHECK(mg_path_rmdir(dir, &err));
    free(pending);
    free(live);
    free(dir);
}

/*
 * A rename over a file that is mapped but no longer open -- an app's mmap and then close(fd), the JIT's caches, a DEX file's
 * view -- and the removal of such a file, as Android's apps do both: each view holds its file (mg_view_holds_file), so the
 * rename and the removal go as on Linux, the name the new file's or gone at once, and the view keeps the old bytes. Without
 * the hold Windows deleted the file replaced under the view, and its pages read back as zeros or other bytes once they had
 * been out of memory (the zeros in 0.1.0.850's JIT caches). (Pages cannot be made to leave memory here, short of
 * administrator rights: the test sees the hold and the old bytes as they are.)
 */
static void test_rename_over_view(const char *scratch)
{
    char *dir = mg_sprintf("%s/replace-view", scratch), *live = mg_sprintf("%s/data.bin", dir), *pending = mg_sprintf("%s/data.bin.new", dir);
    char *gone = mg_sprintf("%s/gone.bin", dir);
    mg_file *f, *now;
    void *base = NULL, *gone_base = NULL;
    size_t mapped = 0, gone_mapped = 0;
    const u8 *view, *gone_view;
    mg_stat st;
    int err = 0, entries = 0;
    say("rename: over a file mapped and closed, and its removal: the view holds the file and keeps its bytes");
    mg_path_mkdirs(dir);
    write_whole(live, "old bytes!");
    f = mg_file_open(live, MG_O_READ, &err);
    view = f ? (const u8 *)mg_file_map(f, 0, 10, &base, &mapped) : NULL;
    if (f) mg_file_close(f);
    write_whole(gone, "gone bytes");
    f = mg_file_open(gone, MG_O_READ, &err);
    gone_view = f ? (const u8 *)mg_file_map(f, 0, 10, &gone_base, &gone_mapped) : NULL;
    if (f) mg_file_close(f);
    CHECK(view && gone_view);
    CHECK(mg_view_holds_file(base) && mg_view_holds_file(gone_base));
    write_whole(pending, "new bytes!");
    CHECK(mg_path_rename(pending, live, &err));
    now = mg_file_open(live, MG_O_READ, &err);
    CHECK(reads_as(now, "new bytes!"));
    if (now) mg_file_close(now);
    CHECK(view && !memcmp(view, "old bytes!", 10));
    CHECK(mg_path_remove(gone, &err));
    CHECK(!mg_path_stat(gone, &st, NULL));
    CHECK(gone_view && !memcmp(gone_view, "gone bytes", 10));
    CHECK(mg_path_list(dir, count_entry, &entries, &err) && entries == 1);
    if (view) mg_section_unmap(base, mapped);
    if (gone_view) mg_section_unmap(gone_base, gone_mapped);
    /* Unmapped: the hold goes with the view, so what was put aside goes at the next listing, and the folder can be removed. */
    entries = 0;
    CHECK(mg_path_list(dir, count_entry, &entries, &err) && entries == 1);
    CHECK(mg_path_remove(live, &err));
    CHECK(mg_path_rmdir(dir, &err));
    free(gone);
    free(pending);
    free(live);
    free(dir);
}

/*
 * A folder renamed with a file in it open and mapped, as Google Play services stages a module: the module's APK is written
 * into a folder of its own, opened (the app's AssetManager keeps it), and the folder renamed to the module's name; the same
 * again when a folder is put aside to be removed. Windows refuses to rename a folder with an open file in it, whatever the
 * open shared; the host moves it an entry at a time then (mg_host_win32.c, move_dir_in_use). The file is found under the new
 * name, the open one still reads, a folder inside goes along, and the old name is free to be made again.
 */
static void test_rename_dir_in_use(const char *scratch)
{
    char *top = mg_sprintf("%s/app_chimera", scratch), *stage = mg_sprintf("%s/s", top), *apk = mg_sprintf("%s/AdsDynamite.apk", stage);
    char *inner = mg_sprintf("%s/oat", stage), *odex = mg_sprintf("%s/oat/arm.odex", stage);
    char *final_dir = mg_sprintf("%s/9", top), *final_apk = mg_sprintf("%s/9/AdsDynamite.apk", top), *final_odex = mg_sprintf("%s/9/oat/arm.odex", top);
    char *condemned = mg_sprintf("%s/c-9-1793639062482", top), *condemned_apk = mg_sprintf("%s/c-9-1793639062482/AdsDynamite.apk", top);
    mg_file *open_apk, *open_odex;
    void *base = NULL;
    size_t mapped = 0;
    const u8 *view;
    mg_stat st;
    int err = 0;
    say("rename: a folder with a file in it open and mapped, and a folder in it with another open");
    mg_path_mkdirs(inner);
    write_whole(apk, "module apk");
    write_whole(odex, "odex");
    open_apk = mg_file_open(apk, MG_O_READ, &err);
    view = open_apk ? (const u8 *)mg_file_map(open_apk, 0, 10, &base, &mapped) : NULL;
    open_odex = mg_file_open(odex, MG_O_READ, &err);
    CHECK(open_apk && view && open_odex);
    CHECK(mg_path_rename(stage, final_dir, &err));
    CHECK(mg_path_stat(final_apk, &st, &err) && st.size == 10 && mg_path_stat(final_odex, &st, &err) && st.size == 4);
    CHECK(!mg_path_stat(stage, &st, &err) && err == MG_E_NOENT);
    CHECK(reads_as(open_apk, "module apk") && view && !memcmp(view, "module apk", 10) && reads_as(open_odex, "odex"));
    CHECK(mg_path_mkdir(stage, &err) && mg_path_rmdir(stage, &err));
    /* Put aside to be removed, still open; and over a folder that is there and empty, as POSIX's rename replaces one. */
    CHECK(mg_path_rename(final_dir, condemned, &err) && mg_path_stat(condemned_apk, &st, &err) && st.size == 10);
    CHECK(mg_path_mkdir(final_dir, &err) && mg_path_rename(condemned, final_dir, &err) && mg_path_stat(final_apk, &st, &err));
    /* Not over a folder with something in it. */
    CHECK(mg_path_mkdirs(condemned) && mg_path_mkdir(condemned_apk, &err));
    CHECK(!mg_path_rename(final_dir, condemned, &err) && mg_path_stat(final_apk, &st, &err) && mg_path_stat(final_odex, &st, &err));
    CHECK(mg_path_rmdir(condemned_apk, &err) && mg_path_rmdir(condemned, &err));
    if (view) mg_section_unmap(base, mapped);
    if (open_apk) mg_file_close(open_apk);
    if (open_odex) mg_file_close(open_odex);
    CHECK(mg_path_remove(final_odex, &err) && mg_path_remove(final_apk, &err));
    {
        char *final_inner = mg_sprintf("%s/9/oat", top);
        CHECK(mg_path_rmdir(final_inner, &err) && mg_path_rmdir(final_dir, &err) && mg_path_rmdir(top, &err));
        free(final_inner);
    }
    free(condemned_apk);
    free(condemned);
    free(final_odex);
    free(final_apk);
    free(final_dir);
    free(odex);
    free(inner);
    free(apk);
    free(stage);
    free(top);
}

/*
 * Shared memory holds no address space of its own (bionic/mg_libc_io.c): a region made, written and read through its
 * descriptor, and grown past its section, has no view until the app maps it; mapped, it is one view of its size; unmapped,
 * none again. The views are counted by the host (mg_views_kb).
 */
static void test_shm_views(void)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    typedef int (*close_fn)(int);
    typedef gssize (*pread_fn)(int, void *, size_t, goff);
    typedef gssize (*pwrite_fn)(int, const void *, size_t, goff);
    typedef int (*ftruncate_fn)(int, goff);
    enum { MB = 1 << 20, SIZE = 24 * MB, RW = 3, SHARED = 1 };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    pread_fn pread_ = (pread_fn)mg_bionic_find("pread");
    pwrite_fn pwrite_ = (pwrite_fn)mg_bionic_find("pwrite");
    ftruncate_fn ftruncate_ = (ftruncate_fn)mg_bionic_find("ftruncate");
    u32 before = mg_views_kb(), made, written, grown, mapped = 0, unmapped = 0;
    char back[4] = { 0 };
    u8 *p;
    int fd;
    say("shared memory: no view of its own, one when mapped");
    CHECK(mmap_ && munmap_ && close_ && pread_ && pwrite_ && ftruncate_);
    if (!mmap_ || !munmap_ || !close_ || !pread_ || !pwrite_ || !ftruncate_) return;
    fd = mg_fd_shm_create("views", SIZE);
    CHECK(fd >= 0);
    if (fd < 0) return;
    made = mg_views_kb();
    CHECK(pwrite_(fd, "abc", 3, SIZE - 3) == 3 && pread_(fd, back, 3, SIZE - 3) == 3 && !memcmp(back, "abc", 3));
    written = mg_views_kb();
    /* Past what its section holds: a new section, what there was copied in. */
    CHECK(ftruncate_(fd, SIZE + MB) == 0);
    memset(back, 0, sizeof(back));
    CHECK(pread_(fd, back, 3, SIZE - 3) == 3 && !memcmp(back, "abc", 3));
    grown = mg_views_kb();
    p = (u8 *)mmap_(NULL, SIZE + MB, RW, SHARED, fd, 0);
    CHECK(p && p != (u8 *)(mg_addr)-1);
    if (p && p != (u8 *)(mg_addr)-1) {
        mapped = mg_views_kb();
        CHECK(p[SIZE - 3] == 'a' && p[SIZE - 1] == 'c' && p[SIZE] == 0);
        p[7] = 5;
        CHECK(pread_(fd, back, 1, 7) == 1 && back[0] == 5);
        CHECK(munmap_(p, SIZE + MB) == 0);
        unmapped = mg_views_kb();
    }
    close_(fd);
    say("  views: %u KB before; made %+d, written and read %+d, grown %+d, mapped %+d, unmapped %+d", (unsigned)before, (int)(made - before),
        (int)(written - before), (int)(grown - before), (int)(mapped - before), (int)(unmapped - before));
    CHECK(made == before && written == before && grown == before && unmapped == before);
    CHECK(mapped >= before + (SIZE + MB) / 1024 && mapped < before + (SIZE + MB) / 1024 + 64);
}

/* The census's owner of the test's 3 MB allocation (test_free_stretches): told apart by its name's pointer. */
static const void *g_census_big;
static const char k_census_big[] = "the test's 3 MB";
static MG_HOSTCB const char *census_whose(const void *base, size_t size)
{
    (void)size;
    return base && base == g_census_big ? k_census_big : NULL;
}

/* The largest free stretches of address space, which the crash report names (mg_host_free_stretches): largest first. */
static void test_free_stretches(void)
{
    u32 s[4] = { 0, 0, 0, 0 }, free_mb = 0, largest = 0, reserved = 0, committed = 0;
    if (!mg_host_free_stretches(s, 4)) {
        say("(the address space's free stretches: the host does not say)");
        return;
    }
    CHECK(mg_host_address_space(&free_mb, &largest, &reserved, &committed));
    say("address space: the largest free stretches %u, %u, %u and %u MB, of %u MB free", (unsigned)s[0], (unsigned)s[1], (unsigned)s[2],
        (unsigned)s[3], (unsigned)free_mb);
    CHECK(s[0] == largest && s[0] >= s[1] && s[1] >= s[2] && s[2] >= s[3] && s[0] + s[1] + s[2] + s[3] <= free_mb);
    {
        /*
         * What holds the addresses, by kind: the program's image, and private memory, a 3 MB allocation made here among it,
         * named by the owner the census is told (the core's, mg_java.c's address_whose, names the Java heap's arenas, a
         * library's mappings, Go's runtime's).
         */
        mg_host_address_kinds k, after;
        void *big = mg_mem_reserve(3u << 20);
        u8 *small = (u8 *)malloc(8u << 20);
        int i;
        bool seen = false, named = false;
        g_census_big = big;
        CHECK(big && mg_mem_commit(big, 3u << 20, MG_PROT_RW) && small);
        if (small) memset(small, 1, 8u << 20);
        CHECK(mg_host_address_census(&k, census_whose));
        for (i = 0; i < k.nsizes; i++)
            if (k.sizes[i].kb == 3072 && k.sizes[i].count >= 1) {
                int o;
                seen = true;
                for (o = 0; o < MG_ADDRESS_OWNERS; o++) named = named || (k.sizes[i].by[o].whose == k_census_big && k.sizes[i].by[o].count == 1);
            }
        say("addresses by kind: images %u MB, views %u MB, private %u MB committed and %u reserved; threads the core started %u",
            (unsigned)k.images_mb, (unsigned)k.views_mb, (unsigned)k.private_mb, (unsigned)k.private_reserved_mb, (unsigned)mg_thread_live_count());
        CHECK(k.images_mb > 0 && k.private_mb >= 3 && k.nsizes > 0);
        /* (A 3 MB allocation is among the four sizes holding the most only where little else is; it is said, not checked.) */
        if (!seen) say("  (the 3 MB allocation is not among the four sizes that hold the most here)");
        else CHECK(named);
        free(small);
        if (big) mg_mem_release(big, 3u << 20);
        g_census_big = NULL;
        CHECK(mg_host_address_census(&after, NULL) && after.private_mb + 3 <= k.private_mb + 1);
    }
    {
        /* And the allocations of exactly 1 MB no one has (the segment heap's segments on the phone), with what of them is reserved. */
        mg_host_address_kinds before, now;
        void *mb[4];
        int i;
        CHECK(mg_host_address_census(&before, census_whose));
        for (i = 0; i < 4; i++) mb[i] = mg_mem_reserve(1u << 20);
        CHECK(mb[0] && mb[1] && mb[2] && mb[3] && mg_mem_commit(mb[0], 65536, MG_PROT_RW));
        CHECK(mg_host_address_census(&now, census_whose));
        say("allocations of 1 MB no one has: %u (%u MB of them reserved), %u before", (unsigned)now.others_1mb,
            (unsigned)now.others_1mb_reserved_mb, (unsigned)before.others_1mb);
        CHECK(now.others_1mb >= before.others_1mb + 4 && now.others_1mb_reserved_mb + 1 >= before.others_1mb_reserved_mb + 4);
        for (i = 0; i < 4; i++)
            if (mb[i]) mg_mem_release(mb[i], 1u << 20);
    }
}

/*
 * The reserves of addresses (mg_host.h): taken as wanted, two of 8 MB, said held; given back one at a time to an allocation
 * of their size or less, the smallest first, none to one bigger than every reserve; an allocation bigger than them makes the
 * reserves taken after it its size and 8 MB, in 8 MB steps; and refilled to what is wanted. Not where an app runs: these
 * are the test's own, given back before the apps' runs take theirs.
 */
static void test_address_reserve(void)
{
    u32 count = 9;
    while (mg_host_reserve_free_for(0, "the test's start")) { }
    mg_host_reserve_want(2, 8);
    CHECK_INT(mg_host_reserve_refill(), 2);
    CHECK_INT(mg_host_reserve_held(&count), 16);
    CHECK_INT(count, 2);
    CHECK_INT(mg_host_reserve_refill(), 0);
    CHECK(!mg_host_reserve_free_for((u64)9 << 20, "an allocation bigger than every reserve"));
    CHECK_INT(mg_host_reserve_held(&count), 16);
    CHECK(mg_host_reserve_free_for((u64)5 << 20, "the test"));
    CHECK_INT(mg_host_reserve_held(&count), 8);
    CHECK_INT(count, 1);
    /* (The 9 MB asked for before: what is taken again now holds 9 MB and 8 more, 24 MB in 8 MB steps -- 17 rounded up.) */
    CHECK_INT(mg_host_reserve_refill(), 1);
    CHECK_INT(mg_host_reserve_held(&count), 8 + 24);
    CHECK(mg_host_reserve_free_for((u64)20 << 20, "the test, a bigger one"));
    CHECK_INT(mg_host_reserve_held(&count), 8);
    /* What Mesa's core calls (FDKMT_RESERVE_FN, fd_kmt.c): 0 for a buffer bigger than the one left, 1 for one it holds. */
    CHECK_INT(mg_egl_mesa_reserve_for((unsigned long long)32 << 20), 0);
    CHECK_INT(mg_host_reserve_held(&count), 8);
    mg_host_reserve_take(8);
    CHECK_INT(mg_egl_mesa_reserve_for((unsigned long long)4 << 20), 1);
    CHECK_INT(mg_host_reserve_held(&count), 8);
    /* A block of the app's malloc the host's heap found no room for (mg_libc_mem.c, no_room): none for one bigger than the
       reserve, the reserve for one it holds, and none once there is none. */
    CHECK(!mg_g_malloc_no_room((size_t)9 << 20));
    CHECK_INT(mg_host_reserve_held(&count), 8);
    CHECK(mg_g_malloc_no_room((size_t)1 << 20));
    CHECK_INT(mg_host_reserve_held(&count), 0);
    CHECK(!mg_g_malloc_no_room(4096));
    mg_host_reserve_take(8);
    CHECK_INT(mg_host_reserve_held(&count), 8);
    CHECK(mg_host_reserve_free_for(0, "the test's end"));
    CHECK(!mg_host_reserve_free_for(0, "the test's end, again"));
    CHECK_INT(mg_host_reserve_held(&count), 0);
    CHECK_INT(count, 0);
    mg_host_reserve_want(0, 0);
}

/*
 * The core's big blocks (mg_base.c, "big blocks"): in a 32-bit process one of 512 KB or more is its own, zeroed, named by its
 * owner on the address map, counted, and given back by mg_big_free; a smaller one, or any under big-blocks-low, is the heap's
 * and named by no one. A reserve of addresses gives a block its top and keeps the whole megabytes below it
 * (mg_host_reserve_carve): an 8 MB reserve and a block of 3 MB and a page leaves 4 MB kept; none for one bigger than what is
 * kept, which is left as it was; a block of all of it leaves none.
 */
static void test_big_blocks(void)
{
    static const char whose[] = "the test's big blocks";
    const bool big = sizeof(void *) == 4;
    u64 bytes0 = 0, bytes1 = 0;
    u32 n0 = mg_big_count(&bytes0), count = 9, i;
    u8 *p = (u8 *)mg_big_alloc((size_t)600 << 10, whose), *q = (u8 *)mg_big_alloc((size_t)100 << 10, whose), *r;
    bool zero = p != NULL;
    CHECK(p && q);
    for (i = 0; p && i < (600u << 10); i += 4096) zero = zero && p[i] == 0 && p[i + 4095] == 0;
    CHECK(zero);
    if (p) memset(p, 0xA5, (size_t)600 << 10);
    if (q) memset(q, 0x5A, (size_t)100 << 10);
    CHECK_INT(mg_big_count(&bytes1), n0 + (big ? 1 : 0));
    CHECK_INT(bytes1 - bytes0, big ? (640u << 10) : 0);
    CHECK(mg_big_whose(p) == (big ? whose : NULL));
    CHECK(mg_big_whose(q) == NULL);
    CHECK(mg_big_whose(p + 4096) == NULL);
    mg_big_free(p);
    mg_big_free(q);
    mg_big_free(NULL);
    CHECK_INT(mg_big_count(&bytes1), n0);
    CHECK_INT(bytes1, bytes0);
    mg_big_set_high(0);
    p = (u8 *)mg_big_alloc((size_t)1 << 20, whose);
    CHECK(p && mg_big_whose(p) == NULL && mg_big_count(NULL) == n0);
    mg_big_free(p);
    mg_big_set_high(1);

    while (mg_host_reserve_free_for(0, "the test's start")) { }
    mg_host_reserve_want(1, 8);
    CHECK_INT(mg_host_reserve_refill(), 1);
    r = (u8 *)mg_host_reserve_carve(((u64)3 << 20) + 4096, "the test's block");
    CHECK(r != NULL);
    CHECK_INT(mg_host_reserve_held(&count), 4);
    CHECK_INT(count, 1);
    if (r) {
        CHECK(r[0] == 0 && r[(3u << 20) + 4095] == 0);
        memset(r, 1, ((size_t)3 << 20) + 4096);
        mg_mem_release(r, ((size_t)3 << 20) + 65536);
    }
    CHECK(mg_host_reserve_carve((u64)5 << 20, "a block bigger than what is kept") == NULL);
    CHECK_INT(mg_host_reserve_held(&count), 4);
    r = (u8 *)mg_host_reserve_carve((u64)4 << 20, "a block of all of it");
    CHECK(r != NULL);
    CHECK_INT(mg_host_reserve_held(&count), 0);
    CHECK_INT(count, 0);
    if (r) mg_mem_release(r, (size_t)4 << 20);
    CHECK(mg_host_reserve_carve(4096, "a block with no reserve") == NULL);
    mg_host_reserve_want(0, 0);
}

/*
 * The bitmaps' region (mg_base.c): pixels of 1 MB or more in a region of their own, best fit in grains of 64 KB, each block
 * at the top of the free run it goes in. In a region of 8 MB, blocks of 3, 1 and 2 MB go from its top down; the 1 MB one
 * given back, the next of 1 MB takes its place (the smallest run that holds it, not the 2 MB left at the bottom), with its
 * memory zero, and one of 2 MB the bottom; the region full, a block of 1 MB goes past it, counted, and one under 1 MB never
 * goes in. The address map names the region at its base, a block by its owner.
 */
static void test_bitmap_region(void)
{
    static const char whose[] = "the test's pixels";
    const size_t mb = (size_t)1 << 20;
    u8 *a, *b, *c, *d, *e, *f, *small, *base = NULL;
    u64 used = 0, size = 0, largest = 0;
    u32 blocks = 0, past = 0;
    bool zero = true;
    size_t i;
    say("the bitmaps' region: pixels of 1 MB or more, best fit in a region of their own");
    if (!mg_big_region_for_tests(8, 0)) {
        CHECK(!"the bitmaps' region has no blocks left in it before the test");
        return;
    }
    CHECK(!mg_big_region_stats(&used, &size, &blocks, &past, &largest));
    a = (u8 *)mg_big_alloc_pixels(3 * mb, whose);
    CHECK(a != NULL && mg_big_region_stats(&used, &size, &blocks, &past, &largest));
    CHECK_INT((u32)(size >> 20), 8);
    if (a) base = a - 5 * mb;
    b = (u8 *)mg_big_alloc_pixels(mb, whose);
    c = (u8 *)mg_big_alloc_pixels(2 * mb, whose);
    CHECK(base && b == base + 4 * mb && c == base + 2 * mb);
    (void)mg_big_region_stats(&used, &size, &blocks, &past, &largest);
    CHECK_INT((u32)(used >> 20), 6);
    CHECK_INT(blocks, 3);
    CHECK_INT((u32)(largest >> 20), 2);
    CHECK(mg_big_whose(a) == whose && mg_big_whose(base) != NULL && strcmp(mg_big_whose(base), "the bitmaps' region") == 0);
    if (b) memset(b, 0x77, mb);
    mg_big_free(b);
    d = (u8 *)mg_big_alloc_pixels(mb, whose);
    CHECK(base && d == base + 4 * mb);
    for (i = 0; d && i < mb; i += 4096) zero = zero && d[i] == 0 && d[i + 4095] == 0;
    CHECK(zero);
    e = (u8 *)mg_big_alloc_pixels(2 * mb, whose);
    CHECK(base && e == base);
    f = (u8 *)mg_big_alloc_pixels(mb, whose);
    small = (u8 *)mg_big_alloc_pixels((size_t)512 << 10, whose);
    CHECK(f != NULL && small != NULL);
    CHECK(base && (f < base || f >= base + 8 * mb) && (small < base || small >= base + 8 * mb));
    (void)mg_big_region_stats(&used, &size, &blocks, &past, &largest);
    CHECK_INT((u32)(used >> 20), 8);
    CHECK_INT(blocks, 4);
    CHECK_INT(past, 1);
    CHECK_INT((u32)largest, 0);
    say("  an 8 MB region: blocks of 3, 1, 2 MB from its top, a freed 1 MB taken again in place, the last 2 MB, then %u past it", (unsigned)past);
    mg_big_free(a);
    mg_big_free(c);
    mg_big_free(d);
    mg_big_free(e);
    mg_big_free(f);
    mg_big_free(small);
    (void)mg_big_region_stats(&used, &size, &blocks, &past, &largest);
    CHECK_INT((u32)used, 0);
    CHECK_INT(blocks, 0);
    CHECK_INT((u32)(largest >> 20), 8);

    /*
     * Reserved only once the live pixels in such blocks come to its threshold (here 4 MB): a block of 3 MB goes where big
     * blocks go and no region is made; the next, of 2 MB, makes 5 MB live and the region, and is its first block, at its
     * top. Given back, the first counts out of the live pixels: a block of 3 MB then fits the 3 MB below it.
     */
    CHECK(mg_big_region_for_tests(0, 0));
    CHECK(mg_big_region_for_tests(8, 4));
    a = (u8 *)mg_big_alloc_pixels(3 * mb, whose);
    CHECK(a != NULL && !mg_big_region_stats(&used, &size, &blocks, &past, &largest));
    b = (u8 *)mg_big_alloc_pixels(2 * mb, whose);
    CHECK(b != NULL && mg_big_region_stats(&used, &size, &blocks, &past, &largest));
    CHECK_INT((u32)(used >> 20), 2);
    CHECK_INT(blocks, 1);
    base = b ? b - 6 * mb : NULL;
    CHECK(base && (a < base || a >= base + 8 * mb));
    mg_big_free(a);
    c = (u8 *)mg_big_alloc_pixels(3 * mb, whose);
    CHECK(base && c == base + 3 * mb);
    say("  from 4 MB live: a block of 3 MB outside, then the region at the next of 2 MB, its first block at its top");
    mg_big_free(b);
    mg_big_free(c);
    CHECK(mg_big_region_for_tests(0, 0));
}

/*
 * The smallest free stretch first (mg_mem_alloc_fit, host/mg_host_win32.c), in a window of addresses of the test's own:
 * free stretches of 1 MB and 64 KB, 3 MB, 8 MB and 16 MB between reserved megabytes. Allocations of 1 MB go into the
 * stretch of 1 MB first, then into the 3 MB one from its bottom up, then into the 8 MB one, and never into the largest:
 * once only it is left, none is made. One given back is had again once the stretches are looked at again. Where the host
 * does not walk its space (POSIX), none is ever made: arenas are made where the host puts them.
 */
#define FIT_WALLS 5
static void test_alloc_fit(void)
{
    const size_t mb = (size_t)1 << 20;
    /* The free stretches between the walls, from the bottom. */
    const size_t holes[FIT_WALLS - 1] = { mb + 65536, 3 * mb, 8 * mb, 16 * mb };
    size_t span = FIT_WALLS * mb, offs[FIT_WALLS];
    u8 *base, *walls[FIT_WALLS], *got[16];
    int i, n = 0, made = 0;
    bool placed = true;
    say("addresses: what is made a megabyte at a time goes into the smallest free stretch, the largest left out");
    for (i = 0; i < FIT_WALLS - 1; i++) span += holes[i];
    for (i = 0; i < FIT_WALLS; i++) offs[i] = i ? offs[i - 1] + mb + holes[i - 1] : 0;
#if !MG_HOST_WINDOWS
    (void)base; (void)walls; (void)got; (void)made; (void)placed; (void)n;
    mg_mem_fit_window(NULL, NULL);
    CHECK(mg_mem_alloc_fit(mb, false) == NULL);
    say("  (the host does not walk its space: none made so)");
#else
    /* A free range of the span found, and the walls reserved in it (another thread may take some of it between: then not tried). */
    base = (u8 *)mg_mem_reserve(span);
    if (!base) return;
    mg_mem_release(base, span);
    for (i = 0; i < FIT_WALLS; i++) {
        walls[i] = (u8 *)mg_mem_reserve_at(base + offs[i], mb);
        placed = placed && walls[i] == base + offs[i];
    }
    if (!placed) {
        for (i = 0; i < FIT_WALLS; i++)
            if (walls[i]) mg_mem_release(walls[i], mb);
        say("  (the range was taken meanwhile: not tried)");
        return;
    }
    mg_mem_fit_window(base, base + span);
    CHECK(mg_mem_alloc_fit(mb / 2, false) == NULL);
    while (n < (int)MG_COUNT(got) && (got[n] = (u8 *)mg_mem_alloc_fit(mb, n == 0)) != NULL) n++;
    /* 1 in the first stretch, 3 in the second, 8 in the third, none in the largest. */
    CHECK_INT(n, 12);
    if (n >= 12) {
        CHECK(got[0] == base + offs[0] + mb);
        for (i = 0; i < 3; i++) CHECK(got[1 + i] == base + offs[1] + mb + (size_t)i * mb);
        for (i = 0; i < 8; i++) CHECK(got[4 + i] == base + offs[2] + mb + (size_t)i * mb);
    }
    for (i = 0; i < n; i++) made += got[i][0] == 0 && got[i][mb - 1] == 0;
    CHECK_INT(made, n);
    for (i = 0; i < n; i++) memset(got[i], 0x5A, mb);
    /* The first given back: had again once the stretches are looked at again (the window set again forgets them). */
    if (n) {
        mg_mem_release(got[0], mb);
        mg_mem_fit_window(base, base + span);
        got[0] = (u8 *)mg_mem_alloc_fit(mb, false);
        CHECK(got[0] == base + offs[0] + mb);
        CHECK(mg_mem_alloc_fit(mb, false) == NULL);
    }
    mg_mem_fit_window(NULL, NULL);
    for (i = 0; i < n; i++)
        if (got[i]) mg_mem_release(got[i], mb);
    for (i = 0; i < FIT_WALLS; i++) mg_mem_release(walls[i], mb);
#endif
}

/*
 * Chromium's end out of memory, in the crash report (mg_core.c, mg_chromium_oom_global): OnNoMemoryInternal as the
 * WebView's library has it -- its bytes, libwebviewchromium.so+0x1f4c348 to +0x1f4c364 of 128.0.6613.88 -- with its
 * literal made to point at a global here. Found from its bkpt and from its udf; not from elsewhere, nor once changed.
 */
static void test_chromium_oom_report(void)
{
    static const u8 code[28] = { 0x82, 0xb0, 0x04, 0x49, 0x01, 0x90, 0x79, 0x44, 0x08, 0x60, 0x01, 0xa8, 0x40, 0xf1,
                                 0xb9, 0xfa, 0x00, 0xbe, 0x00, 0xde, 0x06, 0x45, 0x73, 0x02, 0xff, 0xf7, 0xf2, 0xff };
    static union {
        u8 b[64];
        u32 align;
    } fn;
    static u32 g_oom_size = 126337600u;
    mg_addr f = (mg_addr)fn.b;
    i32 offset;
    say("Chromium's end out of memory: the size it asked for, from its global");
    memcpy(fn.b, code, sizeof(code));
    /* The literal (at +0x14): the global's distance from where `add r1, pc` reads pc, f + 10. */
    offset = (i32)((mg_addr)&g_oom_size - (f + 10));
    memcpy(fn.b + 0x14, &offset, 4);
    CHECK(mg_chromium_oom_global(f + 18) == (mg_addr)&g_oom_size);
    CHECK(mg_chromium_oom_global(f + 16) == (mg_addr)&g_oom_size);
    CHECK(*(const u32 *)mg_chromium_oom_global(f + 18) == 126337600u);
    CHECK(mg_chromium_oom_global(f + 14) == 0 && mg_chromium_oom_global(f + 12) == 0 && mg_chromium_oom_global(f + 17) == 0);
    fn.b[8] = 0x09;                    /* str r1, [r1] -- not the function */
    CHECK(mg_chromium_oom_global(f + 18) == 0);
}

/* The manifest of an Android app's own package, made from one shaped as Megler's (core/src/appx/mg_appx_manifest.c). */
static void test_appx_manifest(void)
{
    static const char megler[] =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<!-- Megler -->\r\n<Package xmlns=\"x\">\r\n"
        "  <Identity\r\n      Name=\"Megler\"\r\n      Publisher=\"CN=Computershik\"\r\n      Version=\"0.1.0.351\" />\r\n"
        "  <mp:PhoneIdentity\r\n      PhoneProductId=\"af179803-d7e7-4d18-ae09-61b18f61d561\"\r\n      PhonePublisherId=\"0\" />\r\n"
        "  <Properties>\r\n    <DisplayName>Megler</DisplayName>\r\n  </Properties>\r\n"
        "  <Applications><Application Id=\"App\" Executable=\"Megler.exe\" EntryPoint=\"Megler.App\">\r\n"
        "      <uap:VisualElements\r\n          DisplayName=\"Megler\"\r\n          Description=\"Android games\"\r\n"
        "          BackgroundColor=\"#000000\">\r\n"
        "        <uap:DefaultTile Wide310x150Logo=\"w.png\" ShortName=\"Megler\"/>\r\n"
        "        <uap:SplashScreen Image=\"s.png\" BackgroundColor=\"#000000\" />\r\n"
        "      </uap:VisualElements>\r\n      <Extensions>\r\n"
        "        <uap:Extension Category=\"windows.fileTypeAssociation\">\r\n"
        "          <uap:FileTypeAssociation Name=\"apk\"><uap:SupportedFileTypes><uap:FileType>.apk</uap:FileType></uap:SupportedFileTypes>\r\n"
        "          </uap:FileTypeAssociation>\r\n        </uap:Extension>\r\n"
        "        <uap:Extension Category=\"windows.protocol\">\r\n          <uap:Protocol Name=\"megler\" />\r\n        </uap:Extension>\r\n"
        "        <uap:Extension Category=\"windows.appService\">\r\n          <uap:AppService Name=\"megler.play\" />\r\n        </uap:Extension>\r\n"
        "      </Extensions>\r\n    </Application></Applications>\r\n"
        "  <Capabilities>\r\n    <!-- The network: <Capability Name=\"webcam\" /> in a comment is no capability. -->\r\n"
        "    <Capability Name=\"internetClient\" />\r\n    <Capability Name=\"internetClientServer\" />\r\n"
        "    <Capability Name=\"privateNetworkClientServer\" />\r\n    <!-- The libraries. -->\r\n"
        "    <uap:Capability Name=\"picturesLibrary\" />\r\n    <uap:Capability Name=\"videosLibrary\" />\r\n"
        "    <uap:Capability Name=\"musicLibrary\" />\r\n    <uap:Capability Name=\"documentsLibrary\" />\r\n"
        "    <uap:Capability Name=\"removableStorage\" />\r\n    <uap:Capability Name=\"voipCall\" />\r\n    <uap:Capability Name=\"chat\" />\r\n"
        "    <uap2:Capability Name=\"phoneCallHistoryPublic\" />\r\n    <uap3:Capability Name=\"backgroundMediaPlayback\" />\r\n"
        "    <rescap:Capability Name=\"codeGeneration\" />\r\n    <rescap:Capability Name=\"packageManagement\" />\r\n"
        "    <rescap:Capability Name=\"packageQuery\" />\r\n    <rescap:Capability Name=\"extendedExecutionUnconstrained\" />\r\n"
        "    <rescap:Capability Name=\"extendedBackgroundTaskTime\" />\r\n    <!-- The devices. -->\r\n    <DeviceCapability Name=\"webcam\" />\r\n"
        "    <DeviceCapability Name=\"location\" />\r\n    <DeviceCapability Name=\"microphone\" />\r\n"
        "    <DeviceCapability Name=\"bluetooth\" />\r\n    <DeviceCapability Name=\"wiFiControl\" />\r\n"
        "    <DeviceCapability Name=\"proximity\" />\r\n"
        "    <DeviceCapability Name=\"bluetooth.rfcomm\">\r\n      <Device Id=\"any\"><Function Type=\"name:serialPort\" /></Device>\r\n"
        "    </DeviceCapability>\r\n  </Capabilities>\r\n"
        "  <Extensions><Extension Category=\"windows.publisherCacheFolders\" /></Extensions></Package>\r\n";
    static const char *const permissions[] = { "android.permission.INTERNET", "android.permission.CAMERA", "com.example.permission.C2D_MESSAGE",
                                               "android.permission.READ_MEDIA_AUDIO", "android.permission.VIBRATE" };
    static const char *const storage[] = { "android.permission.WRITE_EXTERNAL_STORAGE" };
    static const char *const phone[] = { "android.permission.READ_PHONE_STATE", "android.permission.RECEIVE_SMS" };
    static const char *const devices[] = { "android.permission.ACCESS_COARSE_LOCATION", "android.permission.RECORD_AUDIO", "android.permission.READ_CALL_LOG",
                                           "android.permission.READ_MEDIA_VISUAL_USER_SELECTED" };
    static const char *const bluetooth[] = { "android.permission.BLUETOOTH_SCAN", "android.permission.BLUETOOTH_CONNECT", "android.permission.INTERNET" };
    static const char *const bluetooth_old[] = { "android.permission.BLUETOOTH", "android.permission.BLUETOOTH_ADMIN" };
    /* Transit's: the location, no Wi-Fi permission of its own (Google Play services in the app scans for it); and the Wi-Fi's
       alone, without the location, and the background location alone, which give no scans. */
    static const char *const transit[] = { "android.permission.ACCESS_FINE_LOCATION", "android.permission.ACCESS_COARSE_LOCATION",
                                           "android.permission.INTERNET", "android.permission.ACCESS_NETWORK_STATE" };
    static const char *const wifi_alone[] = { "android.permission.ACCESS_WIFI_STATE", "android.permission.CHANGE_WIFI_STATE",
                                              "android.permission.ACCESS_BACKGROUND_LOCATION" };
    static const char *const nearby_wifi[] = { "android.permission.NEARBY_WIFI_DEVICES" };
    /* An app of calls (imo Lite's): the microphone, and Android's permission to say where a call's sound goes. */
    static const char *const calls[] = { "android.permission.INTERNET", "android.permission.RECORD_AUDIO", "android.permission.MODIFY_AUDIO_SETTINGS" };
    /* A payment app's (Mir Pay's): NFC. */
    static const char *const nfc[] = { "android.permission.NFC", "android.permission.INTERNET" };
    char err[200], name[64], name2[64];
    char *m, *m2;
    say("an app's own package: its manifest from Megler's");
    /* Every name 50 characters long: the package's, a dot and a hash to fill it. */
    CHECK(mg_appx_app_identity("com.instagram.android", name, sizeof(name)) && !strncmp(name, "MeglerApp.com.instagram.android.", 32) &&
          strlen(name) == 50);
    CHECK(mg_appx_app_identity("com.instagram.android", name2, sizeof(name2)) && !strcmp(name, name2));
    CHECK(mg_appx_app_identity("com.example.my_app", name, sizeof(name)) && !strncmp(name, "MeglerApp.com.example.my-app.", 29) &&
          strlen(name) == 50);
    /* One of 49 gets one hash digit, no dot (10 + 39 = 49). */
    CHECK(mg_appx_app_identity("com.example.abcdefghijklmnopqrstuvwx.ab", name, sizeof(name)) && strlen(name) == 50 &&
          !strncmp(name, "MeglerApp.com.example.abcdefghijklmnopqrstuvwx.ab", 49) && name[49] != '.');
    CHECK(mg_appx_app_identity("com.example.a.very.long.package.name.of.some.app.that.goes.on", name, sizeof(name)) && strlen(name) == 50);
    CHECK(mg_appx_app_identity("com.example.a.very.long.package.name.of.some.app.that.goes.on", name2, sizeof(name2)) && !strcmp(name, name2));
    CHECK(!mg_appx_app_identity("com.example/../x", name, sizeof(name)));
    m = mg_appx_app_manifest(megler, "com.instagram.android", "Insta & <gram> \"x\"", NULL, NULL, -1, err, sizeof(err));
    CHECK(m != NULL);
    if (!m) return;
    CHECK(strstr(m, "Name=\"MeglerApp.com.instagram.android.") != NULL);
    CHECK(strstr(m, "Publisher=\"CN=Computershik\"") != NULL && strstr(m, "Version=\"0.1.0.351\"") != NULL);
    CHECK(strstr(m, "af179803") == NULL && strstr(m, "PhoneProductId=\"") != NULL);
    CHECK(strstr(m, "<DisplayName>Insta &amp; &lt;gram&gt; &quot;x&quot;</DisplayName>") != NULL);
    CHECK(strstr(m, "DisplayName=\"Insta &amp; &lt;gram&gt; &quot;x&quot;\"") != NULL);
    CHECK(strstr(m, "ShortName=\"Insta &amp; &lt;gram&gt; &quot;x&quot;\"") != NULL);
    CHECK(strstr(m, "EntryPoint=\"Megler.App\"") != NULL && strstr(m, "Description=\"Android games\"") != NULL);
    /* The same package again: the same product id; another: another. */
    m2 = mg_appx_app_manifest(megler, "com.instagram.android", "Instagram", "transparent", "#102030", -1, err, sizeof(err));
    CHECK(m2 && !strncmp(strstr(m, "PhoneProductId=\""), strstr(m2, "PhoneProductId=\""), 54));
    /* The colours given, the tile's and the splash screen's; none given, Megler's. */
    CHECK(m2 && strstr(m2, "BackgroundColor=\"transparent\">") != NULL && strstr(m2, "Image=\"s.png\" BackgroundColor=\"#102030\"") != NULL);
    CHECK(strstr(m, "BackgroundColor=\"#000000\">") != NULL && strstr(m, "Image=\"s.png\" BackgroundColor=\"#000000\"") != NULL);
    free(m2);
    m2 = mg_appx_app_manifest(megler, "com.whatsapp", "WhatsApp", NULL, NULL, -1, err, sizeof(err));
    CHECK(m2 && strncmp(strstr(m, "PhoneProductId=\""), strstr(m2, "PhoneProductId=\""), 54));
    free(m2);
    /* A short name of forty characters at most, a sequence of UTF-8 never cut. */
    m2 = mg_appx_app_manifest(megler, "ru.example", "\xD0\x9E\xD1\x87\xD0\xB5\xD0\xBD\xD1\x8C \xD0\xB4\xD0\xBB\xD0\xB8\xD0\xBD\xD0\xBD\xD0\xBE\xD0\xB5 "
                                                  "\xD0\xBD\xD0\xB0\xD0\xB7\xD0\xB2\xD0\xB0\xD0\xBD\xD0\xB8\xD0\xB5 \xD0\xBF\xD1\x80\xD0\xB8\xD0\xBB\xD0\xBE\xD0\xB6\xD0\xB5\xD0\xBD\xD0\xB8\xD1\x8F "
                                                  "\xD0\xB4\xD0\xBB\xD1\x8F \xD0\xBF\xD1\x80\xD0\xBE\xD0\xB2\xD0\xB5\xD1\x80\xD0\xBA\xD0\xB8 \xF0\x9F\x98\x80\xF0\x9F\x98\x80",
                              NULL, NULL, -1, err, sizeof(err));
    if (m2) {
        const char *s = strstr(m2, "ShortName=\"") + 11, *e = strchr(s, '"');
        size_t chars = 0;
        for (; s < e; s++) chars += ((unsigned char)*s & 0xC0) != 0x80;
        CHECK_INT((int)chars, 40);
    }
    CHECK(m2 != NULL);
    free(m2);
    CHECK(mg_appx_app_manifest("<Package/>", "com.example", "x", NULL, NULL, -1, err, sizeof(err)) == NULL && strstr(err, "Identity") != NULL);
    /* Megler's association of APKs is not the app's; its megler: links are. */
    CHECK(strstr(m, "windows.fileTypeAssociation") == NULL && strstr(m, "<uap:FileTypeAssociation") == NULL);
    CHECK(strstr(m, "<uap:Extension Category=\"windows.protocol\">\r\n          <uap:Protocol Name=\"megler\" />") != NULL);
    CHECK(strstr(m, "      </uap:VisualElements>\r\n      <Extensions>\r\n        <uap:Extension Category=\"windows.protocol\">") != NULL);
    /* And the app service by which another package of Megler's starts it out of sight (the Play Store for an app's licence check). */
    CHECK(strstr(m, "<uap:Extension Category=\"windows.appService\">\r\n          <uap:AppService Name=\"megler.play\" />") != NULL);
    /* Asked for none of its own (-1): every capability of Megler's, its comments too. */
    CHECK(strstr(m, "<!-- The devices. -->\r\n    <DeviceCapability Name=\"webcam\" />") != NULL && strstr(m, "Name=\"packageManagement\"") != NULL &&
          strstr(m, "Name=\"chat\"") != NULL && strstr(m, "Name=\"documentsLibrary\"") != NULL);
    free(m);

    /*
     * What an app's package declares, from the permissions its manifest asks for: each permission's capabilities, the pictures
     * library in every one (Megler's diagnosis folder), a permission Windows has nothing for adding nothing.
     */
    CHECK_INT((int)mg_appx_capabilities(NULL, 0, false), MG_APPX_CAP_PICTURES);
    CHECK_INT((int)mg_appx_capabilities(permissions, (int)MG_COUNT(permissions), false),
              MG_APPX_CAP_NETWORK | MG_APPX_CAP_PICTURES | MG_APPX_CAP_WEBCAM | MG_APPX_CAP_MUSIC);
    CHECK_INT((int)mg_appx_capabilities(storage, 1, false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_VIDEOS | MG_APPX_CAP_MUSIC);
    CHECK_INT((int)mg_appx_capabilities(phone, 2, false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_CALL_HISTORY | MG_APPX_CAP_CHAT);
    CHECK_INT((int)mg_appx_capabilities(phone, 1, false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_CALL_HISTORY);
    /* An app that hears its code through Google Play services' SMS Retriever has the phone's messages heard for it. */
    CHECK_INT((int)mg_appx_capabilities(NULL, 0, true), MG_APPX_CAP_PICTURES | MG_APPX_CAP_CHAT);
    CHECK_INT((int)mg_appx_capabilities(devices, (int)MG_COUNT(devices), false),
              MG_APPX_CAP_PICTURES | MG_APPX_CAP_VIDEOS | MG_APPX_CAP_LOCATION | MG_APPX_CAP_WIFI | MG_APPX_CAP_MICROPHONE | MG_APPX_CAP_CALL_HISTORY);
    /* The Wi-Fi's networks with the location, which Android gives them to, or with Android 13's NEARBY_WIFI_DEVICES; not with the
       Wi-Fi's own permissions alone, nor with the background location alone. */
    CHECK_INT((int)mg_appx_capabilities(transit, (int)MG_COUNT(transit), false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_NETWORK | MG_APPX_CAP_LOCATION | MG_APPX_CAP_WIFI);
    CHECK_INT((int)mg_appx_capabilities(wifi_alone, (int)MG_COUNT(wifi_alone), false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_LOCATION);
    CHECK_INT((int)mg_appx_capabilities(nearby_wifi, (int)MG_COUNT(nearby_wifi), false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_WIFI);
    /* Bluetooth's: Android 12's permissions of nearby devices, and the Androids' before it. */
    CHECK_INT((int)mg_appx_capabilities(bluetooth, (int)MG_COUNT(bluetooth), false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_NETWORK | MG_APPX_CAP_BLUETOOTH);
    CHECK_INT((int)mg_appx_capabilities(bluetooth_old, (int)MG_COUNT(bluetooth_old), false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_BLUETOOTH);
    /* MODIFY_AUDIO_SETTINGS: voipCall, which a phone asks of a package that routes a call's sound; recording alone asks none. */
    CHECK_INT((int)mg_appx_capabilities(calls, (int)MG_COUNT(calls), false),
              MG_APPX_CAP_PICTURES | MG_APPX_CAP_NETWORK | MG_APPX_CAP_MICROPHONE | MG_APPX_CAP_VOIP);
    CHECK_INT((int)mg_appx_capabilities(calls, 2, false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_NETWORK | MG_APPX_CAP_MICROPHONE);
    /* NFC: proximity, which Windows' ProximityDevice (tags' NDEF messages) wants. */
    CHECK_INT((int)mg_appx_capabilities(nfc, (int)MG_COUNT(nfc), false), MG_APPX_CAP_PICTURES | MG_APPX_CAP_NETWORK | MG_APPX_CAP_NFC);
    m = mg_appx_app_manifest(megler, "com.example.camera", "Camera", NULL, NULL, (int)mg_appx_capabilities(permissions, (int)MG_COUNT(permissions), false),
                             err, sizeof(err));
    CHECK(m != NULL);
    if (!m) return;
    /* Those of its permissions and Megler's own every package needs, in Megler's order, on lines of their own; no comments. */
    CHECK(strstr(m, "  <Capabilities>\r\n    <Capability Name=\"internetClient\" />\r\n    <Capability Name=\"internetClientServer\" />\r\n"
                    "    <Capability Name=\"privateNetworkClientServer\" />\r\n    <uap:Capability Name=\"picturesLibrary\" />\r\n"
                    "    <uap:Capability Name=\"musicLibrary\" />\r\n    <uap3:Capability Name=\"backgroundMediaPlayback\" />\r\n"
                    "    <rescap:Capability Name=\"codeGeneration\" />\r\n    <rescap:Capability Name=\"packageQuery\" />\r\n"
                    "    <rescap:Capability Name=\"extendedBackgroundTaskTime\" />\r\n    <DeviceCapability Name=\"webcam\" />\r\n"
                    "    <DeviceCapability Name=\"bluetooth.rfcomm\">\r\n      <Device Id=\"any\"><Function Type=\"name:serialPort\" /></Device>\r\n"
                    "    </DeviceCapability>\r\n  </Capabilities>\r\n  <Extensions><Extension Category=\"windows.publisherCacheFolders\" />") != NULL);
    /* Nothing it did not ask for, and none of Megler's that no app's package has. */
    CHECK(!strstr(m, "videosLibrary") && !strstr(m, "documentsLibrary") && !strstr(m, "removableStorage") && !strstr(m, "\"chat\"") && !strstr(m, "voipCall") &&
          !strstr(m, "phoneCallHistoryPublic") && !strstr(m, "packageManagement") && !strstr(m, "\"location\"") && !strstr(m, "\"microphone\"") &&
          !strstr(m, "Name=\"bluetooth\"") && !strstr(m, "wiFiControl") && !strstr(m, "proximity") && !strstr(m, "extendedExecutionUnconstrained") &&
          !strstr(m, "The network:") && !strstr(m, "The libraries.") && !strstr(m, "The devices."));
    CHECK(strstr(m, "Name=\"MeglerApp.com.example.camera.") != NULL && strstr(m, "<DisplayName>Camera</DisplayName>") != NULL);
    free(m);
    /* An app of Bluetooth LE (MeshCore's): the bluetooth device capability, in Megler's place for it. */
    m = mg_appx_app_manifest(megler, "com.meshcore.mcoadvanced", "MCO A", NULL, NULL, (int)mg_appx_capabilities(bluetooth, (int)MG_COUNT(bluetooth), false), err,
                             sizeof(err));
    CHECK(m && strstr(m, "    <rescap:Capability Name=\"packageQuery\" />\r\n    <rescap:Capability Name=\"extendedBackgroundTaskTime\" />\r\n    <DeviceCapability Name=\"bluetooth\" />\r\n"
                         "    <DeviceCapability Name=\"bluetooth.rfcomm\">") != NULL && !strstr(m, "DeviceCapability Name=\"webcam\""));
    free(m);
    /* An app that asks Google Play services for the location (Transit's): the location, and wiFiControl in Megler's place for it. */
    m = mg_appx_app_manifest(megler, "com.thetransitapp.droid", "Transit", NULL, NULL, (int)mg_appx_capabilities(transit, (int)MG_COUNT(transit), false), err,
                             sizeof(err));
    CHECK(m && strstr(m, "    <rescap:Capability Name=\"packageQuery\" />\r\n    <rescap:Capability Name=\"extendedBackgroundTaskTime\" />\r\n    <DeviceCapability Name=\"location\" />\r\n"
                         "    <DeviceCapability Name=\"wiFiControl\" />\r\n    <DeviceCapability Name=\"bluetooth.rfcomm\">") != NULL &&
          !strstr(m, "Name=\"bluetooth\""));
    free(m);
    /* An app of calls (imo Lite's): voipCall in Megler's place for it, among the libraries', and the microphone. */
    m = mg_appx_app_manifest(megler, "com.imo.android.imoimlite", "imo Lite", NULL, NULL, (int)mg_appx_capabilities(calls, (int)MG_COUNT(calls), false), err,
                             sizeof(err));
    CHECK(m && strstr(m, "    <uap:Capability Name=\"picturesLibrary\" />\r\n    <uap:Capability Name=\"voipCall\" />\r\n"
                         "    <uap3:Capability Name=\"backgroundMediaPlayback\" />\r\n") != NULL &&
          strstr(m, "    <rescap:Capability Name=\"packageQuery\" />\r\n    <rescap:Capability Name=\"extendedBackgroundTaskTime\" />\r\n    <DeviceCapability Name=\"microphone\" />\r\n") != NULL);
    free(m);
    /* A payment app (Mir Pay's): proximity in Megler's place for it, none of the radios'. */
    m = mg_appx_app_manifest(megler, "ru.nspk.mirpay", "Mir Pay", NULL, NULL, (int)mg_appx_capabilities(nfc, (int)MG_COUNT(nfc), false), err, sizeof(err));
    CHECK(m && strstr(m, "    <rescap:Capability Name=\"packageQuery\" />\r\n    <rescap:Capability Name=\"extendedBackgroundTaskTime\" />\r\n    <DeviceCapability Name=\"proximity\" />\r\n"
                         "    <DeviceCapability Name=\"bluetooth.rfcomm\">") != NULL &&
          !strstr(m, "wiFiControl") && !strstr(m, "Name=\"bluetooth\""));
    free(m);
    /* An app that asks for nothing Windows guards: the pictures library and Megler's own alone, no network. */
    m = mg_appx_app_manifest(megler, "com.example.calculator", "Calculator", NULL, NULL, (int)mg_appx_capabilities(NULL, 0, false), err, sizeof(err));
    CHECK(m && strstr(m, "  <Capabilities>\r\n    <uap:Capability Name=\"picturesLibrary\" />\r\n    <uap3:Capability Name=\"backgroundMediaPlayback\" />\r\n") &&
          !strstr(m, "internetClient") && !strstr(m, "DeviceCapability Name=\"webcam\""));
    free(m);
    /* A block that does not end is no manifest to make one from. */
    CHECK(mg_appx_app_manifest("<Identity Name=\"M\" /><mp:PhoneIdentity PhoneProductId=\"x\" /><DisplayName>M</DisplayName>"
                               "<uap:VisualElements DisplayName=\"M\"><uap:DefaultTile ShortName=\"M\"/><Capabilities><Capability Name=\"x\" />",
                               "com.example", "x", NULL, NULL, 0, err, sizeof(err)) == NULL && strstr(err, "capabilities") != NULL);
}

/* resources.pri made for another name (core/src/appx/mg_appx_pri.c): a file of the same shape -- the name twice in UTF-16,
   a schema whose checksum is the CRC-32 of the name twice, lower-cased, followed by the rest -- renamed, has the checksum a
   CRC of the new data has. */
static void put_utf16(u8 *out, const char *s, bool lower_case)
{
    for (; *s; s++, out += 2) {
        char c = *s;
        if (lower_case && c >= 'A' && c <= 'Z') c = (char)(c + 32);
        out[0] = (u8)c;
        out[1] = 0;
    }
}

/* Material You's palettes of a seed (megler_palette_tone, core/src/run/mg_palette.c): what Android's framework gives as its system
   colours. Material 3's baseline scheme is made of the seed #6750A4, and its colours are these; a channel may be one off, as a
   bit of the floating point may round another way. */
static void check_tone(uint32_t seed, int palette, int tone, uint32_t want)
{
    const uint32_t got = megler_palette_tone(seed, palette, tone);
    bool near = true;
    int shift;
    for (shift = 0; shift < 32; shift += 8) near = near && abs((int)((got >> shift) & 0xFF) - (int)((want >> shift) & 0xFF)) <= 1;
    if (!near) say("  palette %d at tone %d of #%08X is #%08X, not #%08X", palette, tone, (unsigned)seed, (unsigned)got, (unsigned)want);
    CHECK(near);
}

static void test_palette(void)
{
    say("Material You's palettes made from a seed colour, in HCT");
    check_tone(0xFF6750A4u, MEGLER_PALETTE_ACCENT1, 40, 0xFF6750A4u);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_ACCENT1, 80, 0xFFD0BCFFu);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_ACCENT1, 90, 0xFFEADDFFu);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_ACCENT1, 10, 0xFF21005Du);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_ACCENT2, 40, 0xFF625B71u);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_ACCENT2, 90, 0xFFE8DEF8u);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_ACCENT3, 40, 0xFF7D5260u);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_NEUTRAL1, 99, 0xFFFFFBFEu);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_NEUTRAL1, 10, 0xFF1C1B1Fu);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_NEUTRAL2, 30, 0xFF49454Fu);
    check_tone(0xFF6750A4u, MEGLER_PALETTE_ERROR, 40, 0xFFBA1B1Bu);
    /* A blue seed stays blue (CIE LCh, used before, made it violet); and Windows' cobalt. */
    check_tone(0xFF0000FFu, MEGLER_PALETTE_ACCENT1, 80, 0xFFBDC2FFu);
    check_tone(0xFF0063B1u, MEGLER_PALETTE_ACCENT1, 40, 0xFF005FADu);
    check_tone(0xFF0063B1u, MEGLER_PALETTE_ACCENT1, 0, 0xFF000000u);
    check_tone(0xFF0063B1u, MEGLER_PALETTE_ACCENT1, 100, 0xFFFFFFFFu);
    CHECK(megler_palette_tone(0xFF0063B1u, 6, 50) == 0);
}

static void test_appx_pri(void)
{
    static const char placeholder[] = "MeglerApp.00000000000000000000000000000000000000Xy";
    static const char name[] = "MeglerApp.com.ghisler.android.TotalCommander.1a2b3";
    static const char rest1[] = "between the two", rest2[] = "and all the schema's names after the second, a few hundred bytes of them";
    u8 file[600], out[600], data[400];
    size_t n = strlen(placeholder), dn;
    u32 sum, want;
    char err[160];
    say("an app's own package: its resources.pri from one made for a placeholder");
    CHECK_INT((int)strlen(name), (int)n);
    memset(file, 0x5a, sizeof(file));
    memcpy(file + 40, "[def_hnamesx]  ", 16);
    put_utf16(file + 100, placeholder, false);
    put_utf16(file + 300, placeholder, false);
    /* The checksum data: the name, rest1, the name, rest2, as the schema's (lower-cased, UTF-16). */
#define DATA(s)                                                                                                  \
    do {                                                                                                         \
        dn = 0;                                                                                                  \
        put_utf16(data, s, true);                                                                                \
        dn += 2 * n;                                                                                             \
        memcpy(data + dn, rest1, sizeof(rest1));                                                                 \
        dn += sizeof(rest1);                                                                                     \
        put_utf16(data + dn, s, true);                                                                           \
        dn += 2 * n;                                                                                             \
        memcpy(data + dn, rest2, sizeof(rest2));                                                                 \
        dn += sizeof(rest2);                                                                                     \
    } while (0)
    DATA(placeholder);
    sum = (u32)crc32(0, data, (uInt)dn);
    memcpy(file + 64, &sum, 4);
    CHECK(mg_appx_pri_rename(file, sizeof(file), placeholder, (u32)sizeof(rest2), (u32)(sizeof(rest1) + 2 * n + sizeof(rest2)), name, out,
                             err, sizeof(err)));
    DATA(name);
    want = (u32)crc32(0, data, (uInt)dn);
#undef DATA
    memcpy(&sum, out + 64, 4);
    CHECK(sum == want);
    {
        u8 n16[128];
        put_utf16(n16, name, false);
        CHECK(!memcmp(out + 100, n16, 2 * n) && !memcmp(out + 300, n16, 2 * n));
    }
    CHECK(!mg_appx_pri_rename(file, sizeof(file), placeholder, 1, 2, "MeglerApp.short", out, err, sizeof(err)));
}

/* st_mode of bionic's struct stat, where each ABI has it. */
static u32 guest_stat_mode(const void *st)
{
    u32 mode;
    memcpy(&mode, (const u8 *)st + (MG_ARCH_X86_64 ? 24 : 16), 4);
    return mode;
}

/* st_uid and st_gid where each ABI's struct stat64 puts them (the layout in bionic/mg_libc_io.c): after st_mode. */
static u32 guest_stat_uid(const void *st)
{
    u32 uid;
    memcpy(&uid, (const u8 *)st + (MG_ARCH_X86_64 ? 28 : 24), 4);
    return uid;
}
static u32 guest_stat_gid(const void *st)
{
    u32 gid;
    memcpy(&gid, (const u8 *)st + (MG_ARCH_X86_64 ? 32 : 28), 4);
    return gid;
}

/* search.h's callbacks for test_libc_odds: ints compared, a walk's order noted, the keys handed back counted. */
static int by_int_key(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return x < y ? -1 : x > y;
}
static char g_walked[64];
static int g_walk_depth, g_keys_freed;
static void note_walk(const void *node, int visit, int level)
{
    size_t n = strlen(g_walked);
    /* In order: a node at its postorder visit (1) or as a leaf (3). */
    if ((visit == 1 || visit == 3) && n + 3 < sizeof(g_walked)) snprintf(g_walked + n, sizeof(g_walked) - n, "%d,", **(int *const *)node);
    if (level > g_walk_depth) g_walk_depth = level;
}
static void key_freed(void *key)
{
    (void)key;
    g_keys_freed++;
}

/*
 * strlen and strcmp as the app's code has them (bionic/mg_libc_str.c: sixteen bytes at a time on 32-bit ARM): at every
 * alignment, of lengths up to and past four times sixteen, with bytes above 127, and at the very end of a page whose next
 * may not be read.
 */
static void test_guest_strings(void)
{
    typedef size_t (*len_fn)(const char *);
    typedef int (*cmp_fn)(const char *, const char *);
    len_fn len_ = (len_fn)mg_bionic_find("strlen");
    cmp_fn cmp_ = (cmp_fn)mg_bionic_find("strcmp");
    enum { PAGE = MG_PAGE, MOST = 70 };
    u8 *pages, *a, *b;
    int off, n, k, wrong = 0;
    say("strings: strlen and strcmp at every alignment, to a page's end");
    CHECK(len_ && cmp_);
    pages = (u8 *)mg_mem_reserve(16 * PAGE);
    CHECK(pages != NULL);
    if (!len_ || !cmp_ || !pages) return;
    /* Two pages to use, each with one after it that may not be read. */
    CHECK(mg_mem_commit(pages, PAGE, MG_PROT_RW) && mg_mem_commit(pages + 8 * PAGE, PAGE, MG_PROT_RW));
    a = pages;
    b = pages + 8 * PAGE;
    memset(a, 'x', PAGE);
    memset(b, 'x', PAGE);
    /* In the middle of a page, at each alignment; and ending with the page. */
    for (off = 0; off < 33; off++) {
        for (n = 0; n <= MOST; n++) {
            char *s = (char *)a + 512 + off, *t = (char *)b + 512 + (off * 7) % 32, *e = (char *)a + PAGE - 1 - n, *g = (char *)b + PAGE - 1 - n;
            for (k = 0; k < n; k++) s[k] = t[k] = (char)(1 + (k * 37 + off) % 255);
            s[n] = t[n] = 0;
            if (len_(s) != (size_t)n || cmp_(s, t) != 0) wrong++;
            /* A byte of one other than the other's: the first such says which is the greater, as unsigned. */
            for (k = 0; k < n; k += 1 + n / 9) {
                const char was = t[k];
                t[k] = (char)(was ^ 0x80);
                if (!t[k]) t[k] = 1;
                if (t[k] != was && ((cmp_(s, t) < 0) != ((u8)s[k] < (u8)t[k]) || (cmp_(t, s) < 0) != ((u8)t[k] < (u8)s[k]) || !cmp_(s, t))) wrong++;
                t[k] = was;
            }
            /* One the beginning of the other. */
            if (n) {
                t[n - 1] = 0;
                if (cmp_(s, t) <= 0 || cmp_(t, s) >= 0) wrong++;
                t[n - 1] = s[n - 1];
            }
            memset(s, 'x', (size_t)n + 1);
            memset(t, 'x', (size_t)n + 1);
            /* The last byte of the page its end: nothing of the next page read. */
            for (k = 0; k < n; k++) e[k] = g[k] = (char)('a' + k % 26);
            e[n] = g[n] = 0;
            if (len_(e) != (size_t)n || cmp_(e, g) != 0 || cmp_(g, e) != 0) wrong++;
            memcpy(s, e, (size_t)n + 1);
            if (cmp_(s, g) != 0 || cmp_(g, s) != 0) wrong++;
            memset(s, 'x', (size_t)n + 1);
            memset(e, 'x', (size_t)n + 1);
            memset(g, 'x', (size_t)n + 1);
        }
    }
    say("  33 alignments of 0 to %d bytes: %d wrong", (int)MOST, wrong);
    CHECK(wrong == 0);
    mg_mem_release(pages, 16 * PAGE);
}

static void test_libc_odds(void)
{
    const u32 *size = (const u32 *)mg_bionic_find("__page_size"), *shift = (const u32 *)mg_bionic_find("__page_shift");
    say("libc's page size as data, setpgrp, ptrace, the ids' setters, res_search, and malloc's alignment");
    CHECK(size && *size == 4096 && shift && *shift == 12);
    /* Android 11's pthread_cond_clockwait (Microsoft Word's libmso20android.so imports it, issue #47): a deadline on either
       clock is waited for -- the stub came back at once -- and another clock is EINVAL. */
    {
        typedef int (*clockwait_fn)(volatile i32 *, volatile i32 *, int, const g_timespec *);
        typedef int (*mutex_fn)(volatile i32 *);
        clockwait_fn clockwait = (clockwait_fn)mg_bionic_find("pthread_cond_clockwait");
        mutex_fn lock = (mutex_fn)mg_bionic_find("pthread_mutex_lock"), unlock = (mutex_fn)mg_bionic_find("pthread_mutex_unlock");
        volatile i32 cond[12] = { 0 }, mutex[10] = { 0 };
        g_timespec at;
        u64 deadline = mg_time_monotonic_ns() + 30000000ull, t0;
        CHECK(clockwait && lock && unlock);
        if (clockwait && lock && unlock) {
            at.tv_sec = (gtime)(deadline / 1000000000ull);
            at.tv_nsec = (glong)(deadline % 1000000000ull);
            lock(mutex);
            t0 = mg_time_monotonic_ns();
            CHECK_INT(clockwait(cond, mutex, 1, &at), 110);
            CHECK(mg_time_monotonic_ns() - t0 >= 20000000ull);
            CHECK_INT(clockwait(cond, mutex, 7, &at), 22);
            deadline = mg_time_realtime_ns() - 1000000000ull;
            at.tv_sec = (gtime)(deadline / 1000000000ull);
            at.tv_nsec = (glong)(deadline % 1000000000ull);
            CHECK_INT(clockwait(cond, mutex, 0, &at), 110);
            CHECK_INT(unlock(mutex), 0);
        }
    }
    CHECK(mg_bionic_find("setpgrp") != NULL && mg_bionic_find("ptrace") != NULL);
    /* What Go's syscall and net packages link (WhatsApp's libgojni.so): there, and a DNS query by res_search refused. */
    CHECK(mg_bionic_find("setresuid") && mg_bionic_find("setresgid") && mg_bionic_find("setgroups") && mg_bionic_find("res_search"));
    /* What .NET's runtime asks as it starts (issue #45): getgroups, the app's own group; CPU_ALLOC's set, whole words of
       bits, filled by sched_getaffinity and counted, and CPU_FREE. */
    {
        typedef int (*groups_fn)(int, u32 *);
        typedef void *(*alloc_fn)(size_t);
        typedef void (*free_fn)(void *);
        typedef int (*affinity_fn)(int, size_t, void *);
        typedef int (*count_fn)(size_t, const void *);
        groups_fn groups = (groups_fn)mg_bionic_find("getgroups");
        alloc_fn alloc = (alloc_fn)mg_bionic_find("__sched_cpualloc");
        free_fn release = (free_fn)mg_bionic_find("__sched_cpufree");
        affinity_fn affinity = (affinity_fn)mg_bionic_find("sched_getaffinity");
        count_fn count = (count_fn)mg_bionic_find("__sched_cpucount");
        u32 list[4] = { 0, 0, 0, 0 };
        CHECK(groups && groups(0, NULL) == 1 && groups(4, list) == 1 && list[0] == 10100 && groups(-1, list) == -1);
        CHECK(alloc && release && affinity && count);
        if (alloc && release && affinity && count) {
            const size_t bytes = (1024 + 8 * sizeof(void *) - 1) / (8 * sizeof(void *)) * sizeof(void *);
            void *set = alloc(1024);
            CHECK(set != NULL);
            if (set) {
                memset(set, 0, bytes);
                CHECK(affinity(0, bytes, set) == 0 && count(bytes, set) >= 1);
                release(set);
            }
        }
    }
    if (mg_bionic_find("res_search")) {
        u8 answer[64];
        CHECK(MG_GFN(int (*)(const char *, int, int, u8 *, int), (mg_addr)mg_bionic_find("res_search"))("example.com", 1, 16, answer, 64) == -1);
    }
    /* getrlimit64's limits are 64-bit: the limit on descriptors, and an unlimited one (RLIMIT_AS) as RLIM64_INFINITY. */
    {
        typedef int (*rlimit64_fn)(int, u64 *);
        rlimit64_fn get64 = (rlimit64_fn)mg_bionic_find("getrlimit64");
        u64 lim[2] = { 7, 7 };
        CHECK(get64 && get64(7, lim) == 0 && lim[0] == 1024 && lim[1] == 1024);
        CHECK(get64 && get64(9, lim) == 0 && lim[0] == ~(u64)0 && lim[1] == ~(u64)0);
    }
    /*
     * And into a page the app made read-only, getrlimit and getrlimit64 fail with EFAULT and write nothing, as the kernel's
     * copy_to_user refuses: Chromium asks so whether its protected memory is read-only (base::AssertMemoryIsReadOnly, Chrome
     * 158's first tab), and the layer wrote there and faulted. Writable again, they answer.
     */
    {
        typedef int (*rlimit_fn)(int, void *);
        typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
        typedef int (*mprotect_fn)(void *, size_t, int);
        typedef int (*munmap_fn)(void *, size_t);
        typedef int *(*errno_fn)(void);
        rlimit_fn get = (rlimit_fn)mg_bionic_find("getrlimit"), get64 = (rlimit_fn)mg_bionic_find("getrlimit64");
        mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
        mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
        munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        u8 *page = mmap_ ? (u8 *)mmap_(NULL, 4096, 3, 0x22, -1, 0) : NULL;
        CHECK(get && get64 && mprotect_ && munmap_ && errno_ && page && page != (u8 *)-1);
        if (get && get64 && mprotect_ && munmap_ && errno_ && page && page != (u8 *)-1) {
            memset(page, 0x5A, 4096);
            CHECK(mprotect_(page, 4096, 1) == 0);
            *errno_() = 0;
            CHECK(get(6, page) == -1 && *errno_() == 14);
            *errno_() = 0;
            CHECK(get64(6, page + 64) == -1 && *errno_() == 14);
            CHECK(page[0] == 0x5A && page[64] == 0x5A && page[4095] == 0x5A);
            CHECK(mprotect_(page, 4096, 3) == 0 && get(7, page) == 0 && ((u32 *)page)[0] == 1024);
            munmap_(page, 4096);
        }
    }
    /*
     * getauxval: what every Linux process's vector has -- AT_EXECFN, the path it was started from, an app's its zygote's (it was
     * zero: a string read through null), the clock's ticks, the app's ids -- and zero with ENOENT for what it has not. And the
     * process's executable through realpath is what readlink says it links to; lstat, by either of its names and as fstatat
     * told not to follow, says a link of it, under the process's number too (it said there was no such file, and Dart's
     * runtime, which asks before it reads the link, copied 4 GB: LocalSend), and a file is no link.
     */
    {
        typedef unsigned long (*auxval_fn)(unsigned long);
        typedef char *(*realpath_fn)(const char *, char *);
        typedef int (*lstat_fn)(const char *, void *);
        typedef int (*fstatat_fn)(int, const char *, void *, int);
        typedef long (*readlink_fn)(const char *, char *, size_t);
        auxval_fn aux = (auxval_fn)mg_bionic_find("getauxval");
        realpath_fn real = (realpath_fn)mg_bionic_find("realpath");
        lstat_fn lstat_ = (lstat_fn)mg_bionic_find("lstat"), lstat64_ = (lstat_fn)mg_bionic_find("lstat64");
        fstatat_fn fstatat_ = (fstatat_fn)mg_bionic_find("fstatat64");
        readlink_fn readlink_ = (readlink_fn)mg_bionic_find("readlink");
        const char *exe = MG_GUEST_LP64 ? "/system/bin/app_process64" : "/system/bin/app_process32";
        static char path[4096];
        u32 st[64];
        CHECK(lstat_ && lstat64_ && fstatat_ && readlink_);
        if (lstat_ && lstat64_ && fstatat_ && readlink_) {
            memset(st, 0, sizeof(st));
            CHECK(lstat64_("/proc/self/exe", st) == 0 && guest_stat_mode(st) == (0120000u | 0777));
            memset(st, 0, sizeof(st));
            CHECK(lstat_("/proc/4242/exe", st) == 0 && (guest_stat_mode(st) & 0170000u) == 0120000u);
            memset(st, 0, sizeof(st));
            CHECK(fstatat_(-100, "/proc/self/exe", st, 0x100 /* AT_SYMLINK_NOFOLLOW */) == 0 && (guest_stat_mode(st) & 0170000u) == 0120000u);
            memset(path, 0, sizeof(path));
            CHECK(readlink_("/proc/4242/exe", path, sizeof(path) - 1) == (long)strlen(exe) && !strcmp(path, exe));
            memset(st, 0, sizeof(st));
            CHECK(lstat64_("/proc/cpuinfo", st) == 0 && (guest_stat_mode(st) & 0170000u) == 0100000u);
            CHECK(lstat64_("/proc/self/no-such-link", st) == -1);
        }
        CHECK(aux && aux(31) != 0 && aux(17) == 100 && aux(11) == 10100 && aux(14) == 10100);
        /* (A string's address fits an unsigned long where the guest's ABI is the host's: not in MSVC's x64 build.) */
        if (aux && sizeof(unsigned long) == sizeof(void *)) CHECK(!strcmp((const char *)(mg_addr)aux(31), exe));
        *mg_errno_ptr() = 0;
        CHECK(aux && aux(9999) == 0 && *mg_errno_ptr() == GE_NOENT);
        CHECK(real && real("/proc/self/exe", path) == path && !strcmp(path, exe));
    }
    /* The environment Android's init gives every process, as an app has it: its storage's root and the rest beside the data and the root. */
    {
        typedef char *(*getenv_fn)(const char *);
        getenv_fn env = (getenv_fn)mg_bionic_find("getenv");
        const char *storage = env ? env("ANDROID_STORAGE") : NULL, *assets = env ? env("ANDROID_ASSETS") : NULL, *data = env ? env("ANDROID_DATA") : NULL;
        CHECK(storage && !strcmp(storage, "/storage") && assets && !strcmp(assets, "/system/app") && data && !strcmp(data, "/data"));
        CHECK(env && env("ASEC_MOUNTPOINT") && env("ANDROID_BOOTLOGO") && env("ANDROID_ROOT") && env("EXTERNAL_STORAGE"));
#ifdef MG_WP81
        CHECK(env && env("BOOTCLASSPATH") && strstr(env("BOOTCLASSPATH"), "/system/framework/core-oj.jar"));
#else
        CHECK(env && !env("BOOTCLASSPATH"));
#endif
    }
    /* bionic's exec family, all of it there and failing with ENOSYS, no program being started here: WhatsApp's libessential.so
       imports execle, which was not provided (0.1.0.734). */
    {
        static const char *const execs[] = { "execl", "execle", "execlp", "execv", "execve", "execvp", "execvpe", "fexecve" };
        size_t k;
        for (k = 0; k < MG_COUNT(execs); k++) {
            typedef int (*exec_fn)(void);
            exec_fn f = (exec_fn)mg_bionic_find(execs[k]);
            CHECK(f != NULL);
            if (!f) continue;
            *mg_errno_ptr() = 0;
            CHECK(f() == -1 && *mg_errno_ptr() == GE_NOSYS);
        }
        /* posix_spawn and posix_spawnp answer the error rather than set errno, and write no child's pid: Chrome's crashpad imports them. */
        for (k = 0; k < 2; k++) {
            typedef int (*spawn_fn)(int *, const char *, const void *, const void *, char *const *, char *const *);
            spawn_fn f = (spawn_fn)mg_bionic_find(k ? "posix_spawnp" : "posix_spawn");
            char *argv[] = { (char *)"sh", NULL };
            int pid = 12345;
            CHECK(f != NULL);
            if (!f) continue;
            *mg_errno_ptr() = 0;
            CHECK(f(&pid, k ? "sh" : "/system/bin/sh", NULL, NULL, argv, argv + 1) == GE_NOSYS && pid == 12345 && *mg_errno_ptr() == 0);
        }
    }
    /*
     * malloc's blocks at bionic's alignment, 16 bytes but on 32-bit ARM 8 (x86-64's SSE stores fault on less: exteraGram's
     * libtmessages), through calloc and realloc too, the contents kept; memalign's at theirs. And of jemalloc's sizes, a
     * multiple of that and at least one, all of it the block's to write: malloc(0) too (MaxVibe's libqrcode.so writes a byte
     * into one, and Windows' heap was corrupted on x64 when that byte was past the host's block).
     */
    {
        typedef void *(*malloc_fn)(size_t);
        typedef void *(*calloc_fn)(size_t, size_t);
        typedef void *(*realloc_fn)(void *, size_t);
        typedef void *(*memalign_fn)(size_t, size_t);
        typedef void (*free_fn)(void *);
        typedef size_t (*usable_fn)(const void *);
        malloc_fn gmalloc = (malloc_fn)mg_bionic_find("malloc");
        calloc_fn gcalloc = (calloc_fn)mg_bionic_find("calloc");
        realloc_fn grealloc = (realloc_fn)mg_bionic_find("realloc");
        memalign_fn gmemalign = (memalign_fn)mg_bionic_find("memalign");
        free_fn gfree = (free_fn)mg_bionic_find("free");
        usable_fn gusable = (usable_fn)mg_bionic_find("malloc_usable_size");
        mg_addr align = MG_ARCH_ARM32 ? 8 : 16, odd = 0;
        size_t sizes[6] = { 1, 8, 24, 40, 4000, 100000 };
        int i;
        CHECK(gmalloc && gcalloc && grealloc && gmemalign && gfree && gusable);
        if (gmalloc && gcalloc && grealloc && gmemalign && gfree && gusable) {
            for (i = 0; i < 6; i++) {
                u8 *m = (u8 *)gmalloc(sizes[i]), *c = (u8 *)gcalloc(sizes[i], 1), *a = (u8 *)gmemalign(64, sizes[i]);
                odd |= ((mg_addr)m | (mg_addr)c) & (align - 1);
                odd |= (mg_addr)a & 63;
                CHECK(m && c && a && gusable(m) == MG_ALIGN_UP(sizes[i], (size_t)align) && c[sizes[i] - 1] == 0);
                if (m) {
                    memset(m, 0x5A, gusable(m));
                    m = (u8 *)grealloc(m, sizes[i] * 3);
                    CHECK(m && m[0] == 0x5A && m[sizes[i] - 1] == 0x5A);
                    odd |= (mg_addr)m & (align - 1);
                }
                if (a) {
                    a[0] = 7;
                    a = (u8 *)grealloc(a, sizes[i] + 100);
                    CHECK(a && a[0] == 7);
                    odd |= (mg_addr)a & (align - 1);
                }
                gfree(m);
                gfree(c);
                gfree(a);
            }
            CHECK(odd == 0);
            {
                /* memalign's big block at 64 whatever smaller alignment it asks for, as malloc's of its size is. */
                u8 *a16 = (u8 *)gmemalign(16, 300), *a32 = (u8 *)gmemalign(32, 4000), *a8 = (u8 *)gmemalign(8, 256);
                CHECK(a16 && a32 && a8 && ((mg_addr)a16 & 63) == 0 && ((mg_addr)a32 & 63) == 0 && ((mg_addr)a8 & 63) == 0);
                CHECK(a16 && gusable(a16) == MG_ALIGN_UP(300, (size_t)align) && a32 && gusable(a32) == 4000);
                gfree(a16);
                gfree(a32);
                gfree(a8);
            }
            {
                /* A big block (256 bytes or more) at 64, as jemalloc's runs and pages leave it -- Geekbench 5's zlib loads
                   its 64 KB hash table with an aligned NEON load -- through calloc, and through realloc's every turn: small
                   to big, bigger, smaller, small again, its contents kept each time. */
                size_t steps[5] = { 40, 300, 65536, 1000, 24 };
                u8 *b = (u8 *)gmalloc(65536), *z = (u8 *)gcalloc(65536, 1), *r = NULL;
                size_t was = 0, k;
                bool kept = true, zeroed = true;
                CHECK(b && z && ((mg_addr)b & 63) == 0 && ((mg_addr)z & 63) == 0);
                for (k = 0; z && k < 65536; k++) zeroed &= z[k] == 0;
                CHECK(zeroed);
                for (i = 0; i < 5; i++) {
                    size_t keep = was < steps[i] ? was : steps[i];
                    r = (u8 *)grealloc(r, steps[i]);
                    CHECK(r != NULL);
                    if (!r) break;
                    for (k = 0; k < keep; k++) kept &= r[k] == (u8)(k * 7 + 1);
                    for (k = 0; k < steps[i]; k++) r[k] = (u8)(k * 7 + 1);
                    if (steps[i] >= 256) CHECK(((mg_addr)r & 63) == 0);
                    else CHECK(((mg_addr)r & (align - 1)) == 0);
                    was = steps[i];
                }
                CHECK(kept);
                gfree(b);
                gfree(z);
                gfree(r);
            }
            for (i = 0; i < 64; i++) {
                u8 *z = (u8 *)gmalloc(0);
                CHECK(z && gusable(z) == (size_t)align);
                if (z) memset(z, 0, gusable(z));
                gfree(z);
            }
        }
    }
    /*
     * search.h's tree, list and queue, and the 48-bit generator's array forms, which VLC's libvlc.so imports (KMPlayer
     * ended at its start, issue #28): keys added once and found, the node's first word the key, a walk in order with the
     * depths, one deleted from the middle and the root, the rest destroyed with each key handed back; lfind, lsearch
     * adding at the end; insque and remque; erand48, nrand48 and jrand48 on the caller's state as drand48 steps its own.
     */
    {
        typedef int (*cmp_fn)(const void *, const void *);
        typedef void *(*tsearch_fn)(const void *, void **, cmp_fn);
        typedef void (*twalk_fn)(const void *, void (*)(const void *, int, int));
        typedef void (*tdestroy_fn)(void *, void (*)(void *));
        typedef void *(*lfind_fn)(const void *, void *, size_t *, size_t, cmp_fn);
        typedef void (*insque_fn)(void *, void *);
        typedef void (*remque_fn)(void *);
        typedef long (*rand48_fn)(unsigned short *);
        typedef void (*srand48_fn)(long);
        typedef long (*lrand48_fn)(void);
        tsearch_fn tsearch_ = (tsearch_fn)mg_bionic_find("tsearch"), tfind_ = (tsearch_fn)mg_bionic_find("tfind");
        tsearch_fn tdelete_ = (tsearch_fn)mg_bionic_find("tdelete");
        twalk_fn twalk_ = (twalk_fn)mg_bionic_find("twalk");
        tdestroy_fn tdestroy_ = (tdestroy_fn)mg_bionic_find("tdestroy");
        lfind_fn lfind_ = (lfind_fn)mg_bionic_find("lfind"), lsearch_ = (lfind_fn)mg_bionic_find("lsearch");
        insque_fn insque_ = (insque_fn)mg_bionic_find("insque");
        remque_fn remque_ = (remque_fn)mg_bionic_find("remque");
        rand48_fn nrand48_ = (rand48_fn)mg_bionic_find("nrand48"), jrand48_ = (rand48_fn)mg_bionic_find("jrand48");
        srand48_fn srand48_ = (srand48_fn)mg_bionic_find("srand48");
        lrand48_fn lrand48_ = (lrand48_fn)mg_bionic_find("lrand48"), mrand48_ = (lrand48_fn)mg_bionic_find("mrand48");
        static int keys[] = { 50, 30, 70, 20, 40, 60, 80, 30 };
        int probe = 40, absent = 45, i, list[8] = { 5, 6, 7 }, add = 9;
        size_t count = 3;
        void *root = NULL, *node;
        struct q { struct q *next, *prev; } a, b, c;
        say("search.h: tsearch, tfind, tdelete, twalk, tdestroy, lfind, lsearch, insque, remque; erand48's kin on the caller's state");
        CHECK(tsearch_ && tfind_ && tdelete_ && twalk_ && tdestroy_ && lfind_ && lsearch_ && insque_ && remque_ && mg_bionic_find("erand48")
              && nrand48_ && jrand48_ && srand48_ && lrand48_ && mrand48_ && mg_bionic_find("seed48") && mg_bionic_find("lcong48"));
        if (tsearch_ && tfind_ && tdelete_ && twalk_ && tdestroy_ && lfind_ && lsearch_ && insque_ && remque_ && nrand48_ && jrand48_
            && srand48_ && lrand48_ && mrand48_) {
            for (i = 0; i < 8; i++) {
                node = tsearch_(&keys[i], &root, by_int_key);
                /* The second 30 finds the first's node. */
                CHECK(node && *(int **)node == (i == 7 ? &keys[1] : &keys[i]));
            }
            node = tfind_(&probe, &root, by_int_key);
            CHECK(node && *(int **)node == &keys[4] && !tfind_(&absent, &root, by_int_key) && !tfind_(&probe, NULL, by_int_key));
            g_walked[0] = 0;
            g_walk_depth = 0;
            twalk_(root, note_walk);
            CHECK(!strcmp(g_walked, "20,30,40,50,60,70,80,") && g_walk_depth == 2);
            /* 30 (two children) and then 50, the root: what is left still in order, each found. */
            CHECK(tdelete_(&keys[1], &root, by_int_key) != NULL && !tfind_(&keys[1], &root, by_int_key));
            CHECK(tdelete_(&keys[0], &root, by_int_key) != NULL && root && !tdelete_(&absent, &root, by_int_key));
            g_walked[0] = 0;
            twalk_(root, note_walk);
            CHECK(!strcmp(g_walked, "20,40,60,70,80,"));
            g_keys_freed = 0;
            tdestroy_(root, key_freed);
            CHECK(g_keys_freed == 5);
            CHECK(lfind_(&list[1], list, &count, sizeof(int), by_int_key) == &list[1] && !lfind_(&add, list, &count, sizeof(int), by_int_key) && count == 3);
            CHECK(lsearch_(&add, list, &count, sizeof(int), by_int_key) == &list[3] && count == 4 && list[3] == 9);
            CHECK(lsearch_(&list[0], list, &count, sizeof(int), by_int_key) == &list[0] && count == 4);
            insque_(&a, NULL);
            insque_(&c, &a);
            insque_(&b, &a);
            CHECK(a.next == &b && b.next == &c && c.prev == &b && b.prev == &a && !c.next && !a.prev);
            remque_(&b);
            CHECK(a.next == &c && c.prev == &a);
            {
                /* srand48(7) makes the state {0x330E, 7, 0}: the same three shorts stepped by nrand48 and jrand48 give lrand48's and mrand48's. */
                unsigned short x[3] = { 0x330E, 7, 0 }, y[3] = { 0x330E, 7, 0 };
                long n1, n2, j1;
                srand48_(7);
                n1 = lrand48_();
                n2 = mrand48_();
                CHECK(nrand48_(x) == n1 && jrand48_(x) == n2 && n1 >= 0);
                j1 = jrand48_(y);
                CHECK(((u32)j1 >> 1) == (u32)n1 && (x[0] != y[0] || x[1] != y[1]));
            }
            {
                /* tempnam: a name with the prefix and ten characters after it, in memory the app frees. */
                typedef char *(*tempnam_fn)(const char *, const char *);
                tempnam_fn tempnam_ = (tempnam_fn)mg_bionic_find("tempnam");
                char *t = tempnam_ ? tempnam_("/data/local/tmp", "vlc") : NULL;
                CHECK(t && strstr(t, "/vlc") && strlen(strstr(t, "/vlc")) == 14);
                if (t) mg_g_free(t);
            }
        }
    }
    /*
     * The pseudo-terminals as bionic's over a system with no /dev/ptmx (no program is started here to be on a terminal's other
     * end): posix_openpt fails with ENOENT, grantpt does nothing, unlockpt and ptsname_r say a descriptor is no master's,
     * ENOTTY -- not the loader's stubs' 0, which gave Pebrel's terminal descriptor 0 for its master (issue #30).
     */
    {
        typedef int (*fd_fn)(int);
        typedef int (*ptsname_r_fn)(int, char *, size_t);
        typedef int *(*errno_fn)(void);
        fd_fn openpt = (fd_fn)mg_bionic_find("posix_openpt"), grantpt_ = (fd_fn)mg_bionic_find("grantpt"), unlockpt_ = (fd_fn)mg_bionic_find("unlockpt");
        fd_fn dup_ = (fd_fn)mg_bionic_find("dup"), close_ = (fd_fn)mg_bionic_find("close");
        ptsname_r_fn ptsname_r_ = (ptsname_r_fn)mg_bionic_find("ptsname_r");
        errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
        char name[32];
        int fd;
        say("posix_openpt, grantpt, unlockpt, ptsname_r: no /dev/ptmx, and no descriptor a terminal's master");
        CHECK(openpt && grantpt_ && unlockpt_ && ptsname_r_ && dup_ && close_ && errno_ && mg_bionic_find("openpty") && mg_bionic_find("ptsname"));
        if (openpt && grantpt_ && unlockpt_ && ptsname_r_ && dup_ && close_ && errno_) {
            CHECK(openpt(2) == -1 && *errno_() == 2);
            fd = dup_(1);
            CHECK(fd >= 0 && grantpt_(fd) == 0 && unlockpt_(fd) == -1 && *errno_() == 25 && ptsname_r_(fd, name, sizeof(name)) == 25);
            if (fd >= 0) close_(fd);
            CHECK(unlockpt_(999) == -1 && *errno_() == 9);
        }
    }
}

/* ------------------------------------------------------------------ malloc across threads
 *
 * How many malloc-and-free pairs threads make together, the guest's malloc's and the host's own under it: Geekbench 5's
 * multi-core workloads, threads of C++ that allocate and free all the time, scaled worse on the HP Elite x3 than Android
 * did on the same phone (690).
 */
typedef void *(*bench_malloc_fn)(size_t);
typedef void (*bench_free_fn)(void *);

typedef struct malloc_racer {
    bench_malloc_fn m;
    bench_free_fn f;
    int pattern;                       /* MALLOC_MIXED, MALLOC_SMALL or MALLOC_PAIRS */
    volatile i32 *state;               /* 0 wait, 1 run, 2 stop */
    u32 seed;
    u64 pairs;
} malloc_racer;

enum { MALLOC_MIXED, MALLOC_SMALL, MALLOC_PAIRS };
#define RACER_SLOTS 1024

static u32 racer_next(u32 *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

/* Sizes as a C++ program's: most of a few dozen bytes, some of a few kilobytes, a few of tens of kilobytes (none `small`). */
static size_t racer_size(u32 *s, bool small)
{
    u32 r = racer_next(s) % 100;
    if (r < 80) return 8 + racer_next(s) % 248;
    if (r < 95 || small) return 256 + racer_next(s) % 3840;
    return 4096 + racer_next(s) % 61440;
}

/*
 * MALLOC_MIXED: a working set of RACER_SLOTS blocks of those sizes, one replaced at random each turn; MALLOC_SMALL: the same
 * of 4 KB and less; MALLOC_PAIRS: two small blocks made and freed at once, last first, as a function's temporaries are.
 */
static MG_HOSTCB void malloc_racer_main(void *arg)
{
    malloc_racer *r = (malloc_racer *)arg;
    void **slot = (void **)calloc(RACER_SLOTS, sizeof(void *));
    u32 s = r->seed, i;
    u64 n = 0;
    while (*r->state == 0) mg_thread_yield();
    while (slot && *r->state == 1) {
        for (i = 0; i < 256; i++) {
            if (r->pattern != MALLOC_PAIRS) {
                u32 k = racer_next(&s) & (RACER_SLOTS - 1);
                if (slot[k]) r->f(slot[k]);
                slot[k] = r->m(racer_size(&s, r->pattern == MALLOC_SMALL));
                if (slot[k]) *(volatile u8 *)slot[k] = 1;
            } else {
                size_t size = 16 + (i & 7) * 24;
                u8 *a = (u8 *)r->m(size), *b = (u8 *)r->m(size * 2);
                if (a) *(volatile u8 *)a = 1;
                if (b) *(volatile u8 *)b = 1;
                r->f(b);
                r->f(a);
            }
        }
        n += r->pattern == MALLOC_PAIRS ? 512 : 256;
    }
    for (i = 0; slot && i < RACER_SLOTS; i++)
        if (slot[i]) r->f(slot[i]);
    free(slot);
    r->pairs = n;
}

/* Millions of malloc-and-free pairs a second that `threads` threads (8 at most) make together in `ms` milliseconds. */
static double malloc_race(bench_malloc_fn m, bench_free_fn f, int pattern, int threads, u32 ms)
{
    malloc_racer r[8];
    mg_thread *t[8];
    volatile i32 state = 0;
    u64 t0, t1, pairs = 0;
    int i;
    for (i = 0; i < threads; i++) {
        r[i].m = m;
        r[i].f = f;
        r[i].pattern = pattern;
        r[i].state = &state;
        r[i].seed = 0x9E3779B9u * (u32)(i + 1);
        r[i].pairs = 0;
        t[i] = mg_thread_start(malloc_racer_main, &r[i], 256u * 1024u, "malloc-racer");
    }
    mg_sleep_ns(20000000ull);
    t0 = mg_time_monotonic_ns();
    mg_atomic_xchg(&state, 1);
    mg_sleep_ns((u64)ms * 1000000ull);
    mg_atomic_xchg(&state, 2);
    t1 = mg_time_monotonic_ns();
    for (i = 0; i < threads; i++)
        if (t[i]) {
            mg_thread_join(t[i]);
            pairs += r[i].pairs;
        }
    return t1 > t0 ? (double)pairs * 1000.0 / (double)(t1 - t0) : 0.0;
}

/* One line of the race at 1, 2, 4 (and 8) threads: millions a second, and how many times one thread's that is. */
static void malloc_race_line(const char *what, bench_malloc_fn m, bench_free_fn f, int pattern, int max_threads, u32 ms)
{
    char line[300];
    size_t at;
    double one = 0;
    int n;
    at = (size_t)snprintf(line, sizeof(line), "  %s:", what);
    for (n = 1; n <= max_threads && n <= 8 && at < sizeof(line); n *= 2) {
        double v = malloc_race(m, f, pattern, n, ms);
        if (n == 1) {
            one = v;
            at += (size_t)snprintf(line + at, sizeof(line) - at, " 1 thread %.1f M/s", v);
        } else {
            at += (size_t)snprintf(line + at, sizeof(line) - at, ", %d threads %.1f M/s (%.2fx)", n, v, one > 0 ? v / one : 0.0);
        }
    }
    say("%s", line);
}

static void *host_malloc(size_t n) { return malloc(n); }
static void host_free(void *p) { free(p); }

/* (The threads' caches of freed blocks off for the first of each pair of lines -- malloc as it was before them -- and on for the second.) */
void mg_tests_malloc_bench(int ms, int max_threads)
{
    bench_malloc_fn gmalloc = (bench_malloc_fn)mg_bionic_find("malloc");
    bench_free_fn gfree = (bench_free_fn)mg_bionic_find("free");
    if (!gmalloc || !gfree) return;
    say("malloc-and-free pairs a second, threads together (the host's malloc takes its blocks from %s; %d processors):", mg_heap_kind(),
        mg_cpu_count());
    mg_g_malloc_caches_allow(0);
    malloc_race_line("the guest's malloc without caches, mixed sizes", gmalloc, gfree, MALLOC_MIXED, max_threads, (u32)ms);
    mg_g_malloc_caches_allow(1);
    malloc_race_line("the guest's malloc, mixed sizes", gmalloc, gfree, MALLOC_MIXED, max_threads, (u32)ms);
    malloc_race_line("the host's malloc, mixed sizes", host_malloc, host_free, MALLOC_MIXED, max_threads, (u32)ms);
    mg_g_malloc_caches_allow(0);
    malloc_race_line("the guest's malloc without caches, mixed sizes of 4 KB and less", gmalloc, gfree, MALLOC_SMALL, max_threads, (u32)ms);
    mg_g_malloc_caches_allow(1);
    malloc_race_line("the guest's malloc, mixed sizes of 4 KB and less", gmalloc, gfree, MALLOC_SMALL, max_threads, (u32)ms);
    malloc_race_line("the host's malloc, mixed sizes of 4 KB and less", host_malloc, host_free, MALLOC_SMALL, max_threads, (u32)ms);
    mg_g_malloc_caches_allow(0);
    malloc_race_line("the guest's malloc without caches, pairs", gmalloc, gfree, MALLOC_PAIRS, max_threads, (u32)ms);
    mg_g_malloc_caches_allow(1);
    malloc_race_line("the guest's malloc, pairs", gmalloc, gfree, MALLOC_PAIRS, max_threads, (u32)ms);
    malloc_race_line("the host's malloc, pairs", host_malloc, host_free, MALLOC_PAIRS, max_threads, (u32)ms);
    mg_g_malloc_caches_allow(-1);
}

/*
 * The guest's malloc family as threads use it at once, each fast enough to keep a cache of the blocks it frees
 * (mg_libc_mem.c, "each thread's cache"): blocks made by one thread and freed or reallocated by another, at bionic's
 * alignment and of jemalloc's sizes whichever cache they pass through, calloc's zeroed, realloc's contents kept; what is
 * counted as allocated back where it was once the threads are gone, and their caches gone with them.
 */
typedef struct malloc_fns {
    void *(*m)(size_t);
    void *(*c)(size_t, size_t);
    void *(*r)(void *, size_t);
    void *(*a)(size_t, size_t);
    void (*f)(void *);
    size_t (*usable)(const void *);
} malloc_fns;

typedef struct malloc_share {
    const malloc_fns *fn;
    void *volatile *slots;
    u32 nslots, rounds, seed;
    volatile i32 bad, ops;
    u32 caches_seen;                   /* the threads with caches a thread saw before it ended */
    u64 cached_seen;
} malloc_share;

static size_t share_quantum(void) { return MG_ARCH_ARM32 ? 8 : 16; }
static void *xchg_ptr(void *volatile *at, void *value)
{
    void *was;
    do was = *at;
    while (mg_atomic_cas_ptr(at, was, value) != was);
    return was;
}
static size_t share_usable(size_t n) { return MG_ALIGN_UP(n ? n : 1, share_quantum()); }

/* A block of `size` bytes filled so that its size and every byte of it can be told again: the size in its first four, then a byte of the size's. */
static void share_fill(u8 *p, size_t size)
{
    u32 s = (u32)size;
    size_t i;
    if (size < 4) return;
    memcpy(p, &s, 4);
    for (i = 4; i < size; i++) p[i] = (u8)(s * 7u + (u32)i);
}

/* Whether a filled block is as it was filled, of malloc_usable_size's and at an alignment a block of its size has (`align` at least). */
static bool share_check(const malloc_fns *fn, const u8 *p, size_t size, size_t align)
{
    u32 s = (u32)size;
    size_t i, want = share_usable(size) >= 256 ? 64 : share_quantum();
    if (align < want) align = want;
    if (fn->usable(p) != share_usable(size) || ((mg_addr)p & (align - 1))) return false;
    if (size < 4) return true;
    if (memcmp(p, &s, 4)) return false;
    for (i = 4; i < size; i++)
        if (p[i] != (u8)(s * 7u + (u32)i)) return false;
    return true;
}

/* A block's size as share_fill wrote it (0 for one of fewer than four bytes, which none of these is). */
static size_t share_size(const u8 *p)
{
    u32 s;
    memcpy(&s, p, 4);
    return s;
}

static size_t share_pick(u32 *s)
{
    u32 r = racer_next(s) % 100;
    if (r < 70) return 4 + racer_next(s) % 252;
    if (r < 95) return 256 + racer_next(s) % 3900;
    return 4097 + racer_next(s) % 12000;
}

/*
 * Each round a slot is taken at random: a block found there is checked and then freed, or reallocated to another size
 * (its contents checked again) and put back; an empty one gets a new block from malloc, calloc (zero checked), memalign
 * or realloc of NULL. Every block passes between the threads in the slots.
 */
static MG_HOSTCB void malloc_sharer(void *arg)
{
    malloc_share *sh = (malloc_share *)arg;
    const malloc_fns *fn = sh->fn;
    u32 s = sh->seed, i;
    for (i = 0; i < sh->rounds; i++) {
        u32 k = racer_next(&s) % sh->nslots, how = racer_next(&s) % 8;
        u8 *p = (u8 *)xchg_ptr(&sh->slots[k], NULL);
        size_t size;
        if (p) {
            size = share_size(p);
            if (!share_check(fn, p, size, 0)) mg_atomic_add(&sh->bad, 1);
            if (how < 5) {
                fn->f(p);
                continue;
            }
            {
                size_t to = share_pick(&s), keep = to < size ? to : size, j;
                u8 *q = (u8 *)fn->r(p, to);
                bool same = q != NULL;
                for (j = 4; same && j < keep; j++) same = q[j] == (u8)((u32)size * 7u + (u32)j);
                if (!same || !q) {
                    mg_atomic_add(&sh->bad, 1);
                    if (q) fn->f(q);
                    continue;
                }
                p = q;
                size = to;
            }
        } else {
            size = share_pick(&s);
            if (how < 3) {
                p = (u8 *)fn->m(size);
            } else if (how < 5) {
                size_t z;
                bool zero = true;
                p = (u8 *)fn->c(1, size);
                for (z = 0; p && z < share_usable(size); z++) zero &= p[z] == 0;
                if (!zero) mg_atomic_add(&sh->bad, 1);
            } else if (how < 7) {
                size_t align = how == 5 ? 64 : 128;
                p = (u8 *)fn->a(align, size);
                if (p && (fn->usable(p) != share_usable(size) || ((mg_addr)p & (align - 1)))) mg_atomic_add(&sh->bad, 1);
            } else {
                p = (u8 *)fn->r(NULL, size);
            }
            if (!p) {
                mg_atomic_add(&sh->bad, 1);
                continue;
            }
        }
        share_fill(p, size);
        p = (u8 *)xchg_ptr(&sh->slots[k], p);
        /* (Another thread filled the slot meanwhile: its block is checked and freed here.) */
        if (p) {
            if (!share_check(fn, p, share_size(p), 0)) mg_atomic_add(&sh->bad, 1);
            fn->f(p);
        }
        mg_atomic_add(&sh->ops, 1);
    }
    mg_g_malloc_caches(&sh->caches_seen, &sh->cached_seen);
}

/* A producer's blocks for a consumer: made here, checked, freed or reallocated and freed there. */
typedef struct malloc_pipe {
    const malloc_fns *fn;
    void *volatile ring[64];
    u32 count;
    volatile i32 bad;
} malloc_pipe;

static size_t pipe_size(u32 i) { return 4 + (i * 37u) % 700u + (i % 50u == 0 ? 3000u : 0u); }

static MG_HOSTCB void malloc_producer(void *arg)
{
    malloc_pipe *pp = (malloc_pipe *)arg;
    u32 i;
    for (i = 0; i < pp->count; i++) {
        size_t size = pipe_size(i);
        u8 *p = (u8 *)(i % 3 == 0 ? pp->fn->c(size, 1) : pp->fn->m(size));
        if (!p) {
            mg_atomic_add(&pp->bad, 1);
            p = (u8 *)pp->fn->m(4);
            size = 4;
        }
        share_fill(p, size);
        while (mg_atomic_cas_ptr(&pp->ring[i % 64], NULL, p) != NULL) mg_thread_yield();
    }
}

static MG_HOSTCB void malloc_consumer(void *arg)
{
    malloc_pipe *pp = (malloc_pipe *)arg;
    u32 i;
    for (i = 0; i < pp->count; i++) {
        u8 *p;
        while ((p = (u8 *)xchg_ptr(&pp->ring[i % 64], NULL)) == NULL) mg_thread_yield();
        if (!share_check(pp->fn, p, share_size(p), 0)) mg_atomic_add(&pp->bad, 1);
        if (i % 4 == 1) {
            size_t size = share_size(p);
            u8 *q = (u8 *)pp->fn->r(p, size * 2 + 100);
            if (!q || share_size(q) != size || ((mg_addr)q & (share_usable(size * 2 + 100) >= 256 ? 63 : share_quantum() - 1)))
                mg_atomic_add(&pp->bad, 1);
            p = q;
        }
        pp->fn->f(p);
    }
}

/* A thread that allocates fast enough to keep a cache, leaves blocks in it, and says what it saw before it ends. */
typedef struct malloc_leaver {
    const malloc_fns *fn;
    u32 caches;
    u64 cached;
    bool reused;
} malloc_leaver;

static MG_HOSTCB void malloc_leaver_main(void *arg)
{
    malloc_leaver *lv = (malloc_leaver *)arg;
    void *keep[40];
    u32 i;
    for (i = 0; i < 4000; i++) lv->fn->f(lv->fn->m(16 + (i % 40) * 8));
    for (i = 0; i < 40; i++) keep[i] = lv->fn->m(16 + i * 8);
    for (i = 0; i < 40; i++) lv->fn->f(keep[i]);
    /* (The last block freed is the next of its size: a cache's, the last in first out.) */
    lv->reused = lv->fn->m(16 + 39 * 8) == keep[39];
    lv->fn->f(keep[39]);
    mg_g_malloc_caches(&lv->caches, &lv->cached);
}

/*
 * Who made the app's malloc's blocks, and of what sizes (mg_libc_mem.c, made_marked), as the memory lines say it: nothing
 * said under the least asked for, and nothing counted afresh then; 4 MB in blocks of 64 KB said as made, all of them to
 * 128 KB, and counted afresh after.
 */
static void test_malloc_made(void)
{
    void *(*m)(size_t) = (void *(*)(size_t))mg_bionic_find("malloc");
    void (*f)(void *) = (void (*)(void *))mg_bionic_find("free");
    void *p[64];
    char out[800];
    int i;
    if (!m || !f) return;
    mg_g_malloc_made(out, sizeof(out), 0);
    for (i = 0; i < 64; i++) p[i] = m(65536);
    CHECK(!mg_g_malloc_made(out, sizeof(out), (u64)64 << 20));
    for (i = 0; i < 64; i++) f(p[i]);
    CHECK(mg_g_malloc_made(out, sizeof(out), (u64)2 << 20));
    say("the app's malloc: %s", out);
    {
        unsigned made_mb = 0;
        /* (4 MB and the thread's last quarter of a megabyte; another thread's blocks meanwhile would be more.) */
        CHECK(sscanf(out, "%u MB made since the last line (sampled every 256 KB)", &made_mb) == 1 && made_mb >= 4 && strstr(out, "by size: to 128 KB"));
    }
    CHECK(!mg_g_malloc_made(out, sizeof(out), (u64)2 << 20));
}

/*
 * The flag malloc-map-from-<KB> (mg_libc_mem.c, mapped_block): a block of that size or more is a mapping of its own -- its
 * pages zero for calloc, lined up as malloc and memalign line up theirs, grown by realloc into another and shrunk back into
 * the heap with what it held, its usable size its own -- and its pages are no one's once it is freed.
 */
static void test_malloc_map_from(void)
{
    void *(*m)(size_t) = (void *(*)(size_t))mg_bionic_find("malloc");
    void *(*c)(size_t, size_t) = (void *(*)(size_t, size_t))mg_bionic_find("calloc");
    void *(*r)(void *, size_t) = (void *(*)(void *, size_t))mg_bionic_find("realloc");
    void *(*al)(size_t, size_t) = (void *(*)(size_t, size_t))mg_bionic_find("memalign");
    size_t (*us)(const void *) = (size_t (*)(const void *))mg_bionic_find("malloc_usable_size");
    void (*f)(void *) = (void (*)(void *))mg_bionic_find("free");
    u8 *a, *b, *z, *d;
    size_t i, sum = 0;
    bool committed = true;
    int prot = 0;
    if (!m || !c || !r || !al || !us || !f) return;
    mg_g_malloc_map_from(64 << 10);
    a = (u8 *)m(100 << 10);
    CHECK(a && ((mg_addr)a & 63) == 0);
    if (a) memset(a, 0x5A, 100 << 10);
    z = (u8 *)c(1, 80 << 10);
    for (i = 0; z && i < (80u << 10); i++) sum += z[i];
    CHECK(z && sum == 0);
    b = (u8 *)al(4096, 128 << 10);
    CHECK(b && ((mg_addr)b & 4095) == 0 && us(b) >= (128u << 10));
    a = (u8 *)r(a, 300 << 10);
    CHECK(a && a[0] == 0x5A && a[(100 << 10) - 1] == 0x5A && us(a) >= (300u << 10));
    if (a) a[(300 << 10) - 1] = 1;
    a = (u8 *)r(a, 1000);
    CHECK(a && a[0] == 0x5A && a[999] == 0x5A);
    f(a);
    f(z);
    f(b);
    d = (u8 *)m(200 << 10);
    CHECK(d != NULL);
    f(d);
    if (mg_mem_page_state(d, &committed, &prot)) CHECK(!committed);
    mg_g_malloc_map_from(0);
}

/*
 * The threads by name, as the census says them (mg_java_threads_by_name): this thread named "mg-tests-77" by
 * pthread_setname_np is among the app's native threads as "mg-tests-#". (Not by prctl: its arguments are unsigned long,
 * 32 bits where the host is 64-bit Windows, and a pointer passed so would be cut.)
 */
static void test_threads_by_name(void)
{
    void *(*self)(void) = (void *(*)(void))mg_bionic_find("pthread_self");
    int (*setname)(void *, const char *) = (int (*)(void *, const char *))mg_bionic_find("pthread_setname_np");
    char out[1300];
    if (!self || !setname) return;
    setname(self(), "mg-tests-77");
    CHECK(mg_java_threads_by_name(out, sizeof(out)));
    say("threads by name: %s", out);
    CHECK(strstr(out, "the runtime's ") && strstr(out, " mg-tests-#"));
    setname(self(), "");
}

#if defined(_WIN32)
/* (Declared by hand: this file has no windows.h.) */
__declspec(dllimport) void *__stdcall GetCurrentProcess(void);
__declspec(dllimport) void *__stdcall GetCurrentThread(void);
__declspec(dllimport) unsigned long __stdcall GetCurrentThreadId(void);
__declspec(dllimport) void *__stdcall OpenThread(unsigned long access, int inherit, unsigned long id);
__declspec(dllimport) int __stdcall CloseHandle(void *handle);
__declspec(dllimport) unsigned long __stdcall SuspendThread(void *thread);
__declspec(dllimport) unsigned long __stdcall ResumeThread(void *thread);
__declspec(dllimport) void *__stdcall GetModuleHandleW(const unsigned short *name);
__declspec(dllimport) void *__stdcall GetProcAddress(void *module, const char *name);
__declspec(dllimport) int __stdcall GetThreadPriority(void *thread);
__declspec(dllimport) int __stdcall SetThreadPriority(void *thread, int level);
__declspec(dllimport) int __stdcall ReadProcessMemory(void *process, const void *from, void *to, size_t n, size_t *got);

/*
 * A detached thread that has ended before pthread_create comes back to its maker: the thread's record went with it, and the
 * maker writes nothing there any more (it put the host's handle there, by then into another block's memory or into a page
 * given back: one of fourteen starts of Instagram Lite on an HP Elite x3). Each thread's work is sem_post itself. A third
 * thread wakes by it, holds the maker where it is, inside pthread_create, until the new one has ended, and notes what the
 * record's memory holds then (its address is the thread's id, given before the thread runs); the maker finds the same there
 * as pthread_create comes back. All on one processor, the maker at the lowest level, or it would mostly be back before the
 * third thread has its turn: such rounds do not count, and enough others are wanted. (The two functions of the process's
 * processors are looked for as it runs: an app's import library, the self-check's, has them not.)
 */
enum { QUICK_MOST = 400, QUICK_WANTED = 40, QUICK_HEAP = 64 /* bytes at a freed block's start, the heap's own */ };
typedef struct quick_watch {
    int (*wait)(void *);
    void *sem;
    void *maker;                          /* its thread, to hold */
    void *volatile id;                    /* of the thread just made */
    volatile int inside;                  /* the round whose pthread_create the maker is in, 0 outside */
    volatile int seen;                    /* the round whose record `was` holds */
    volatile int over;
    u8 was[sizeof(mg_gthread)];
} quick_watch;

/* (Memory that may be the heap's again, or no one's: read as another process's is.) */
static bool quick_record(const void *id, u8 *out)
{
    size_t got = 0;
    return id && ReadProcessMemory(GetCurrentProcess(), id, out, sizeof(mg_gthread), &got) && got == sizeof(mg_gthread);
}

static MG_HOSTCB void quick_watch_main(void *p)
{
    quick_watch *q = (quick_watch *)p;
    int i;
    SetThreadPriority(GetCurrentThread(), 2);                         /* (above the threads made) */
    for (;;) {
        q->wait(q->sem);
        if (q->over) return;
        SuspendThread(q->maker);
        /* (`detached` is 2 from where a thread lets go of its record, just before it is freed: thread_finish.) */
        for (i = 0; q->inside && i < 50; i++) {
            const bool gone = quick_record(q->id, q->was) && ((const mg_gthread *)(const void *)q->was)->detached == 2;
            mg_sleep_ns(1000000);
            if (!gone) continue;
            if (quick_record(q->id, q->was)) q->seen = q->inside;
            break;
        }
        ResumeThread(q->maker);
    }
}

static void test_thread_record(void)
{
    int (*init)(void *, int, unsigned) = (int (*)(void *, int, unsigned))mg_bionic_find("sem_init");
    int (*post)(void *) = (int (*)(void *))mg_bionic_find("sem_post");
    int (*attr_init)(void *) = (int (*)(void *))mg_bionic_find("pthread_attr_init");
    int (*attr_detached)(void *, int) = (int (*)(void *, int))mg_bionic_find("pthread_attr_setdetachstate");
    int (*create)(void **, const void *, mg_addr, void *) = (int (*)(void **, const void *, mg_addr, void *))mg_bionic_find("pthread_create");
    static quick_watch q;
    static u8 now[sizeof(mg_gthread)];
    static u64 sem[8], attr[16];
    void *kernel = GetModuleHandleW(L"kernel32.dll");
    int (__stdcall *get_processors)(void *, size_t *, size_t *) = NULL;
    int (__stdcall *set_processors)(void *, size_t) = NULL;
    size_t process = 0, system = 0, k, at = 0;
    const int level = GetThreadPriority(GetCurrentThread());
    int i, made = 0, looked = 0, changed = 0;
    mg_thread *watch;
    if (kernel) {
        get_processors = (int (__stdcall *)(void *, size_t *, size_t *))GetProcAddress(kernel, "GetProcessAffinityMask");
        set_processors = (int (__stdcall *)(void *, size_t))GetProcAddress(kernel, "SetProcessAffinityMask");
    }
    if (!get_processors || !set_processors) {
        say("threads that end before their maker goes on: not looked at, nothing keeps the process on one processor here");
        return;
    }
    memset(&q, 0, sizeof(q));
    q.wait = (int (*)(void *))mg_bionic_find("sem_wait");
    q.sem = sem;
    CHECK(init && post && attr_init && attr_detached && create && q.wait);
    if (!init || !post || !attr_init || !attr_detached || !create || !q.wait) return;
    init(sem, 0, 0);
    attr_init(attr);
    attr_detached(attr, 1);
    q.maker = OpenThread(2u /* THREAD_SUSPEND_RESUME */, 0, GetCurrentThreadId());
    CHECK(q.maker && get_processors(GetCurrentProcess(), &process, &system));
    CHECK(set_processors(GetCurrentProcess(), process & (0 - process)));
    watch = mg_thread_start(quick_watch_main, &q, 256u * 1024u, "quick-watch");
    CHECK(watch != NULL);
    SetThreadPriority(GetCurrentThread(), -2);                        /* (the lowest) */
    for (i = 1; watch && i <= QUICK_MOST && looked < QUICK_WANTED; i++) {
        q.id = NULL;
        q.inside = i;
        made += create((void **)&q.id, attr, mg_bionic_find("sem_post"), sem) == 0;
        q.inside = 0;
        if (q.seen != i || !quick_record(q.id, now)) continue;
        looked++;
        for (k = QUICK_HEAP; k < sizeof(mg_gthread) && now[k] == q.was[k]; k++) {}
        if (k < sizeof(mg_gthread)) {
            changed++;
            at = k;
        }
    }
    SetThreadPriority(GetCurrentThread(), level);
    set_processors(GetCurrentProcess(), process);
    q.over = 1;
    post(sem);
    if (watch) mg_thread_join(watch);
    CloseHandle(q.maker);
    say("threads that end before their maker goes on: %d made, the records of %d looked at once they had ended, %d changed after that (at byte "
        "%u; the host's handle is at %u of a record's %u)", made, looked, changed, (unsigned)at, (unsigned)offsetof(mg_gthread, host),
        (unsigned)sizeof(mg_gthread));
    CHECK_INT(looked, QUICK_WANTED);
    CHECK_INT(changed, 0);
}
#else
static void test_thread_record(void) {}
#endif

static void test_malloc_threads(void)
{
    malloc_fns fn;
    u32 caches0 = 0, caches1 = 0;
    u64 cached0 = 0, cached1 = 0, bytes0, bytes1;
    fn.m = (void *(*)(size_t))mg_bionic_find("malloc");
    fn.c = (void *(*)(size_t, size_t))mg_bionic_find("calloc");
    fn.r = (void *(*)(void *, size_t))mg_bionic_find("realloc");
    fn.a = (void *(*)(size_t, size_t))mg_bionic_find("memalign");
    fn.f = (void (*)(void *))mg_bionic_find("free");
    fn.usable = (size_t (*)(const void *))mg_bionic_find("malloc_usable_size");
    CHECK(fn.m && fn.c && fn.r && fn.a && fn.f && fn.usable);
    if (!fn.m || !fn.c || !fn.r || !fn.a || !fn.f || !fn.usable) return;
    mg_g_malloc_caches_allow(1);
    bytes0 = mg_g_malloc_bytes();
    mg_g_malloc_caches(&caches0, &cached0);
    {
        /* This thread's own cache: the block freed last is the next of its bin, calloc's zeroed though it was written, and
           a realloc within a bin stays where it is. */
        u32 i;
        u8 *a, *b;
        for (i = 0; i < 2000; i++) fn.f(fn.m(24 + (i % 7) * 40));
        a = (u8 *)fn.m(100);
        if (a) memset(a, 0xAB, fn.usable(a));
        fn.f(a);
        b = (u8 *)fn.c(100, 1);
        CHECK(b == a && b && fn.usable(b) == share_usable(100));
        for (i = 0; b && i < share_usable(100); i++)
            if (b[i]) break;
        CHECK(b && i == share_usable(100));
        fn.f(b);
        a = (u8 *)fn.m(300);
        if (a) share_fill(a, 300);
        b = (u8 *)fn.r(a, 310);
        CHECK(a && b == a && share_size(b) == 300 && b[299] == (u8)(300u * 7u + 299u) && fn.usable(b) == share_usable(310) && ((mg_addr)b & 63) == 0);
        fn.f(b);
        a = (u8 *)fn.m(316);
        CHECK(a == b && fn.usable(a) == share_usable(316));
        fn.f(a);
    }
    {
        malloc_leaver lv;
        mg_thread *t;
        memset(&lv, 0, sizeof(lv));
        lv.fn = &fn;
        mg_g_malloc_caches(&caches0, &cached0);
        t = mg_thread_start(malloc_leaver_main, &lv, 256u * 1024u, "malloc-leaver");
        CHECK(t != NULL);
        if (t) mg_thread_join(t);
        mg_g_malloc_caches(&caches1, &cached1);
        CHECK(lv.reused && lv.caches == caches0 + 1 && lv.cached > cached0);
        CHECK(caches1 == caches0 && cached1 == cached0);
    }
    {
        malloc_pipe pp;
        mg_thread *tp, *tc;
        memset(&pp, 0, sizeof(pp));
        pp.fn = &fn;
        pp.count = 20000;
        tp = mg_thread_start(malloc_producer, &pp, 256u * 1024u, "malloc-producer");
        tc = mg_thread_start(malloc_consumer, &pp, 256u * 1024u, "malloc-consumer");
        CHECK(tp && tc);
        if (tp) mg_thread_join(tp);
        if (tc) mg_thread_join(tc);
        CHECK(pp.bad == 0);
    }
    {
        static void *volatile slots[512];
        malloc_share sh[4];
        mg_thread *t[4];
        int i;
        u32 k;
        for (i = 0; i < 4; i++) {
            memset(&sh[i], 0, sizeof(sh[i]));
            sh[i].fn = &fn;
            sh[i].slots = slots;
            sh[i].nslots = 512;
            sh[i].rounds = 30000;
            sh[i].seed = 0x2545F491u * (u32)(i + 3);
        }
        for (i = 0; i < 4; i++) t[i] = mg_thread_start(malloc_sharer, &sh[i], 256u * 1024u, "malloc-sharer");
        for (i = 0; i < 4; i++)
            if (t[i]) mg_thread_join(t[i]);
        for (k = 0; k < 512; k++) {
            u8 *p = (u8 *)slots[k];
            slots[k] = NULL;
            if (p && !share_check(&fn, p, share_size(p), 0)) sh[0].bad++;
            fn.f(p);
        }
        CHECK(t[0] && t[1] && t[2] && t[3]);
        CHECK(sh[0].bad + sh[1].bad + sh[2].bad + sh[3].bad == 0);
        CHECK(sh[0].caches_seen > caches0);
    }
    /* What is counted as allocated is what it was (the threads' parts in their caches, back in the whole as they ended), give or
       take what another of the process's threads allocated meanwhile; and their caches are gone. */
    bytes1 = mg_g_malloc_bytes();
    mg_g_malloc_caches(&caches1, &cached1);
    CHECK(bytes1 - bytes0 < 65536 || bytes0 - bytes1 < 65536);
    CHECK(caches1 == caches0);
    {
        /* And how fast: one thread and four, blocks of mixed sizes and pairs, without the caches (malloc as it was before them)
           and with them. */
        static const int patterns[2] = { MALLOC_MIXED, MALLOC_PAIRS };
        static const char *const names[2] = { "mixed sizes", "pairs" };
        int k;
        say("  malloc across threads (the host's malloc takes its blocks from %s), malloc-and-free pairs a second:", mg_heap_kind());
        for (k = 0; k < 2; k++) {
            double off1, off4, on1, on4;
            mg_g_malloc_caches_allow(0);
            off1 = malloc_race(fn.m, fn.f, patterns[k], 1, 150);
            off4 = malloc_race(fn.m, fn.f, patterns[k], 4, 150);
            mg_g_malloc_caches_allow(1);
            on1 = malloc_race(fn.m, fn.f, patterns[k], 1, 150);
            on4 = malloc_race(fn.m, fn.f, patterns[k], 4, 150);
            say("    %s: without the threads' caches 1 thread %.1f M/s, 4 threads %.1f M/s (%.2fx); with them %.1f M/s, %.1f M/s (%.2fx)",
                names[k], off1, off4, off1 > 0 ? off4 / off1 : 0.0, on1, on4, on1 > 0 ? on4 / on1 : 0.0);
        }
    }
    mg_g_malloc_caches_allow(-1);
}

/* ------------------------------------------------------------------ the decoders behind a Java app's MediaCodec */

/* A NAL unit of H.264 after a start code: its header byte, then a few bytes nobody reads. */
static void put_avc_nal(u8 *out, size_t *n, u8 header, bool length_prefixed)
{
    static const u8 body[5] = { 0x42, 0x00, 0x1e, 0x9a, 0x11 };
    if (length_prefixed) {
        out[(*n)++] = 0, out[(*n)++] = 0, out[(*n)++] = 0, out[(*n)++] = 6;
    } else {
        out[(*n)++] = 0, out[(*n)++] = 0, out[(*n)++] = 0, out[(*n)++] = 1;
    }
    out[(*n)++] = header;
    memcpy(out + *n, body, sizeof(body));
    *n += sizeof(body);
}

/* Frames of a decoder, as MediaCodec takes them from it: their times in thirtieths of a second, and whether each picture was its time's grey. */
static int drain_frames(mg_mcodec *c, int *times, int max, bool *grey)
{
    int n = 0;
    i64 info[3];
    mg_mframe *f;
    while ((f = mg_mcodec_next_frame(c, info)) != NULL) {
        const megler_codec_picture *p = mg_mcodec_frame_picture(f);
        u8 bgra[64 * 4];
        int want = (298 * (mg_codec_standin_luma(info[0]) - 16) + 128) >> 8;
        if (want > 255) want = 255;
        if (!mg_mcodec_render(p, bgra, 64, 1, 64 * 4) || p->data[0] != mg_codec_standin_luma(info[0]) || bgra[0] != want || bgra[1] != want || bgra[2] != want ||
            bgra[3] != 255 || info[1] != p->width || info[2] != p->height)
            *grey = false;
        if (n < max) times[n] = (int)((info[0] * 30 + 500000) / 1000000);
        n++;
        mg_mcodec_free_frame(f);
    }
    return n;
}

/* Decode order of a stream with two B-pictures between references, as the test streams have it: 0 3 1 2 6 4 5 9 7 8. */
static const int k_decode_order[10] = { 0, 3, 1, 2, 6, 4, 5, 9, 7, 8 };

/*
 * Pictures through the codec (mg_java_media.c) and the stand-in for the shell's decoders (mg_codec_standin.c), which takes
 * units only as a decoder must have them, and hands pictures out in decode order: the codec gives them in display order,
 * with the parameter sets in front of the first unit after a start or a flush, whichever form the app had them in.
 */
static void test_codec_pictures(void)
{
    static const u8 avcc[] = { 1, 0x42, 0x00, 0x1e, 0xff, 0xe1, 0, 6, 0x67, 0x42, 0x00, 0x1e, 0x9a, 0x11, 1, 0, 6, 0x68, 0x42, 0x00, 0x1e, 0x9a, 0x11 };
    int pass, i, n, times[16];
    for (pass = 0; pass < 4; pass++) {
        /* 0: csd-0 and csd-1 in Annex-B; 1: the units length-prefixed, csd-0 the avcC record; 2: the parameter sets in the first unit; 3: in a codec-config buffer */
        mg_mcodec *c = mg_mcodec_create("video/avc");
        u8 sps[16], pps[16], unit[64];
        size_t ns = 0, np = 0, nu, size[3] = { 0, 0, 0 };
        const u8 *csd[3] = { NULL, NULL, NULL };
        mg_codec_standin_counts before, after;
        bool grey = true, ordered = true;
        mg_codec_standin_counts_get(&before);
        put_avc_nal(sps, &ns, 0x67, false);
        put_avc_nal(pps, &np, 0x68, false);
        if (pass == 0) csd[0] = sps, size[0] = ns, csd[1] = pps, size[1] = np;
        if (pass == 1) csd[0] = avcc, size[0] = sizeof(avcc);
        CHECK(c && mg_mcodec_configure(c, 168, 94, 0, 0, csd, size));
        if (!c) continue;
        CHECK(mg_mcodec_size(c) == (168 << 16 | 94));
        if (pass == 3) {
            u8 config[32];
            memcpy(config, sps, ns);
            memcpy(config + ns, pps, np);
            mg_mcodec_decode(c, config, ns + np, 0, 2);
        }
        n = 0;
        for (i = 0; i < 10; i++) {
            nu = 0;
            if (pass == 2 && i == 0) {
                memcpy(unit, sps, ns);
                memcpy(unit + ns, pps, np);
                nu = ns + np;
            }
            put_avc_nal(unit, &nu, k_decode_order[i] % 3 == 0 && !i ? 0x65 : 0x41, pass == 1);
            mg_mcodec_decode(c, unit, nu, (i64)k_decode_order[i] * 1000000 / 30, i == 9 ? 4 : 0);
            n += drain_frames(c, times + n, 16 - n, &grey);
        }
        for (i = 0; i < 10 && i < n; i++)
            if (times[i] != i) ordered = false;
        mg_codec_standin_counts_get(&after);
        CHECK_INT(n, 10);
        CHECK(ordered && grey);
        CHECK_INT(after.refused - before.refused, 0);
        CHECK(mg_mcodec_size(c) == (168 << 16 | 94));
        mg_mcodec_destroy(c);
        mg_codec_standin_counts_get(&after);
        CHECK_INT(after.pictures_released - before.pictures_released, 10);
        CHECK_INT(after.closed - before.closed, 1);
    }
    {
        /*
         * A flush: four units in, none out yet (the stand-in's four are held to be put in order), then a flush, which drops them
         * here and in the decoder, and a key frame and three more after it: those four alone come out, the parameter sets in front
         * of the key frame again.
         */
        mg_mcodec *c = mg_mcodec_create("video/avc");
        u8 sps[16], pps[16], unit[64];
        size_t ns = 0, np = 0, nu, size[3] = { 0, 0, 0 };
        const u8 *csd[3] = { NULL, NULL, NULL };
        static const int after_flush[4] = { 12, 15, 13, 14 };
        mg_codec_standin_counts before, after;
        bool grey = true;
        put_avc_nal(sps, &ns, 0x67, false);
        put_avc_nal(pps, &np, 0x68, false);
        csd[0] = sps, size[0] = ns, csd[1] = pps, size[1] = np;
        mg_codec_standin_counts_get(&before);
        CHECK(mg_mcodec_configure(c, 0, 0, 0, 0, csd, size));
        n = 0;
        for (i = 0; i < 4; i++) {
            nu = 0;
            put_avc_nal(unit, &nu, i ? 0x41 : 0x65, false);
            mg_mcodec_decode(c, unit, nu, (i64)k_decode_order[i] * 1000000 / 30, 0);
            n += drain_frames(c, times + n, 16 - n, &grey);
        }
        CHECK_INT(n, 0);
        mg_mcodec_flush(c);
        mg_codec_standin_counts_get(&after);
        CHECK_INT(after.pictures_released - before.pictures_released, 4);
        CHECK_INT(after.flushed - before.flushed, 1);
        for (i = 0; i < 4; i++) {
            nu = 0;
            put_avc_nal(unit, &nu, i ? 0x41 : 0x65, false);
            mg_mcodec_decode(c, unit, nu, (i64)after_flush[i] * 1000000 / 30, i == 3 ? 4 : 0);
            n += drain_frames(c, times + n, 16 - n, &grey);
        }
        mg_codec_standin_counts_get(&after);
        CHECK(n == 4 && times[0] == 12 && times[1] == 13 && times[2] == 14 && times[3] == 15 && grey);
        CHECK_INT(after.refused - before.refused, 0);
        /* (The stand-in was opened without a size: 64 x 48 is what its pictures are, and what the codec says now.) */
        CHECK(mg_mcodec_size(c) == (64 << 16 | 48));
        mg_mcodec_destroy(c);
    }
    {
        /*
         * A decoder that says it gives pictures in display order (reorder 0) and gives them in decode order: the first picture out
         * of place (1, after 3) goes on as it is, and from then on four are held back, so that the rest come in order; after a
         * flush the same units come out in order from the first.
         */
        static megler_codec_host liar;
        mg_mcodec *c;
        u8 sps[16], pps[16], unit[64];
        size_t ns = 0, np = 0, nu, size[3] = { 0, 0, 0 };
        const u8 *csd[3] = { NULL, NULL, NULL };
        static const int first_run[10] = { 0, 3, 1, 2, 4, 5, 6, 7, 8, 9 };
        int run;
        bool grey = true;
        liar = *mg_codec_standin();
        liar.reorder = 0;
        mg_java_media_set_host(&liar);
        put_avc_nal(sps, &ns, 0x67, false);
        put_avc_nal(pps, &np, 0x68, false);
        csd[0] = sps, size[0] = ns, csd[1] = pps, size[1] = np;
        c = mg_mcodec_create("video/avc");
        CHECK(mg_mcodec_configure(c, 0, 0, 0, 0, csd, size));
        for (run = 0; run < 2; run++) {
            bool as_said = true;
            n = 0;
            for (i = 0; i < 10; i++) {
                nu = 0;
                put_avc_nal(unit, &nu, i ? 0x41 : 0x65, false);
                mg_mcodec_decode(c, unit, nu, (i64)k_decode_order[i] * 1000000 / 30, i == 9 ? 4 : 0);
                n += drain_frames(c, times + n, 16 - n, &grey);
            }
            for (i = 0; i < 10 && i < n; i++)
                if (times[i] != (run ? i : first_run[i])) as_said = false;
            CHECK(n == 10 && as_said && grey);
            mg_mcodec_flush(c);
        }
        mg_mcodec_destroy(c);
        mg_java_media_set_host(mg_codec_standin());
    }
    {
        /* No parameter sets anywhere: nothing to put in front, and the decoder refuses the unit, as a real one finds nothing to decode. */
        mg_mcodec *c = mg_mcodec_create("video/avc");
        u8 unit[32];
        size_t nu = 0, size[3] = { 0, 0, 0 };
        const u8 *csd[3] = { NULL, NULL, NULL };
        mg_codec_standin_counts before, after;
        bool grey = true;
        mg_codec_standin_counts_get(&before);
        CHECK(mg_mcodec_configure(c, 32, 32, 0, 0, csd, size));
        put_avc_nal(unit, &nu, 0x65, false);
        mg_mcodec_decode(c, unit, nu, 0, 4);
        mg_codec_standin_counts_get(&after);
        CHECK(drain_frames(c, times, 16, &grey) == 0 && after.refused - before.refused == 1);
        mg_mcodec_destroy(c);
    }
}

/* Sound blocks of a decoder: how many, and the frames in all; the rate and channels of the last. */
static int drain_pcm(mg_mcodec *c, int *frames, i64 *rate, i64 *channels)
{
    int blocks = 0;
    i64 info[3];
    size_t bytes;
    u8 *pcm;
    while ((pcm = mg_mcodec_next_pcm(c, info, &bytes)) != NULL) {
        blocks++;
        *rate = info[1];
        *channels = info[2];
        if (info[2] > 0) *frames += (int)(bytes / 2 / (size_t)info[2]);
        free(pcm);
    }
    return blocks;
}

/* An ADTS header of AAC LC at 44100 Hz in two channels before a frame of `n` bytes. */
static size_t put_adts(u8 *out, size_t n)
{
    size_t len = n + 7;
    out[0] = 0xFF;
    out[1] = 0xF1;
    out[2] = (u8)(1 << 6 | 4 << 2);
    out[3] = (u8)(2 << 6 | (len >> 11));
    out[4] = (u8)(len >> 3);
    out[5] = (u8)((len & 7) << 5 | 0x1F);
    out[6] = 0xFC;
    memset(out + 7, 0x21, n);
    return len;
}

/* Sound through the codec and the stand-in: AAC raw or with ADTS headers, with an AudioSpecificConfig or without, and MP3. */
static void test_codec_sound(void)
{
    static const u8 lc_44100_stereo[2] = { 0x12, 0x10 }, lc_48000_mono[2] = { 0x11, 0x88 };
    u8 packet[300];
    size_t size[3] = { 0, 0, 0 };
    const u8 *csd[3] = { NULL, NULL, NULL };
    mg_codec_standin_counts before, after;
    mg_mcodec *c;
    int frames, i;
    i64 rate, channels;
    mg_codec_standin_counts_get(&before);
    /* Raw packets and csd-0, one block of 1024 frames for each. */
    c = mg_mcodec_create("audio/mp4a-latm");
    csd[0] = lc_44100_stereo, size[0] = 2;
    CHECK(mg_mcodec_configure(c, 0, 0, 44100, 2, csd, size));
    memset(packet, 0x21, sizeof(packet));
    for (i = 0; i < 3; i++) mg_mcodec_decode(c, packet, 200, (i64)i * 23220, i == 2 ? 4 : 0);
    frames = 0, rate = channels = 0;
    CHECK(drain_pcm(c, &frames, &rate, &channels) == 3 && frames == 3 * 1024 && rate == 44100 && channels == 2);
    mg_mcodec_destroy(c);
    /* The configuration is what the decoder is opened with, over what the format says: 48 kHz in one channel. */
    c = mg_mcodec_create("audio/mp4a-latm");
    csd[0] = lc_48000_mono;
    CHECK(mg_mcodec_configure(c, 0, 0, 44100, 2, csd, size));
    mg_mcodec_decode(c, packet, 200, 0, 0);
    frames = 0, rate = channels = 0;
    CHECK(drain_pcm(c, &frames, &rate, &channels) == 1 && frames == 1024 && rate == 48000 && channels == 1);
    /* A codec-config buffer with another configuration: a decoder for that one. */
    mg_mcodec_decode(c, lc_44100_stereo, 2, 0, 2);
    mg_mcodec_decode(c, packet, 200, 0, 0);
    frames = 0, rate = channels = 0;
    CHECK(drain_pcm(c, &frames, &rate, &channels) == 1 && frames == 1024 && rate == 44100 && channels == 2);
    mg_mcodec_destroy(c);
    /* ADTS and no configuration: the header says it, and comes off; a buffer with two frames is two packets. */
    c = mg_mcodec_create("audio/mp4a-latm");
    csd[0] = NULL, size[0] = 0;
    CHECK(mg_mcodec_configure(c, 0, 0, 22050, 1, csd, size));
    mg_mcodec_decode(c, packet, put_adts(packet, 100), 0, 0);
    {
        size_t first = put_adts(packet, 90);
        mg_mcodec_decode(c, packet, first + put_adts(packet + first, 80), 23220, 4);
    }
    frames = 0, rate = channels = 0;
    CHECK(drain_pcm(c, &frames, &rate, &channels) == 3 && frames == 3 * 1024 && rate == 44100 && channels == 2);
    mg_mcodec_destroy(c);
    /* MP3 with no rate said: the first frame's header says 22050 Hz in one channel (MPEG-2 Layer III, mono). */
    c = mg_mcodec_create("audio/mpeg");
    CHECK(mg_mcodec_configure(c, 0, 0, 0, 0, csd, size));
    memset(packet, 0, sizeof(packet));
    packet[0] = 0xFF, packet[1] = 0xF3, packet[2] = 0x80, packet[3] = 0xC4;
    mg_mcodec_decode(c, packet, 144, 0, 0);
    mg_mcodec_decode(c, packet, 144, 52245, 4);
    frames = 0, rate = channels = 0;
    CHECK(drain_pcm(c, &frames, &rate, &channels) == 2 && frames == 2 * 1152 && rate == 22050 && channels == 1);
    mg_mcodec_destroy(c);
    mg_codec_standin_counts_get(&after);
    CHECK_INT(after.refused - before.refused, 0);
    CHECK_INT(after.opened - before.opened, after.closed - before.closed);
}

/*
 * NV12 to the bitmaps' colours pixel for pixel as the formula gives them -- clamp(floor((ky (Y - y0) + 128 + term) / 256)),
 * the chroma's term from the pair's U and V -- for random pictures, at both matrices and both ranges, of widths that leave
 * the 16-pixel NEON path (mg_java_media.c, where the build has NEON) a tail and an odd last row: whatever path converts,
 * the same pixels as the tables'.
 */
static void test_codec_nv12_exact(void)
{
    static const int widths[] = { 1, 2, 15, 16, 17, 18, 34, 64, 69, 70 };
    u8 y[70 * 5], uv[70 * 3], out[70 * 5 * 4];
    u8 u[39 * 3], v[39 * 3], planar[5 * 289];
    megler_codec_picture p;
    u32 seed = 12345;
    int wi, mode, i, bad = 0;
    for (i = 0; i < (int)sizeof(y); i++) y[i] = (u8)((seed = seed * 1103515245u + 12345u) >> 16);
    for (i = 0; i < (int)sizeof(uv); i++) uv[i] = (u8)((seed = seed * 1103515245u + 12345u) >> 16);
    /* (The ends of the ranges too, where the sums clamp.) */
    y[0] = 0, y[1] = 255, uv[0] = 0, uv[1] = 255, uv[2] = 255, uv[3] = 0;
    for (i = 0; i < 35 * 3; ++i) {
        int offset = (i / 35) * 39 + i % 35;
        u[offset] = uv[2 * i];
        v[offset] = uv[2 * i + 1];
    }
    for (wi = 0; wi < (int)MG_COUNT(widths); wi++)
        for (mode = 0; mode < 4; mode++) {
            const int w = widths[wi], h = 5;
            const bool b709 = (mode & 1) != 0, full = (mode & 2) != 0;
            const int ky = full ? 256 : 298, y0 = full ? 0 : 16;
            const int rv = full ? (b709 ? 403 : 359) : (b709 ? 459 : 409), gu = full ? (b709 ? 48 : 88) : (b709 ? 55 : 100);
            const int gv = full ? (b709 ? 120 : 183) : (b709 ? 136 : 208), bu = full ? (b709 ? 475 : 454) : (b709 ? 541 : 516);
            int px, py;
            memset(&p, 0, sizeof(p));
            p.format = MEGLER_CODEC_NV12;
            p.width = w;
            p.height = h;
            p.data = y;
            p.chroma = uv;
            p.stride = p.chroma_stride = 70;
            p.matrix = b709 ? MEGLER_CODEC_BT709 : MEGLER_CODEC_BT601;
            p.full_range = full;
            memset(out, 0, sizeof(out));
            if (!mg_mcodec_render(&p, out, w, h, w * 4)) {
                bad++;
                continue;
            }
            /* The synchronous player consumes padded OpenH264 planes.
             * Match MediaCodec for both output orders, without touching padding. */
            const mg_yuv420 image = {w, h, 70, 39, y, u, v, b709, full};
            for (int rgba = 0; rgba <= 1; ++rgba) {
                memset(planar, 0xa5, sizeof(planar));
                mg_yuv420_render(&image, planar, 289, rgba != 0);
                for (py = 0; py < h; ++py) {
                    for (px = 0; px < w; ++px) {
                        const u8 *a = out + (py * w + px) * 4;
                        const u8 *b = planar + py * 289 + px * 4;
                        if (b[0] != a[rgba ? 2 : 0] || b[1] != a[1] || b[2] != a[rgba ? 0 : 2] || b[3] != 255) bad++;
                    }
                    for (int k = w * 4; k < 289; ++k)
                        if (planar[py * 289 + k] != 0xa5) bad++;
                }
            }
            for (py = 0; py < h; py++)
                for (px = 0; px < w; px++) {
                    const int Y = y[py * 70 + px], U = uv[(py / 2) * 70 + (px & ~1)], V = uv[(py / 2) * 70 + (px & ~1) + 1];
                    const int l = ky * (Y - y0) + 128, terms[3] = { bu * (U - 128), -(gu * (U - 128) + gv * (V - 128)), rv * (V - 128) };
                    const u8 *got = out + (py * w + px) * 4;
                    int ch;
                    for (ch = 0; ch < 3; ch++) {
                        int sum = l + terms[ch], want;
                        want = sum < 0 ? -((-sum + 255) >> 8) : sum >> 8;
                        want = want < 0 ? 0 : want > 255 ? 255 : want;
                        if (got[ch] != want) bad++;
                    }
                    if (got[3] != 255) bad++;
                }
        }
    CHECK_INT(bad, 0);
}

static void test_codec_rgb_rows(void)
{
    /* Two vectors plus a tail. Source and destination both have padding. */
    u8 src[2*144], dst[2*152], expected[2*152];
    megler_codec_picture p = {0};
    p.data = src;
    p.width = 35;
    p.height = 2;
    p.stride = 144;
    for (int i = 0; i < (int)sizeof(src); ++i) src[i] = (u8)(i * 23);
    for (int red = 0; red <= 2; red += 2) {
        p.format = red ? MEGLER_CODEC_BGRA : MEGLER_CODEC_RGBA;
        memset(dst, 0x55, sizeof(dst));
        memset(expected, 0x55, sizeof(expected));
        for (int y = 0; y < 2; ++y) for (int x = 0; x < p.width; ++x) {
            const u8 *s = src + y * p.stride + 4*x;
            u8 *d = expected + y * 152 + 4*x;
            d[0] = s[2-red]; d[1] = s[1]; d[2] = s[red]; d[3] = 255;
        }
        CHECK(mg_mcodec_render(&p, dst, p.width, 2, 152) && !memcmp(dst, expected, sizeof(dst)));
    }
}

/* NV12 to the bitmaps' colours: red in BT.601 and BT.709 at video range, and at full range; and RGBA as it is. */
static void test_codec_colours(void)
{
    u8 y[2], uv[2], rgba[4] = { 10, 20, 30, 40 }, out[8];
    megler_codec_picture p;
    memset(&p, 0, sizeof(p));
    p.format = MEGLER_CODEC_NV12;
    p.width = 2;
    p.height = 1;
    p.data = y;
    p.chroma = uv;
    p.stride = p.chroma_stride = 2;
    y[0] = y[1] = 81, uv[0] = 90, uv[1] = 240;
    p.matrix = MEGLER_CODEC_BT601;
    CHECK(mg_mcodec_render(&p, out, 2, 1, 8) && out[2] >= 253 && out[1] <= 2 && out[0] <= 2 && out[3] == 255 && out[6] == out[2]);
    y[0] = y[1] = 63, uv[0] = 102, uv[1] = 240;
    p.matrix = MEGLER_CODEC_BT709;
    CHECK(mg_mcodec_render(&p, out, 2, 1, 8) && out[2] >= 253 && out[1] <= 2 && out[0] <= 2);
    /* Not said, a small picture: BT.601, under which BT.709's red is a darker one. */
    p.matrix = 0;
    CHECK(mg_mcodec_render(&p, out, 2, 1, 8) && out[2] >= 225 && out[2] <= 240);
    y[0] = y[1] = 76, uv[0] = 85, uv[1] = 255;
    p.matrix = MEGLER_CODEC_BT601;
    p.full_range = true;
    CHECK(mg_mcodec_render(&p, out, 2, 1, 8) && out[2] >= 253 && out[1] <= 2 && out[0] <= 2);
    p.format = MEGLER_CODEC_RGBA;
    p.width = 1;
    p.data = rgba;
    p.stride = 4;
    CHECK(mg_mcodec_render(&p, out, 1, 1, 4) && out[0] == 30 && out[1] == 20 && out[2] == 10 && out[3] == 255);
}

static void test_codecs(void)
{
    say("the decoders behind a Java app's MediaCodec, over a stand-in for the shell's");
    mg_java_media_set_host(NULL);
    CHECK(!mg_mcodec_supported("video/avc") && !mg_mcodec_create("video/avc"));
    mg_java_media_set_host(mg_codec_standin());
    CHECK(mg_mcodec_supported("video/avc") && mg_mcodec_supported("VIDEO/AVC") && mg_mcodec_supported("audio/mp4a-latm") && mg_mcodec_supported("audio/mpeg"));
    CHECK(!mg_mcodec_supported("video/hevc") && !mg_mcodec_supported("video/x-vnd.on2.vp8") && !mg_mcodec_supported(NULL));
    {
        /* The device's limits as the shell says them, the longer side first however it said them; 1920 x 1088 at 30 where it cannot say. */
        megler_codec_limits l;
        static megler_codec_host mute;
        mg_mcodec_limits("video/avc", &l);
        CHECK(l.max_width == 1280 && l.max_height == 720 && l.max_rate == 30 && l.hardware);
        mg_mcodec_limits("video/hevc", &l);
        CHECK(l.max_width == 1920 && l.max_height == 1088 && l.max_rate == 30 && !l.hardware);
        mg_mcodec_limits("audio/mpeg", &l);
        CHECK(l.max_width == 1920 && l.max_height == 1088);
        mute = *mg_codec_standin();
        mute.limits = NULL;
        mg_java_media_set_host(&mute);
        mg_mcodec_limits("video/avc", &l);
        CHECK(l.max_width == 1920 && l.max_height == 1088 && l.max_rate == 30);
        mg_java_media_set_host(mg_codec_standin());
    }
    test_codec_pictures();
    test_codec_sound();
    test_codec_colours();
    test_codec_rgb_rows();
    test_codec_nv12_exact();
    mg_java_media_set_host(NULL);
}

/* A stand-in's limits that say whether H.265 is decoded on the graphics processor (compat_hevc_gpu), and H.264 is. */
static bool g_compat_hevc_gpu;
static MEGLER_CB bool compat_limits(void *user, int kind, megler_codec_limits *out)
{
    (void)user;
    out->max_width = 1920;
    out->max_height = 1088;
    out->max_rate = 30;
    out->hardware = kind == MEGLER_CODEC_H264 || g_compat_hevc_gpu;
    return kind == MEGLER_CODEC_H264 || kind == MEGLER_CODEC_H265;
}

static void compat_prop(const char *name, const char *value, void *user)
{
    char *model = (char *)user;
    if (!strcmp(name, "ro.product.model")) mg_strlcpy(model, value, 64);
}

/* Compatibility profiles (drivers/mg_java_compat.c): TikTok Lite's, only where the phone decodes no H.265 on its graphics processor. */
static void test_compat_profiles(void)
{
    const char *data = megler_data_dir();
    static megler_codec_host host;
    char model[64];
    const char *from, *to, *why;
    int i;
    bool swapped = false;
    say("compatibility profiles: TikTok Lite's where the phone decodes no H.265 on its graphics processor, and nowhere else");
    host = *mg_codec_standin();
    host.limits = compat_limits;
    mg_java_media_set_host(&host);
    g_compat_hevc_gpu = false;
    CHECK(mg_mcodec_gpu_decodes(MEGLER_CODEC_H265) == 0 && mg_mcodec_gpu_decodes(MEGLER_CODEC_H264) == 1);
    mg_java_compat_decide("com.zhiliaoapp.musically.go", 0);
    model[0] = 0;
    mg_java_compat_props_each(compat_prop, model);
    CHECK(mg_java_compat_sdk() == 31 && mg_java_compat_name() && !strcmp(mg_java_compat_name(), "TikTok Lite"));
    CHECK(!strcmp(model, "Redmi Note 7S"));
    for (i = 0; mg_dvm_string_swap_at(i, &from, &to, &why); i++)
        if (!strcmp(from, "x-tt-lite-enable-h265")) swapped = !strcmp(to, "x-tt-lite-enable-h26x") && strstr(why, "TikTok Lite") != NULL;
    CHECK(swapped);
    /* Another app, a phone that decodes H.265 there, one whose shell cannot say: nothing. */
    mg_java_compat_decide("com.zhiliaoapp.musically", 0);
    CHECK(mg_java_compat_sdk() == 0 && !mg_java_compat_name());
    g_compat_hevc_gpu = true;
    CHECK(mg_mcodec_gpu_decodes(MEGLER_CODEC_H265) == 1);
    mg_java_compat_decide("com.zhiliaoapp.musically.go", 0);
    model[0] = 0;
    mg_java_compat_props_each(compat_prop, model);
    CHECK(mg_java_compat_sdk() == 0 && !mg_java_compat_name() && !model[0]);
    host.limits = NULL;
    mg_java_media_set_host(&host);
    CHECK(mg_mcodec_gpu_decodes(MEGLER_CODEC_H265) == -1);
    mg_java_compat_decide("com.zhiliaoapp.musically.go", 0);
    CHECK(mg_java_compat_sdk() == 0);
    /* The flag no-compat-profile keeps it off where it would be on. */
    host.limits = compat_limits;
    g_compat_hevc_gpu = false;
    mg_java_media_set_host(&host);
    if (data && *data) {
        char flags[600], flag[600];
        FILE *f;
        snprintf(flags, sizeof(flags), "%s/flags", data);
        snprintf(flag, sizeof(flag), "%s/flags/no-compat-profile", data);
        mg_path_mkdirs(flags);
        f = fopen(flag, "w");
        if (f) fclose(f);
        mg_java_compat_decide("com.zhiliaoapp.musically.go", 0);
        CHECK(mg_java_compat_sdk() == 0 && !mg_java_compat_name());
        mg_path_remove(flag, NULL);
        mg_java_compat_decide("com.zhiliaoapp.musically.go", 0);
        CHECK(mg_java_compat_sdk() == 31);
    } else {
        say("  (no data folder for the flag no-compat-profile: not tried)");
    }
#ifdef MG_WP81
    mg_java_compat_decide("org.draken.usagi", 21);
    CHECK(mg_java_compat_sdk() == 28 && !strcmp(mg_java_compat_name(), "Usagi"));
    mg_java_compat_decide("org.draken.usagi", 29);
    CHECK(!mg_java_compat_sdk());
    mg_java_compat_decide("org.draken.usagi.other", 21);
    CHECK(!mg_java_compat_sdk());
    mg_java_compat_decide("com.facebook.lite", 23);
    CHECK(mg_java_compat_sdk() == 25);
    mg_java_compat_decide("com.facebook.lite", 26);
    CHECK(!mg_java_compat_sdk());
#endif
    mg_java_compat_decide(NULL, 0);
    CHECK(mg_java_compat_sdk() == 0);
    mg_java_media_set_host(NULL);
}

/* ---------------------------------------------------------------- cameras */

enum { CAM_R, CAM_G, CAM_B, CAM_W };

/* The stand-in's picture as the core holds it (NV21, 320 x 240): every byte of the luma and of the V, U pairs what its quarter says. */
static bool camera_nv21_right(const u8 *p, int w, int h)
{
    static const u8 q[4][3] = { { MG_CAMERA_STANDIN_RED }, { MG_CAMERA_STANDIN_GREEN }, { MG_CAMERA_STANDIN_BLUE }, { MG_CAMERA_STANDIN_WHITE } };
    int x, y;
    for (y = 0; y < h; y++)
        for (x = y ? 0 : 4; x < w; x++)
            if (p[y * w + x] != q[(y < h / 2 ? 0 : 2) + (x < w / 2 ? 0 : 1)][0]) return false;
    for (y = 0; y < h / 2; y++)
        for (x = 0; x < w / 2; x++) {
            const u8 *want = q[(y < h / 4 ? 0 : 2) + (x < w / 4 ? 0 : 1)], *vu = p + w * h + (y * (w / 2) + x) * 2;
            if (vu[0] != want[2] || vu[1] != want[1]) return false;
        }
    return true;
}

/* Whether the four quarters' middles of a picture in the bitmaps' order (B, G, R, A) are the colours named, each channel within 2. */
static bool camera_quarters(const u8 *bgra, int w, int h, const int want[4])
{
    static const int rgb[4][3] = { { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 255 } };
    int i;
    for (i = 0; i < 4; i++) {
        const u8 *p = bgra + ((size_t)((i / 2) * h / 2 + h / 4) * (size_t)w + (size_t)((i % 2) * w / 2 + w / 4)) * 4;
        const int *c = rgb[want[i]];
        if (abs(p[2] - c[0]) > 2 || abs(p[1] - c[1]) > 2 || abs(p[0] - c[2]) > 2 || p[3] != 255) return false;
    }
    return true;
}

/* News from the camera, gathered until one of `want` comes or `ms` pass. */
static int camera_news(mg_jcamera *c, int want, int ms)
{
    int news = 0, i;
    for (i = 0; i < ms / 20 && !(news & want); i++) news |= mg_jcamera_wait(c, 20);
    return news;
}

static i32 camera_number(const u8 *p) { return (i32)(p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24); }

static u8 camera_clamp(int v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }

/*
 * mg_jcamera_render_nv21 against the plain way, a pixel at a time (BT.601 video range, the pixel (dx, dy) of the result the
 * picture's mirrored and turned): every byte of pictures of noise, for each turn with and without the mirror, at sizes that
 * are and are not whole squares of the 32 x 32 it draws in, and at an odd size, which it draws a pixel at a time.
 */
static bool camera_render_exact(void)
{
    static const int sizes[][2] = { { 70, 46 }, { 64, 32 }, { 96, 130 }, { 40, 24 }, { 1280, 720 }, { 7, 5 } };
    u32 seed = 12345;
    bool ok = true;
    size_t s;
    for (s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        const int w = sizes[s][0], h = sizes[s][1], cw = (w + 1) / 2, ch = (h + 1) / 2;
        u8 *nv21 = (u8 *)mg_alloc((size_t)(w * h + cw * ch * 2)), *got = (u8 *)mg_alloc((size_t)(w * h * 4)), *want = (u8 *)mg_alloc((size_t)(w * h * 4));
        int i, r, m;
        for (i = 0; i < w * h + cw * ch * 2; i++) {
            seed = seed * 1103515245u + 12345u;
            nv21[i] = (u8)(seed >> 16);
        }
        for (m = 0; m < 2; m++)
            for (r = 0; r < 4; r++) {
                const int bw = r % 2 ? h : w, bh = r % 2 ? w : h;
                int dx, dy;
                for (dy = 0; dy < bh; dy++)
                    for (dx = 0; dx < bw; dx++) {
                        int fx, fy, l, u, v;
                        u8 *p = want + ((size_t)dy * (size_t)bw + (size_t)dx) * 4;
                        switch (r) {
                        case 1: fx = dy, fy = h - 1 - dx; break;
                        case 2: fx = w - 1 - dx, fy = h - 1 - dy; break;
                        case 3: fx = w - 1 - dy, fy = dx; break;
                        default: fx = dx, fy = dy; break;
                        }
                        if (m) fx = w - 1 - fx;
                        l = 298 * (nv21[fy * w + fx] - 16) + 128;
                        v = nv21[w * h + ((fy / 2) * cw + fx / 2) * 2] - 128;
                        u = nv21[w * h + ((fy / 2) * cw + fx / 2) * 2 + 1] - 128;
                        p[0] = camera_clamp((l + 516 * u) >> 8);
                        p[1] = camera_clamp((l - 100 * u - 208 * v) >> 8);
                        p[2] = camera_clamp((l + 409 * v) >> 8);
                        p[3] = 255;
                    }
                memset(got, 0, (size_t)(w * h * 4));
                if (!mg_jcamera_render_nv21(nv21, w, h, got, bw, bh, bw * 4, r * 90, m == 1) || memcmp(got, want, (size_t)(w * h * 4))) {
                    ok = false;
                    say("  a %dx%d picture turned %d degrees%s is not drawn as a pixel at a time draws it", w, h, r * 90, m ? ", mirrored," : "");
                }
            }
        free(nv21);
        free(got);
        free(want);
    }
    return ok;
}

/*
 * The cameras behind a Java app's android.hardware.Camera (drivers/mg_java_camera.c), over the stand-in for the shell's
 * (mg_camera_standin.c): what the cameras are, opening (refused, busy, no such camera), the stand-in's pictures held as
 * NV21 byte for byte from rows longer than the picture, copied as NV21 and YV12, drawn for a view in the four turns with
 * and without mirroring, focusing and its cancelling, the torch, the pictures' end with stop, and no more pictures than the
 * rate the camera was started at.
 */
static void test_camera(void)
{
    /* The quarters' colours (top left, top right, bottom left, bottom right) after each turn, without and with the mirror. */
    static const int turned[4][4] = { { CAM_R, CAM_G, CAM_B, CAM_W }, { CAM_B, CAM_R, CAM_W, CAM_G }, { CAM_W, CAM_B, CAM_G, CAM_R }, { CAM_G, CAM_W, CAM_R, CAM_B } };
    static const int mirrored[4][4] = { { CAM_G, CAM_R, CAM_W, CAM_B }, { CAM_W, CAM_G, CAM_B, CAM_R }, { CAM_B, CAM_W, CAM_R, CAM_G }, { CAM_R, CAM_B, CAM_G, CAM_W } };
    megler_camera_info info;
    mg_camera_standin_counts k0, k1;
    mg_jcamera *c, *front;
    u8 *nv21, *yv12, *bgra;
    int err = -1, r, m, news;
    i32 first, second;
    bool all;
    say("the cameras behind a Java app's android.hardware.Camera, over a stand-in for the shell's");
    mg_java_camera_set_host(NULL);
    CHECK(mg_jcamera_count() == 0 && mg_jcamera_features() == 0 && !mg_jcamera_open(0, &err));
    mg_java_camera_set_host(mg_camera_standin());
    CHECK_INT(mg_jcamera_count(), 2);
    CHECK(mg_jcamera_info(0, &info) && info.facing == MEGLER_CAMERA_BACK && info.orientation == 90 && info.focus == 1 && info.light == 1);
    CHECK(mg_jcamera_info(1, &info) && info.facing == MEGLER_CAMERA_FRONT && info.orientation == 270 && info.focus == 0 && info.light == 0);
    CHECK(!mg_jcamera_info(2, &info) && !mg_jcamera_info(-1, &info));
    CHECK_INT(mg_jcamera_features(), MG_JCAMERA_ANY | MG_JCAMERA_HAS_BACK | MG_JCAMERA_HAS_FRONT | MG_JCAMERA_HAS_AUTOFOCUS | MG_JCAMERA_HAS_FLASH);
    mg_camera_standin_counts_get(&k0);
    c = mg_jcamera_open(0, &err);
    CHECK(c && err == MEGLER_CAMERA_OK);
    if (!c) return;
    CHECK(mg_jcamera_caps(c)->size_count == 3 && mg_jcamera_caps(c)->sizes[0].width == 1280 && mg_jcamera_caps(c)->sizes[2].height == 240 &&
          mg_jcamera_caps(c)->sizes[2].max_fps == 30 && mg_jcamera_caps(c)->focus && mg_jcamera_caps(c)->torch);
    /* The same camera again is busy; a camera there is not is no camera. */
    CHECK(!mg_jcamera_open(0, &err) && err == MEGLER_CAMERA_BUSY);
    CHECK(!mg_jcamera_open(7, &err) && err == MEGLER_CAMERA_FAILED);
    /* Nothing comes and nothing is held before it streams; focusing is refused. */
    CHECK(mg_jcamera_wait(c, 50) == 0 && mg_jcamera_size(c) == 0 && !mg_jcamera_focus(c, MEGLER_CAMERA_FOCUS_ONCE));
    CHECK(mg_jcamera_start(c, 320, 240, 30));
    news = camera_news(c, MG_JCAMERA_FRAME, 5000);
    CHECK((news & MG_JCAMERA_FRAME) && mg_jcamera_size(c) == (320 << 16 | 240));
    nv21 = (u8 *)mg_alloc(320 * 240 * 3 / 2);
    yv12 = (u8 *)mg_alloc(320 * 240 * 3 / 2);
    bgra = (u8 *)mg_alloc(320 * 240 * 4);
    CHECK_INT(mg_jcamera_frame_bytes(320, 240, 17), 115200);
    CHECK_INT(mg_jcamera_copy(c, nv21, 115199, 17), -1);
    CHECK_INT(mg_jcamera_copy(c, nv21, 115200, 17), 115200);
    first = camera_number(nv21);
    CHECK(first >= 1 && camera_nv21_right(nv21, 320, 240));
    /* YV12: rows of 320 and 160 (both 16-byte aligned here; 100 wide has 112 and 64), V's plane before U's. */
    CHECK_INT(mg_jcamera_frame_bytes(320, 240, 0x32315659), 115200);
    CHECK_INT(mg_jcamera_frame_bytes(100, 10, 0x32315659), 112 * 10 + 64 * 5 * 2);
    CHECK_INT(mg_jcamera_copy(c, yv12, 115200, 0x32315659), 115200);
    CHECK(!memcmp(yv12, nv21, 320 * 240) && yv12[76800] == 240 && yv12[76800 + 159] == 34 && yv12[76800 + 160 * 119] == 110 && yv12[76800 + 19200] == 90 &&
          yv12[76800 + 19200 + 160 * 119 + 159] == 128);
    /* For a view: each turn, mirrored and not, the quarters where the turn puts them; a bitmap of the wrong size refused. */
    all = true;
    for (m = 0; m < 2; m++)
        for (r = 0; r < 4; r++) {
            int w = r % 2 ? 240 : 320, h = r % 2 ? 320 : 240;
            memset(bgra, 0, 320 * 240 * 4);
            if (!mg_jcamera_render(c, bgra, w, h, w * 4, r * 90, m == 1) || !camera_quarters(bgra, w, h, m ? mirrored[r] : turned[r])) {
                all = false;
                say("  the picture turned %d degrees%s is not as it should be", r * 90, m ? ", mirrored," : "");
            }
        }
    CHECK(all);
    CHECK(!mg_jcamera_render(c, bgra, 320, 240, 320 * 4, 90, false));
    CHECK(camera_render_exact());
    /* Held for a view: the same picture drawn from the copy, which stays as it was while the camera goes on. */
    CHECK(mg_jcamera_view_size(c) == 0 && mg_jcamera_hold_view(c) && mg_jcamera_view_size(c) == (320 << 16 | 240));
    {
        u8 *a = (u8 *)mg_alloc(320 * 240 * 4);
        CHECK(mg_jcamera_render(c, a, 240, 320, 240 * 4, 90, false) && mg_jcamera_render_view(c, bgra, 240, 320, 240 * 4, 90, false) &&
              !memcmp(a, bgra, 320 * 240 * 4));
        free(a);
    }
    /* The next picture has a higher number. */
    news = camera_news(c, MG_JCAMERA_FRAME, 5000);
    CHECK((news & MG_JCAMERA_FRAME) && mg_jcamera_copy(c, nv21, 115200, 17) == 115200 && (second = camera_number(nv21)) > first && camera_nv21_right(nv21, 320, 240));
    /* Focusing once: in focus. Asked and cancelled: no answer after the cancel. */
    CHECK(mg_jcamera_focus(c, MEGLER_CAMERA_FOCUS_ONCE));
    CHECK(camera_news(c, MG_JCAMERA_FOCUSED, 5000) & MG_JCAMERA_FOCUSED);
    CHECK(mg_jcamera_focus(c, MEGLER_CAMERA_FOCUS_MACRO) && mg_jcamera_focus(c, MEGLER_CAMERA_FOCUS_NONE));
    CHECK(!(camera_news(c, MG_JCAMERA_FOCUSED, 300) & (MG_JCAMERA_FOCUSED | MG_JCAMERA_NOT_FOCUSED)));
    CHECK(mg_jcamera_focus(c, MEGLER_CAMERA_FOCUS_CONTINUOUS) && (camera_news(c, MG_JCAMERA_FOCUSED, 5000) & MG_JCAMERA_FOCUSED));
    /* The torch, on and off; and off when the camera stops. */
    mg_jcamera_torch(c, true);
    mg_camera_standin_counts_get(&k1);
    CHECK(k1.torch);
    mg_jcamera_stop(c);
    mg_camera_standin_counts_get(&k1);
    CHECK(!k1.torch && k1.stopped == k0.stopped + 1 && k1.width == 320 && k1.height == 240 && k1.fps == 30);
    /* Stopped: no more pictures. */
    mg_sleep_ns(100000000ull);
    mg_camera_standin_counts_get(&k0);
    CHECK(!(camera_news(c, MG_JCAMERA_FRAME, 200) & MG_JCAMERA_FRAME));
    mg_camera_standin_counts_get(&k1);
    CHECK_INT(k1.frames, k0.frames);
    /* The front camera beside it: fixed focus, no torch; its picture mirrored and turned as an app shows it (90 for 270). */
    front = mg_jcamera_open(1, &err);
    CHECK(front && !mg_jcamera_caps(front)->focus && !mg_jcamera_caps(front)->torch && mg_jcamera_caps(front)->size_count == 2);
    if (front) {
        CHECK(mg_jcamera_start(front, 640, 480, 15));
        CHECK((camera_news(front, MG_JCAMERA_FRAME, 5000) & MG_JCAMERA_FRAME) && mg_jcamera_size(front) == (640 << 16 | 480));
        free(bgra);
        bgra = (u8 *)mg_alloc(640 * 480 * 4);
        CHECK(mg_jcamera_render(front, bgra, 480, 640, 480 * 4, 90, true) && camera_quarters(bgra, 480, 640, mirrored[1]));
        CHECK(!mg_jcamera_focus(front, MEGLER_CAMERA_FOCUS_ONCE));
        mg_jcamera_close(front);
    }
    mg_jcamera_close(c);
    /*
     * Closed, a camera opens again. Started at 10 frames a second, which the stand-in's slowest (15) is faster than: the pictures
     * that come sooner than the rate asked for are dropped before they are copied, and each picture is kept or dropped.
     */
    c = mg_jcamera_open(0, &err);
    CHECK(c != NULL);
    if (c) {
        i64 kept, dropped;
        mg_camera_standin_counts_get(&k0);
        CHECK(mg_jcamera_start(c, 320, 240, 10));
        mg_sleep_ns(1500000000ull);
        mg_jcamera_stop(c);
        mg_camera_standin_counts_get(&k1);
        mg_jcamera_counts(c, &kept, &dropped);
        say("  started at 10 frames a second on a camera of 15: %lld pictures kept, %lld dropped", (long long)kept, (long long)dropped);
        CHECK(k1.fps == 15 && kept > 0 && dropped > 0 && kept + dropped == k1.frames - k0.frames);
        mg_jcamera_close(c);
    }
    /* Refused, it does not open, and says so. */
    mg_camera_standin_refuse(true);
    CHECK(!mg_jcamera_open(0, &err) && err == MEGLER_CAMERA_DENIED);
    mg_camera_standin_refuse(false);
    /* What the app leaves open is closed when it ends. */
    mg_camera_standin_counts_get(&k0);
    c = mg_jcamera_open(0, &err);
    CHECK(c && mg_jcamera_start(c, 640, 480, 30));
    mg_java_camera_close_all();
    mg_camera_standin_counts_get(&k1);
    CHECK(k1.closed == k0.closed + 1 && k1.stopped == k0.stopped + 1 && (mg_jcamera_wait(c, 10) & MG_JCAMERA_GONE));
    free(nv21);
    free(yv12);
    free(bgra);
    mg_java_camera_set_host(NULL);
}

/* libcamera2ndk's ACameraIdList and ACameraMetadata_const_entry as native code reads them. */
typedef struct t_camera_ids {
    int n;
    const char **ids;
} t_camera_ids;

typedef struct t_camera_entry {
    u32 tag;
    u8 type;
    u32 count;
    const void *data;
} t_camera_entry;

/*
 * libcamera2ndk's camera manager (drivers/mg_java_camera_ndk.c), called by the names native code binds against, over the
 * stand-in for the shell's cameras: a list written, empty, with no cameras (it was not written at all when the loader's stub
 * answered, and T-Bank's libi.so read through it); the ids; each camera's characteristics as libi.so reads them (which way
 * it faces, the hardware level, not a logical multi-camera) and a few more of each type; what is not there and what is
 * refused; a copy.
 */
static void test_camera_ndk(void)
{
    void *(*create)(void) = (void *(*)(void))mg_bionic_find("ACameraManager_create");
    void (*destroy)(void *) = (void (*)(void *))mg_bionic_find("ACameraManager_delete");
    int (*id_list)(void *, t_camera_ids **) = (int (*)(void *, t_camera_ids **))mg_bionic_find("ACameraManager_getCameraIdList");
    void (*delete_list)(t_camera_ids *) = (void (*)(t_camera_ids *))mg_bionic_find("ACameraManager_deleteCameraIdList");
    int (*chars)(void *, const char *, void **) = (int (*)(void *, const char *, void **))mg_bionic_find("ACameraManager_getCameraCharacteristics");
    int (*get)(const void *, u32, t_camera_entry *) = (int (*)(const void *, u32, t_camera_entry *))mg_bionic_find("ACameraMetadata_getConstEntry");
    int (*all_tags)(const void *, i32 *, const u32 **) = (int (*)(const void *, i32 *, const u32 **))mg_bionic_find("ACameraMetadata_getAllTags");
    void *(*copy)(const void *) = (void *(*)(const void *))mg_bionic_find("ACameraMetadata_copy");
    void (*md_free)(void *) = (void (*)(void *))mg_bionic_find("ACameraMetadata_free");
    bool (*multi)(const void *, size_t *, const char *const **) = (bool (*)(const void *, size_t *, const char *const **))mg_bionic_find("ACameraMetadata_isLogicalMultiCamera");
    t_camera_ids *ids = NULL;
    t_camera_entry e;
    void *m, *back = NULL, *front = NULL, *c = NULL;
    const u32 *tags = NULL;
    const char *const *phys = NULL;
    size_t nphys = 7;
    i32 ntags = 0;
    say("libcamera2ndk's camera manager over a stand-in for the shell's cameras");
    CHECK(create && destroy && id_list && delete_list && chars && get && all_tags && copy && md_free && multi);
    if (!create || !destroy || !id_list || !delete_list || !chars || !get || !all_tags || !copy || !md_free || !multi) return;
    /* No cameras: a list all the same, of none; no camera "0". */
    mg_java_camera_set_host(NULL);
    m = create();
    CHECK(m != NULL);
    CHECK(id_list(m, &ids) == 0 && ids && ids->n == 0 && ids->ids);
    delete_list(ids);
    CHECK(chars(m, "0", &c) == -10001 && c == NULL);
    /* The stand-in's two: "0" at the back, "1" at the front. */
    mg_java_camera_set_host(mg_camera_standin());
    ids = NULL;
    CHECK(id_list(m, &ids) == 0 && ids && ids->n == 2 && ids->ids && !strcmp(ids->ids[0], "0") && !strcmp(ids->ids[1], "1"));
    CHECK(id_list(NULL, &ids) == -10001 && id_list(m, NULL) == -10001);
    if (ids && ids->n == 2) {
        CHECK(chars(m, ids->ids[0], &back) == 0 && back);
        CHECK(chars(m, ids->ids[1], &front) == 0 && front);
    }
    delete_list(ids);
    CHECK(chars(m, "2", &c) == -10001 && chars(m, "01", &c) == -10001 && chars(m, "x", &c) == -10001 && chars(m, NULL, &c) == -10001 && c == NULL);
    if (back && front) {
        /* ACAMERA_LENS_FACING (a byte: BACK 1, FRONT 0) and ACAMERA_INFO_SUPPORTED_HARDWARE_LEVEL (LEGACY 2), as libi.so asks. */
        CHECK(get(back, 0x80005, &e) == 0 && e.tag == 0x80005 && e.type == 0 && e.count == 1 && ((const u8 *)e.data)[0] == 1);
        CHECK(get(front, 0x80005, &e) == 0 && ((const u8 *)e.data)[0] == 0);
        CHECK(get(back, 0x150000, &e) == 0 && e.type == 0 && e.count == 1 && ((const u8 *)e.data)[0] == 2);
        CHECK(!multi(back, &nphys, &phys) && !multi(front, &nphys, &phys) && nphys == 7 && phys == NULL);
        /* ACAMERA_SENSOR_ORIENTATION (int32), ACAMERA_FLASH_INFO_AVAILABLE, the focus modes, the sensor's size (floats), the
           exposure step (a rational): the stand-in's back camera focuses and has a light, its front one neither. */
        CHECK(get(back, 0xE000E, &e) == 0 && e.type == 1 && e.count == 1 && *(const i32 *)e.data == 90);
        CHECK(get(front, 0xE000E, &e) == 0 && *(const i32 *)e.data == 270);
        CHECK(get(back, 0x50000, &e) == 0 && ((const u8 *)e.data)[0] == 1 && get(front, 0x50000, &e) == 0 && ((const u8 *)e.data)[0] == 0);
        CHECK(get(back, 0x10017, &e) == 0 && e.count == 4 && ((const u8 *)e.data)[3] == 4);
        CHECK(get(front, 0x10017, &e) == 0 && e.count == 1 && ((const u8 *)e.data)[0] == 0);
        CHECK(get(back, 0xF0005, &e) == 0 && e.type == 2 && e.count == 2 && ((const float *)e.data)[0] == 4.8f && ((const float *)e.data)[1] == 3.6f);
        CHECK(get(back, 0x10016, &e) == 0 && e.type == 5 && e.count == 1 && ((const i32 *)e.data)[0] == 1 && ((const i32 *)e.data)[1] == 2);
        /* Not there: a logical camera's physical ids, the stream configurations (an open camera's). Refused: no metadata, no entry. */
        CHECK(get(back, 0x1A0000, &e) == -10004 && get(back, 0xD000A, &e) == -10004);
        CHECK(get(NULL, 0x80005, &e) == -10001 && get(back, 0x80005, NULL) == -10001);
        CHECK(all_tags(back, &ntags, &tags) == 0 && ntags > 20 && tags && tags[0] == 0x80005 && all_tags(back, NULL, &tags) == -10001);
        c = copy(back);
        CHECK(c && c != back && get(c, 0x80005, &e) == 0 && ((const u8 *)e.data)[0] == 1 && e.data != NULL);
        md_free(c);
        CHECK(copy(NULL) == NULL);
    }
    md_free(back);
    md_free(front);
    destroy(m);
    mg_java_camera_set_host(NULL);
}

/* The battery the core answers for (run/mg_run.h): a full one on mains until one is set, then the one set, made safe to divide by and to read as text. */
static void test_battery(void)
{
    mg_battery b, set;
    say("the battery");
    memset(&b, 0, sizeof(b));
    mg_battery_read(&b);
    CHECK(b.level == 100 && b.scale == 100 && b.status == 5 && b.plugged == 1 && b.health == 2 && b.voltage_mv == 4200 && b.temperature == 250 && b.present && !strcmp(b.technology, "Li-ion"));
    memset(&set, 0, sizeof(set));
    set.level = 12;
    set.status = 3;
    set.health = 2;
    set.voltage_mv = 3600;
    set.temperature = -52;
    set.present = true;
    memset(set.technology, 'x', sizeof(set.technology));
    mg_battery_set(&set);
    mg_battery_read(&b);
    CHECK(b.level == 12 && b.scale == 100 && b.status == 3 && b.plugged == 0 && b.voltage_mv == 3600 && b.temperature == -52 && b.present);
    CHECK(strlen(b.technology) == sizeof(b.technology) - 1);
    mg_battery_set(NULL);
    mg_battery_read(&b);
    CHECK(b.level == 100 && b.plugged == 1 && !strcmp(b.technology, "Li-ion"));
    {
        /*
         * The shell's battery (megler.h): what a phone with Windows says, and the rest filled in. And the count of changes an app is
         * told of: one for each time the level, the status or the plug became another, none for the same again or for the
         * voltage alone.
         */
        megler_battery phone;
        u32 changes = mg_battery_changes();
        memset(&phone, 0, sizeof(phone));
        phone.level = 50;
        phone.status = 3;
        phone.temperature = INT_MIN;
        phone.present = true;
        megler_set_battery(&phone);
        mg_battery_read(&b);
        CHECK(b.level == 50 && b.scale == 100 && b.status == 3 && b.plugged == 0 && b.health == 2 && b.voltage_mv == 3800 && b.temperature == 250 && b.present
              && !strcmp(b.technology, "Li-ion"));
        CHECK(mg_battery_changes() == changes + 1);
        megler_set_battery(&phone);
        CHECK(mg_battery_changes() == changes + 1);
        phone.voltage_mv = 3777;
        phone.temperature = -15;
        megler_set_battery(&phone);
        mg_battery_read(&b);
        CHECK(b.voltage_mv == 3777 && b.temperature == -15 && mg_battery_changes() == changes + 1);
        phone.plugged = 2;
        phone.status = 2;
        megler_set_battery(&phone);
        CHECK(mg_battery_changes() == changes + 2);
        /* What cannot be is brought to what can. */
        phone.level = 140;
        phone.status = 9;
        phone.plugged = -1;
        phone.present = false;
        megler_set_battery(&phone);
        mg_battery_read(&b);
        CHECK(b.level == 100 && b.status == 1 && b.plugged == 0 && b.health == 1 && !b.present);
        megler_set_battery(NULL);
        mg_battery_read(&b);
        CHECK(b.level == 100 && b.status == 5 && b.plugged == 1 && b.voltage_mv == 4200);
    }
}

/*
 * The network the core answers for (run/mg_run.h, megler_set_network): the Internet over a Wi-Fi network that is not metered,
 * netId 100, until the shell says another; a network that comes after none, or over another transport, a netId of its own;
 * none keeping the one that went; each change counted once, and the same again, or another transport with no network, none.
 */
static void test_network(void)
{
    mg_network n;
    megler_network set;
    u32 changes;
    say("the network");
    mg_network_read(&n);
    CHECK(n.access == MEGLER_NETWORK_INTERNET && n.transport == MEGLER_NETWORK_WIFI && !n.metered && !n.roaming && n.net_id >= 100);
    megler_set_network(NULL);
    mg_network_read(&n);
    {
        const int first = n.net_id;
        changes = mg_network_changes();
        memset(&set, 0, sizeof(set));
        set.access = MEGLER_NETWORK_INTERNET;
        set.transport = MEGLER_NETWORK_WIFI;
        megler_set_network(&set);
        mg_network_read(&n);
        CHECK(mg_network_changes() == changes && n.net_id == first);
        /* Gone: the Wi-Fi's network is what was lost; gone again over another transport is the same. */
        set.access = MEGLER_NETWORK_NONE;
        megler_set_network(&set);
        set.transport = MEGLER_NETWORK_CELLULAR;
        megler_set_network(&set);
        mg_network_read(&n);
        CHECK(mg_network_changes() == changes + 1 && n.access == MEGLER_NETWORK_NONE && n.transport == MEGLER_NETWORK_WIFI && n.net_id == first);
        /* The cellular network, metered: another network. Roaming on it: the same one, changed. */
        set.access = MEGLER_NETWORK_INTERNET;
        set.metered = true;
        megler_set_network(&set);
        mg_network_read(&n);
        CHECK(mg_network_changes() == changes + 2 && n.transport == MEGLER_NETWORK_CELLULAR && n.metered && n.net_id == first + 1);
        set.roaming = true;
        megler_set_network(&set);
        mg_network_read(&n);
        CHECK(mg_network_changes() == changes + 3 && n.roaming && n.net_id == first + 1);
        /* A Wi-Fi network behind a captive portal takes its place, then reaches the Internet: one network, then changed. */
        set.transport = MEGLER_NETWORK_WIFI;
        set.access = MEGLER_NETWORK_CONSTRAINED;
        set.metered = set.roaming = false;
        megler_set_network(&set);
        mg_network_read(&n);
        CHECK(mg_network_changes() == changes + 4 && n.access == MEGLER_NETWORK_CONSTRAINED && n.net_id == first + 2);
        set.access = MEGLER_NETWORK_INTERNET;
        megler_set_network(&set);
        mg_network_read(&n);
        CHECK(mg_network_changes() == changes + 5 && n.access == MEGLER_NETWORK_INTERNET && n.net_id == first + 2);
        /* What cannot be is brought to what can; NULL is the network before any call, which this is already. */
        set.access = 9;
        set.transport = -3;
        megler_set_network(&set);
        CHECK(mg_network_changes() == changes + 5);
        megler_set_network(NULL);
        mg_network_read(&n);
        CHECK(mg_network_changes() == changes + 5 && n.access == MEGLER_NETWORK_INTERNET && n.transport == MEGLER_NETWORK_WIFI && !n.metered && n.net_id == first + 2);
    }
}

/*
 * The thread an app's sound callbacks come on (ndk/mg_audio.c's mixer: OpenSL ES buffer queues' callbacks, AAudio's data
 * callbacks) has the stack Android's has, pthread's default megabyte. A game mixes its sound in the callback with what
 * it likes in its frames -- Smash Hit two of 128 KB, one inside the other once a channel plays -- and on the 256 KB the
 * thread had, the second's first store was below the stack: on the phone a fault Windows has no stack to dispatch, and
 * the game closed after its splash screen with nothing said (0.1.0.690). Here a voice's buffer ends, and what its
 * callback finds is the thread's stack as the host says it and, where 700 KB of it lie below, a frame of 600 KB written
 * far end first. (A PC's Windows gives a thread the stack asked for; glibc may hand it a larger one an ended thread
 * left.)
 */
static volatile i32 g_audio_cb_done;
static size_t g_audio_cb_stack;
static int g_audio_cb_frame;

static MG_NOINLINE int audio_cb_frame(int seed)
{
    volatile unsigned char buf[600 * 1024];
    buf[sizeof(buf) - 1] = (unsigned char)(seed + 1);
    buf[0] = (unsigned char)seed;
    buf[300000] = 7;
    return buf[0] + buf[sizeof(buf) - 1] + buf[300000];
}

static void audio_cb(mg_voice *v, void *user)
{
    void *lo = NULL, *hi = NULL;
    volatile int here = 0;
    (void)v;
    (void)user;
    if (g_audio_cb_done) return;
    mg_thread_stack_bounds(&lo, &hi);
    g_audio_cb_stack = (size_t)((u8 *)hi - (u8 *)lo);
    if (lo && (u8 *)&here > (u8 *)lo && (size_t)((u8 *)&here - (u8 *)lo) >= 700 * 1024) g_audio_cb_frame = audio_cb_frame(10 + here);
    mg_atomic_xchg(&g_audio_cb_done, 1);
}

static void test_audio_callback_stack(void)
{
    static i16 pcm[2 * MG_AUDIO_CHUNK];
    mg_voice *v = mg_voice_create(MG_AUDIO_RATE, 2, 16, false);
    int waited;
    say("the thread of an app's sound callbacks: a megabyte of stack, as Android's has");
    CHECK(v != NULL);
    if (!v) return;
    mg_voice_set_done(v, audio_cb, NULL);
    CHECK(mg_voice_enqueue(v, pcm, sizeof(pcm)));
    mg_voice_set_playing(v, true);
    /* (Ten seconds at most; the buffer is ten milliseconds.) */
    for (waited = 0; waited < 1000 && !g_audio_cb_done; waited++) mg_sleep_ns(10000000ull);
    CHECK(g_audio_cb_done == 1);
    say("  a stack of %u KB, the frame %d", (unsigned)(g_audio_cb_stack >> 10), g_audio_cb_frame);
    CHECK(g_audio_cb_stack >= ((size_t)1 << 20));
    CHECK_INT(g_audio_cb_frame, 28);
    mg_voice_destroy(v);
}

/*
 * A voice's queue holds as many buffers as it was given (mg_voice_set_queue_max): an OpenSL ES buffer queue's numBuffers,
 * past which Android's Enqueue says SL_RESULT_BUFFER_INSUFFICIENT. It took 64 whatever the app had asked for, and an app
 * that enqueues its ring of buffers until the queue is full could write into one still waiting to be played.
 */
static void test_audio_queue_max(void)
{
    static i16 pcm[3][2 * MG_AUDIO_CHUNK];
    mg_voice *v = mg_voice_create(MG_AUDIO_RATE, 2, 16, false);
    say("a voice's queue holds the buffers it was given, an OpenSL ES queue's numBuffers, and no more");
    CHECK(v != NULL);
    if (!v) return;
    mg_voice_set_queue_max(v, 2);
    CHECK(mg_voice_enqueue(v, pcm[0], sizeof(pcm[0])));
    CHECK(mg_voice_enqueue(v, pcm[1], sizeof(pcm[1])));
    CHECK(!mg_voice_enqueue(v, pcm[2], sizeof(pcm[2])));
    CHECK_INT(mg_voice_queued(v), 2);
    mg_voice_clear(v);
    CHECK(mg_voice_enqueue(v, pcm[2], sizeof(pcm[2])));
    /* (0: as many as a voice holds.) */
    mg_voice_set_queue_max(v, 0);
    CHECK(mg_voice_enqueue(v, pcm[0], sizeof(pcm[0])));
    CHECK(mg_voice_enqueue(v, pcm[1], sizeof(pcm[1])));
    CHECK_INT(mg_voice_queued(v), 3);
    mg_voice_destroy(v);
}

/*
 * The mixer's limiter (mg_audio_limit): a mix within full scale passes as it is -- a song mastered near full scale had its
 * peaks over 0.9 bent and the gain stepping at every 10 ms chunk (Spotify on 0.1.0.952: a buzz, "as if too loud") -- and a
 * mix past it (voices summed) is brought under full scale with no step between neighbouring frames, a chunk's edge included.
 */
static void test_audio_limit(void)
{
    static float mix[2 * MG_AUDIO_CHUNK];
    static i16 out[3][2 * MG_AUDIO_CHUNK];
    float gain = 1.0f;
    int i, k, worst = 0, step = 0, prev = 0, top = 0;
    say("the mixer's limiter: a mix within full scale as it is, one past it brought down without steps");
    for (i = 0; i < MG_AUDIO_CHUNK; i++)
        mix[2 * i] = mix[2 * i + 1] = 0.97f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / (float)MG_AUDIO_RATE);
    for (k = 0; k < 3; k++) {
        mg_audio_limit(mix, out[k], MG_AUDIO_CHUNK, &gain);
        for (i = 0; i < 2 * MG_AUDIO_CHUNK; i++) {
            int d = out[k][i] - (i32)(mix[i] * 32767.0f);
            if (d < 0) d = -d;
            if (d > worst) worst = d;
        }
    }
    say("  a song's peak at 0.97: at most %d off, the gain %.3f", worst, (double)gain);
    CHECK(worst <= 1);
    CHECK(gain == 1.0f);
    gain = 1.0f;
    for (i = 0; i < 2 * MG_AUDIO_CHUNK; i++) mix[i] = 1.6f;
    for (k = 0; k < 3; k++) {
        mg_audio_limit(mix, out[k], MG_AUDIO_CHUNK, &gain);
        for (i = 0; i < MG_AUDIO_CHUNK; i++) {
            const int v = out[k][2 * i], d = v > prev ? v - prev : prev - v;
            if ((k || i) && d > step) step = d;
            if (v > top) top = v;
            prev = v;
        }
    }
    say("  two voices summed to 1.6: the largest step between frames %d, the top %d, the gain %.3f", step, top, (double)gain);
    CHECK(step <= 64);
    CHECK(top <= 32767 && top >= 32000);
    CHECK(gain > 0.62f && gain < 0.63f);
}


/*
 * Whether the app is heard (mg_audio_heard_within): the mixer says of each chunk whether a sample of it is not zero in the
 * output's 16 bits. A voice that plays silence is not heard, one that plays a tone is, and no more a moment after its last
 * buffer. The Java driver's sampler rests by it while an app in the background is silent, and the shell stops its output
 * by the same measure of its own (AudioHost): a Twitter, a Telegram and a Facebook Lite that played nothing were "playing"
 * to Windows for hours, a hundred blocks of silence a second, and never suspended (0.1.0.695, 0.1.0.696).
 */
static void test_audio_heard(void)
{
    static i16 quiet[2 * MG_AUDIO_CHUNK * 20], tone[2 * MG_AUDIO_CHUNK * 20];
    mg_voice *v = mg_voice_create(MG_AUDIO_RATE, 2, 16, false);
    bool heard = false, silent = false;
    int waited, i;
    say("whether the app is heard: a voice's silence is not, its tone is, and no more once the tone has ended");
    CHECK(v != NULL);
    if (!v) return;
    for (i = 0; i < (int)MG_COUNT(tone); i++) tone[i] = (i16)((i & 2) ? 8000 : -8000);
    /* 200 ms of silence, played to its end: nothing was heard in its last 100 ms. */
    CHECK(mg_voice_enqueue(v, quiet, sizeof(quiet)));
    mg_voice_set_playing(v, true);
    for (waited = 0; waited < 1000 && mg_voice_queued(v); waited++) mg_sleep_ns(10000000ull);
    CHECK_INT(mg_voice_queued(v), 0);
    CHECK(!mg_audio_heard_within(100));
    /* 200 ms of a tone: heard. (Asked of the last five seconds, so that a test thread kept waiting does not miss it.) */
    CHECK(mg_voice_enqueue(v, tone, sizeof(tone)));
    for (waited = 0; waited < 1000 && !heard; waited++) {
        heard = mg_audio_heard_within(5000);
        if (!heard) mg_sleep_ns(10000000ull);
    }
    CHECK(heard);
    /* And once it has ended, the mixer's time goes on in silence: not heard in the last 300 ms, still heard in the last minute. */
    for (waited = 0; waited < 1000 && mg_voice_queued(v); waited++) mg_sleep_ns(10000000ull);
    for (waited = 0; waited < 1000 && !silent; waited++) {
        silent = !mg_audio_heard_within(300);
        if (!silent) mg_sleep_ns(10000000ull);
    }
    CHECK(silent);
    CHECK(mg_audio_heard_within(60000));
    mg_voice_destroy(v);
}

/*
 * A sine played through a voice comes out of the mixer as one sine, across the voice's buffers' ends and the mixer's
 * chunks: no sample of it dropped, doubled or out of its place. As an app feeds an OpenSL ES queue of two buffers, 1000
 * frames each (so that their ends fall inside the mixer's 441-frame chunks): two buffers filled in turn, or one memory
 * queued twice and filled anew in each callback -- which Android allows, its player calling the callback for a buffer
 * before it reads anything of the next. UNDERTALE's GameMaker runner does that, and here the next buffer's start was its
 * old sound up to the chunk's end: a jump at almost every buffer's end and at a chunk's after it (0.1.0.884, issue #85).
 * At the mixer's rate and at 48 kHz (each frame then between two of the voice's, the last of a buffer with the next's
 * first).
 */
enum { AC_FRAMES = 1000, AC_HEARD = 16384 };
static struct {
    i16 buf[2][2 * AC_FRAMES];
    bool same;                         /* one memory, queued again and again */
    int which;
    double w;                          /* radians a frame of the voice */
    u32 made;                          /* frames of the sine made */
    float heard[AC_HEARD];             /* the mix's left, from its first sound */
    volatile i32 heard_frames, callbacks;
} g_ac;

static i16 ac_sample(u32 frame) { return (i16)(16000.0 * sin(1.0 + g_ac.w * (double)frame)); }

static void ac_fill(i16 *b)
{
    int k;
    for (k = 0; k < AC_FRAMES; k++, g_ac.made++) b[2 * k] = b[2 * k + 1] = ac_sample(g_ac.made);
}

static void ac_done(mg_voice *v, void *user)
{
    i16 *b = g_ac.buf[g_ac.same ? 0 : g_ac.which];
    (void)user;
    g_ac.which ^= 1;
    ac_fill(b);
    mg_voice_enqueue(v, b, sizeof(g_ac.buf[0]));
    mg_atomic_xchg(&g_ac.callbacks, g_ac.callbacks + 1);
}

static void ac_tap(void *user, const float *mix, int frames)
{
    int k, n = g_ac.heard_frames;
    (void)user;
    for (k = 0; k < frames && n < AC_HEARD; k++)
        if (n || mix[2 * k] != 0.0f) g_ac.heard[n++] = mix[2 * k];
    mg_atomic_xchg(&g_ac.heard_frames, n);
}

static void test_audio_continuity_case(int rate, bool same)
{
    const u32 step = (u32)(((u64)rate << 16) / MG_AUDIO_RATE);
    double worst = 0;
    int waited, k, at = -1;
    mg_voice *v = mg_voice_create(rate, 2, 16, false);
    CHECK(v != NULL);
    if (!v) return;
    memset(&g_ac, 0, sizeof(g_ac));
    g_ac.same = same;
    g_ac.w = 2.0 * 3.14159265358979323846 * 600.0 / (double)rate;
    mg_voice_set_queue_max(v, 2);
    mg_voice_set_done(v, ac_done, NULL);
    ac_fill(g_ac.buf[0]);
    if (!same) ac_fill(g_ac.buf[1]);
    mg_audio_tap(ac_tap, NULL);
    CHECK(mg_voice_enqueue(v, g_ac.buf[0], sizeof(g_ac.buf[0])));
    CHECK(mg_voice_enqueue(v, g_ac.buf[same ? 0 : 1], sizeof(g_ac.buf[0])));
    mg_voice_set_playing(v, true);
    for (waited = 0; waited < 1000 && g_ac.heard_frames < AC_HEARD; waited++) mg_sleep_ns(10000000ull);
    mg_voice_set_playing(v, false);
    mg_audio_tap(NULL, NULL);
    mg_voice_destroy(v);
    mg_sleep_ns(30000000ull);
    CHECK_INT(g_ac.heard_frames, AC_HEARD);
    /* (A buffer's end for every AC_FRAMES frames of the voice the mix went through, the last one or two perhaps not yet.) */
    CHECK(g_ac.callbacks >= (i32)((u64)AC_HEARD * step / 65536 / AC_FRAMES) - 1);
    /*
     * Frame k of the mix is the voice's at k steps of 16.16 from its first, or the line between the two either side: what
     * the sine's own samples give, but for a float's rounding.
     */
    for (k = 0; k < g_ac.heard_frames; k++) {
        const u64 p = (u64)k * step;
        const double s0 = ac_sample((u32)(p >> 16)) / 32768.0, s1 = ac_sample((u32)(p >> 16) + 1) / 32768.0;
        const double e = fabs((double)g_ac.heard[k] - (s0 + (s1 - s0) * (double)(p & 0xFFFF) / 65536.0));
        if (e > worst) {
            worst = e;
            at = k;
        }
    }
    say("  %d Hz, %s: %d callbacks, the worst sample off the sine by %.6f (frame %d of the mix, %d into a chunk)", rate,
        same ? "one memory queued again" : "two buffers in turn", (int)g_ac.callbacks, worst, at, at % MG_AUDIO_CHUNK);
    CHECK(worst < 0.0005);
}

static void test_audio_continuity(void)
{
    say("a sine through a voice comes out whole, across its buffers' ends and the mixer's chunks (an app's memory queued again)");
    test_audio_continuity_case(MG_AUDIO_RATE, true);
    test_audio_continuity_case(48000, true);
    test_audio_continuity_case(48000, false);
    test_audio_continuity_case(22050, true);
}

/*
 * libxaac's decoder that could not have all its memory (a 32-bit process short of addresses) is let go of without a call
 * into it: mg_xaac_close told it its input was over, and libxaac wrote through null there (Instagram, 0.1.0.880 and 885).
 * Each of the decoder's allocations fails once in turn; the open says no, or makes a decoder that decodes.
 */
static void test_xaac_short_of_memory(void)
{
    static const u8 asc[] = { 0x12, 0x10 }; /* AAC LC, 44100 Hz, two channels */
    int k, refused = 0, made = 0;
    say("libxaac's decoder, its memory refused at each of its allocations in turn");
    for (k = 1; k <= 16; k++) {
        mg_xaac *x;
        mg_xaac_test_fail_alloc(k);
        x = mg_xaac_open(asc, sizeof(asc), NULL);
        mg_xaac_test_fail_alloc(0);
        if (x) {
            made++;
            mg_xaac_close(x);
        } else {
            refused++;
        }
    }
    CHECK(refused >= 3 && made >= 1);
}

/* A codec host whose decoders are never had (a Windows without one): AAC is libxaac's then (mg_java_media.c, audio_open). */
static MEGLER_CB bool no_codec_supports(void *user, int kind)
{
    (void)user;
    (void)kind;
    return true;
}

static MEGLER_CB void *no_codec_open(void *user, int kind, const megler_codec_format *format)
{
    (void)user;
    (void)kind;
    (void)format;
    return NULL;
}

/*
 * libxaac's decoder that could not be made again at a flush (memory short): dead, nothing of it kept, and every later call
 * safe. Until 0.1.0.941 the flush kept `made` from the decoder before, the close told the half-made one its input was over,
 * and libxaac wrote through null (Facebook on 940: "could not be made again at a flush", then a fault in mg_xaac_close
 * under mg_mcodec_destroy). Each of the new decoder's allocations fails once in turn; the codec behind MediaCodec says it
 * has failed (mg_mcodec_failed: the app's MediaCodec goes to its error state) and is destroyed without a fault.
 */
static void test_xaac_flush_short_of_memory(void)
{
    static const u8 asc[] = { 0x12, 0x10 }; /* AAC LC, 44100 Hz, two channels */
    static const u8 unit[] = { 0x21, 0x10, 0x04, 0x60, 0x8C, 0x1C }; /* any bytes: a dead decoder must not look at them */
    const u8 *csd[3] = { asc, NULL, NULL };
    const size_t csd_size[3] = { sizeof(asc), 0, 0 };
    megler_codec_host host;
    mg_mcodec *c;
    i64 info[3];
    size_t bytes = 0;
    int k, dead = 0, again = 0;
    say("libxaac's decoder made again at a flush, its memory refused at each of its allocations in turn");
    for (k = 1; k <= 16; k++) {
        mg_xaac *x = mg_xaac_open(asc, sizeof(asc), NULL);
        i32 frames = -1;
        CHECK(x != NULL);
        if (!x) return;
        CHECK(!mg_xaac_dead(x));
        mg_xaac_test_fail_alloc(k);
        mg_xaac_flush(x);
        mg_xaac_test_fail_alloc(0);
        if (mg_xaac_dead(x)) {
            dead++;
            CHECK(mg_xaac_decode(x, unit, sizeof(unit), &frames) == NULL && frames == 0);
            mg_xaac_flush(x);
            CHECK(mg_xaac_dead(x));
            CHECK(mg_xaac_decode(x, unit, sizeof(unit), &frames) == NULL && frames == 0);
        } else {
            again++;
        }
        mg_xaac_close(x);
    }
    say("  %d flushes left the decoder dead, %d made it again", dead, again);
    CHECK(dead >= 3 && again >= 1);
    {
        /* And with its memory not refused, a flush makes the decoder again in the memory it had: no block allocated anew. */
        mg_xaac *x = mg_xaac_open(asc, sizeof(asc), NULL);
        int before = mg_xaac_test_new_blocks();
        CHECK(x != NULL);
        if (x) {
            mg_xaac_flush(x);
            mg_xaac_flush(x);
            CHECK(!mg_xaac_dead(x));
            CHECK_INT(mg_xaac_test_new_blocks() - before, 0);
            mg_xaac_close(x);
        }
    }

    say("the codec behind MediaCodec whose AAC decoder could not be made again at a flush");
    memset(&host, 0, sizeof(host));
    host.supports = no_codec_supports;
    host.open = no_codec_open;
    mg_java_media_set_host(&host);
    c = mg_mcodec_create("audio/mp4a-latm");
    CHECK(c != NULL);
    if (c) {
        CHECK(mg_mcodec_configure(c, 0, 0, 44100, 2, csd, csd_size));
        CHECK(!mg_mcodec_failed(c));
        mg_xaac_test_fail_alloc(2);
        mg_mcodec_flush(c);
        mg_xaac_test_fail_alloc(0);
        CHECK(mg_mcodec_failed(c));
        mg_mcodec_decode(c, unit, sizeof(unit), 0, 0);
        CHECK(mg_mcodec_next_pcm(c, info, &bytes) == NULL);
        mg_mcodec_flush(c);
        CHECK(mg_mcodec_failed(c));
        mg_mcodec_destroy(c);
    }
    mg_java_media_set_host(NULL);
}

/*
 * libxaac's decoder with the room its stream needs (xaac/mg_xaac.c, stream_room): AAC whose configuration says two channels
 * has room for two, 5.1 libxaac's default room for six. The stereo one widened, as for a stream with more channels after
 * all, holds at least what the 5.1 one does, and goes on: flushed and closed. Widened once, there is nothing to widen.
 */
static void test_xaac_room(void)
{
    static const u8 stereo[] = { 0x12, 0x10 }, surround[] = { 0x12, 0x30 }; /* AAC LC, 44100 Hz, channelConfiguration 2 and 6 */
    mg_xaac *a = mg_xaac_open(stereo, sizeof(stereo), NULL), *b = mg_xaac_open(surround, sizeof(surround), NULL);
    const u32 narrow = mg_xaac_memory_kb(a), wide = mg_xaac_memory_kb(b);
    say("libxaac's decoder with room for its stream's channels: AAC stereo %u KB, 5.1 %u KB", (unsigned)narrow, (unsigned)wide);
    CHECK(a != NULL && b != NULL);
    /* (On 0.1.0.941's ARM: 12797 KB against 20571.) */
    CHECK(narrow > 0 && narrow + 4096 < wide);
    CHECK(mg_xaac_test_widen(a));
    CHECK(a && !mg_xaac_dead(a));
    say("  the stereo one widened: %u KB", (unsigned)mg_xaac_memory_kb(a));
    CHECK(mg_xaac_memory_kb(a) >= wide);
    CHECK(!mg_xaac_test_widen(a));
    mg_xaac_flush(a);
    CHECK(a && !mg_xaac_dead(a));
    mg_xaac_close(a);
    mg_xaac_close(b);
}

static void test_input(void)
{
    enum { TAPS = 60000 };
    mg_thread *taker;
    int i, waited;
    say("input queue");
    if (!mg_bionic_find("AInputQueue_getEvent") || !mg_bionic_find("ALooper_pollAll")) {
        CHECK(!"the NDK's functions are registered");
        return;
    }
    memset(&G_INPUT, 0, sizeof(G_INPUT));
    G_INPUT.queue = mg_input_queue_create();
    taker = mg_thread_start(input_taker, NULL, 256 * 1024, "test-input");
    for (i = 0; i < TAPS; i++) {
        mg_input_queue_touch(G_INPUT.queue, 0, 1, (float)i, 10.0f);
        mg_input_queue_touch(G_INPUT.queue, 1, 1, (float)i, 11.0f);
        mg_input_queue_touch(G_INPUT.queue, 2, 1, (float)i, 12.0f);
        /* The queue is not endless; a touch is not put in faster than it is taken for long. */
        for (waited = 0; waited < 2000000 && i - G_INPUT.ups > 40; waited++) mg_thread_yield();
    }
    for (waited = 0; waited < 2000 && G_INPUT.ups < TAPS; waited++) mg_sleep_ns(1000000ull);
    mg_atomic_xchg(&G_INPUT.stop, 1);
    mg_thread_join(taker);
    /* No touch lost, however they were put in... */
    CHECK_INT(G_INPUT.downs, TAPS);
    CHECK_INT(G_INPUT.ups, TAPS);
    /* ...and nothing said to be there once there is not. */
    CHECK_INT(G_INPUT.left_readable, 0);
    say("  wakes with nothing to take: %d", (int)G_INPUT.idle_wakes);
}

/*
 * ALooper_addFd and ALooper_removeFd wake nobody's poll, as on Android: only ALooper_wake makes one answer ALOOPER_POLL_WAKE
 * (-1). A descriptor added on the looper's own thread, then a poll that waits for ever: it waits until the descriptor is
 * readable (written 200 ms later by another thread) and answers its ident, where it answered -1 at once, kicked by the
 * add -- android_native_app_glue's thread of KOReader's launcher took that -1 for "the activity is ready" and started its
 * Lua while the activity was still in onCreate (issue #23).
 */
static struct {
    int write_fd;
    int added_poll, waited, waited_fd, removed_poll, woken_poll;
} G_LOOPER;

static MG_HOSTCB void looper_writer(void *arg)
{
    gssize (*write_)(int, const void *, size_t) = (gssize (*)(int, const void *, size_t))mg_bionic_find("write");
    (void)arg;
    mg_sleep_ns(200000000ull);
    write_(G_LOOPER.write_fd, "x", 1);
}

static MG_HOSTCB void looper_waiter(void *arg)
{
    void *(*prepare)(int) = (void *(*)(int))mg_bionic_find("ALooper_prepare");
    int (*add_fd)(void *, int, int, int, void *, void *) = (int (*)(void *, int, int, int, void *, void *))mg_bionic_find("ALooper_addFd");
    int (*remove_fd)(void *, int) = (int (*)(void *, int))mg_bionic_find("ALooper_removeFd");
    void (*wake)(void *) = (void (*)(void *))mg_bionic_find("ALooper_wake");
    int (*poll_all)(int, int *, int *, void **) = (int (*)(int, int *, int *, void **))mg_bionic_find("ALooper_pollAll");
    int (*pipe_)(int *) = (int (*)(int *))mg_bionic_find("pipe");
    int (*close_)(int) = (int (*)(int))mg_bionic_find("close");
    int a[2] = { -1, -1 }, b[2] = { -1, -1 }, fd = -1;
    void *looper = prepare(0);
    mg_thread *writer;
    (void)arg;
    if (pipe_(a) || pipe_(b)) return;
    add_fd(looper, a[0], 1, 1 /* ALOOPER_EVENT_INPUT */, NULL, NULL);
    G_LOOPER.added_poll = poll_all(0, NULL, NULL, NULL);
    /* Another added just before a wait for ever, as the glue adds its command pipe and then waits: the wait is the descriptor's. */
    add_fd(looper, b[0], 2, 1, NULL, NULL);
    G_LOOPER.write_fd = a[1];
    writer = mg_thread_start(looper_writer, NULL, 64 * 1024, "test-looper-writer");
    G_LOOPER.waited = poll_all(-1, &fd, NULL, NULL);
    G_LOOPER.waited_fd = fd == a[0];
    if (writer) mg_thread_join(writer);
    remove_fd(looper, a[0]);
    G_LOOPER.removed_poll = poll_all(0, NULL, NULL, NULL);
    wake(looper);
    G_LOOPER.woken_poll = poll_all(0, NULL, NULL, NULL);
    remove_fd(looper, b[0]);
    close_(a[0]);
    close_(a[1]);
    close_(b[0]);
    close_(b[1]);
}

#ifdef MG_WP81
typedef struct looper_case { void *held; bool ok, early; } looper_case;
static MG_HOSTCB void looper_cycle(void *arg)
{
    looper_case *c = (looper_case *)arg;
    void *(*prepare)(int) = (void *(*)(int))mg_bionic_find("ALooper_prepare");
    void *(*instance)(void) = (void *(*)(void))mg_bionic_find("AChoreographer_getInstance");
    void (*acquire)(void *) = (void (*)(void *))mg_bionic_find("ALooper_acquire");
    void *l = prepare(0);
    c->ok = l && instance() != NULL;
    if (c->early) {
        acquire(l);
        c->held = l;
        mg_thread_exit();
    }
}

/* fd_new chooses the lowest free number. A missing timer or wake close
   would cause it to advance after every pair of worker threads. */
static void test_looper_lifetime(void)
{
    void (*release)(void *) = (void (*)(void *))mg_bionic_find("ALooper_release");
    void (*wake)(void *) = (void (*)(void *))mg_bionic_find("ALooper_wake");
    int i, next = -1, fd = mg_fd_eventfd(0, 0);
    CHECK(fd >= 3);
    if (fd < 0) return;
    mg_fd_close(fd);
    for (i = 0; i < 64; i++) {
        looper_case c = { NULL, false, (i & 1) != 0 };
        mg_thread *t = mg_thread_start(looper_cycle, &c, 256 * 1024, "looper-cycle");
        CHECK(t != NULL);
        if (!t) return;
        mg_thread_join(t);
        CHECK(c.ok);
        if (c.held) {
            next = mg_fd_eventfd(0, 0);
            CHECK(next > fd);
            if (next >= 0) mg_fd_close(next);
            wake(c.held);
            release(c.held);
        }
        next = mg_fd_eventfd(0, 0);
        CHECK_INT(next, fd);
        if (next >= 0) mg_fd_close(next);
        if (next != fd) break;
    }
    say("  %d looper and choreographer lifetimes, next descriptor %d, expected %d", i, next, fd);
}
#endif

static void test_looper_wake(void)
{
    mg_thread *t;
    say("ALooper: a descriptor added or removed wakes no poll; ALooper_wake does");
    if (!mg_bionic_find("ALooper_wake") || !mg_bionic_find("pipe")) {
        CHECK(!"the NDK's functions are registered");
        return;
    }
    memset(&G_LOOPER, 0, sizeof(G_LOOPER));
    t = mg_thread_start(looper_waiter, NULL, 256 * 1024, "test-looper");
    CHECK(t != NULL);
    if (t) mg_thread_join(t);
    say("  after an add %d, the wait for ever %d (its descriptor %d), after a remove %d, after ALooper_wake %d", G_LOOPER.added_poll, G_LOOPER.waited,
        G_LOOPER.waited_fd, G_LOOPER.removed_poll, G_LOOPER.woken_poll);
    CHECK_INT(G_LOOPER.added_poll, -3);       /* ALOOPER_POLL_TIMEOUT */
    CHECK_INT(G_LOOPER.waited, 1);
    CHECK_INT(G_LOOPER.waited_fd, 1);
    CHECK_INT(G_LOOPER.removed_poll, -3);
    CHECK_INT(G_LOOPER.woken_poll, -1);       /* ALOOPER_POLL_WAKE */
}

/*
 * AChoreographer as Android 9 has it, by which Unity 6's Swappy paces its frames (it looked for it and found nothing:
 * "dlsym(AChoreographer_getInstance) found nothing", Muv-Luv Girls Garden X): none on a thread with no looper; on a looper's
 * thread, frame callbacks called as the looper is polled, at the first 60 Hz vsync after the time each was posted for --
 * the vsync's time a multiple of 1/60 s after the post and before the call (64-bit: on 32-bit ARM the long has its low
 * bits only) -- a delayed one not before its delay, each once, in their order. The functions of later Androids are not
 * there, as on a phone of Android 9: postFrameCallback64 (API 29), the refresh rate's callbacks (API 30), ATrace_setCounter
 * (API 29).
 */
static struct {
    void *none, *instance;
    int calls, order[4];
    intptr_t frames[4];
    u64 posted, called[4];
} G_CHOREO;

static void choreo_frame(intptr_t frame_ns, void *data)
{
    int i = G_CHOREO.calls++;
    if (i < 4) {
        G_CHOREO.frames[i] = frame_ns;
        G_CHOREO.order[i] = (int)(intptr_t)data;
        G_CHOREO.called[i] = mg_time_monotonic_ns();
    }
}

static MG_HOSTCB void choreo_thread(void *arg)
{
    typedef void (*frame_fn)(intptr_t, void *);
    void *(*instance)(void) = (void *(*)(void))mg_bionic_find("AChoreographer_getInstance");
    void (*post)(void *, frame_fn, void *) = (void (*)(void *, frame_fn, void *))mg_bionic_find("AChoreographer_postFrameCallback");
    void (*post_delayed)(void *, frame_fn, void *, intptr_t) = (void (*)(void *, frame_fn, void *, intptr_t))mg_bionic_find("AChoreographer_postFrameCallbackDelayed");
    void *(*prepare)(int) = (void *(*)(int))mg_bionic_find("ALooper_prepare");
    int (*poll_once)(int, int *, int *, void **) = (int (*)(int, int *, int *, void **))mg_bionic_find("ALooper_pollOnce");
    u64 until;
    (void)arg;
    G_CHOREO.none = instance();
    prepare(0);
    G_CHOREO.instance = instance();
    if (!G_CHOREO.instance || instance() != G_CHOREO.instance) return;
    G_CHOREO.posted = mg_time_monotonic_ns();
    post_delayed(G_CHOREO.instance, choreo_frame, (void *)(intptr_t)2, 100);
    post(G_CHOREO.instance, choreo_frame, (void *)(intptr_t)1);
    /* Polled as Swappy's thread polls its looper, past the delayed one's time and a while more: nothing comes twice. */
    until = G_CHOREO.posted + 1500000000ull;
    while (mg_time_monotonic_ns() < until) poll_once(50, NULL, NULL, NULL);
}

static void test_choreographer(void)
{
    const u64 vsync = 1000000000ull / 60;
    mg_thread *t;
    say("AChoreographer: Android 9's three, frame callbacks at the next vsync on the looper's thread; the later ones not there");
    CHECK(mg_bionic_find("AChoreographer_postFrameCallback64") == NULL);
    CHECK(mg_bionic_find("AChoreographer_registerRefreshRateCallback") == NULL);
    CHECK(mg_bionic_find("ATrace_setCounter") == NULL);
    if (!mg_bionic_find("AChoreographer_getInstance") || !mg_bionic_find("AChoreographer_postFrameCallbackDelayed") ||
        !mg_bionic_find("ALooper_pollOnce")) {
        CHECK(!"AChoreographer's functions are registered");
        return;
    }
    memset(&G_CHOREO, 0, sizeof(G_CHOREO));
    t = mg_thread_start(choreo_thread, NULL, 256 * 1024, "test-choreographer");
    CHECK(t != NULL);
    if (t) mg_thread_join(t);
    say("  without a looper %s; %d calls, in the order %d %d; after the post %.1f and %.1f ms", G_CHOREO.none ? "one" : "none", G_CHOREO.calls,
        G_CHOREO.order[0], G_CHOREO.order[1], (double)(G_CHOREO.called[0] - G_CHOREO.posted) / 1e6, (double)(G_CHOREO.called[1] - G_CHOREO.posted) / 1e6);
    CHECK(G_CHOREO.none == NULL);
    CHECK(G_CHOREO.instance != NULL);
    CHECK_INT(G_CHOREO.calls, 2);
    CHECK_INT(G_CHOREO.order[0], 1);
    CHECK_INT(G_CHOREO.order[1], 2);
    CHECK(G_CHOREO.called[0] >= G_CHOREO.posted);
    CHECK(G_CHOREO.called[1] >= G_CHOREO.posted + 100000000ull);
    if (sizeof(intptr_t) == 8) {
        CHECK((u64)G_CHOREO.frames[0] % vsync == 0 && (u64)G_CHOREO.frames[1] % vsync == 0);
        CHECK((u64)G_CHOREO.frames[0] > G_CHOREO.posted && (u64)G_CHOREO.frames[0] <= G_CHOREO.called[0]);
        CHECK((u64)G_CHOREO.frames[1] > G_CHOREO.posted + 100000000ull && (u64)G_CHOREO.frames[1] <= G_CHOREO.called[1]);
    }
}

/*
 * The thermal manager (AThermal_*, Android 11), which apps import weakly and call once the platform says Android 11 or
 * later: 2GIS's start called AThermal_acquireManager, which nobody provided, at address 0 (0.1.0.799). A manager of its own
 * for each acquire, the status NONE and no forecast of the headroom; a listener told the status once, on another thread;
 * one added twice, or with no callback, or taken out twice, EINVAL, as Android's.
 */
static volatile i32 g_thermal_told;
static volatile i32 g_thermal_told_status = -2;
static void *g_thermal_told_data;
static volatile i32 g_thermal_told_thread;

static void thermal_told(void *data, int status)
{
    g_thermal_told_status = status;
    g_thermal_told_data = data;
    g_thermal_told_thread = (i32)mg_thread_self_id();
    mg_atomic_add(&g_thermal_told, 1);
}

static void test_thermal(void)
{
    typedef void *(*acquire_fn)(void);
    typedef void (*release_fn)(void *);
    typedef int (*status_fn)(void *);
    typedef gfloat (*headroom_fn)(void *, int);
    typedef int (*listen_fn)(void *, void (*)(void *, int), void *);
    acquire_fn acquire = (acquire_fn)mg_bionic_find("AThermal_acquireManager");
    release_fn release = (release_fn)mg_bionic_find("AThermal_releaseManager");
    status_fn status = (status_fn)mg_bionic_find("AThermal_getCurrentThermalStatus");
    headroom_fn headroom = (headroom_fn)mg_bionic_find("AThermal_getThermalHeadroom");
    listen_fn add = (listen_fn)mg_bionic_find("AThermal_registerThermalStatusListener");
    listen_fn remove = (listen_fn)mg_bionic_find("AThermal_unregisterThermalStatusListener");
    static int tag;
    void *m, *other;
    int waited;
    say("AThermal: a manager for each acquire, the status NONE, a listener told it once on another thread");
    if (!acquire || !release || !status || !headroom || !add || !remove) {
        CHECK(!"AThermal's functions are registered");
        return;
    }
    m = acquire();
    other = acquire();
    CHECK(m != NULL && other != NULL && m != other);
    if (!m || !other) return;
    CHECK_INT(status(m), 0);
    CHECK(isnan(mg_gf(headroom(m, 10))));
    CHECK_INT(add(m, thermal_told, &tag), 0);
    CHECK_INT(add(m, thermal_told, &tag), 22);
    CHECK_INT(add(m, NULL, &tag), 22);
    for (waited = 0; waited < 500 && !g_thermal_told; waited++) mg_sleep_ns(10000000ull);
    /* (A moment longer: a second telling would come now.) */
    mg_sleep_ns(100000000ull);
    say("  told %d time(s), the status %d, on thread %d (the test's %d)", (int)g_thermal_told, (int)g_thermal_told_status,
        (int)g_thermal_told_thread, (int)mg_thread_self_id());
    CHECK_INT(g_thermal_told, 1);
    CHECK_INT(g_thermal_told_status, 0);
    CHECK(g_thermal_told_data == &tag);
    CHECK(g_thermal_told_thread != (i32)mg_thread_self_id());
    CHECK_INT(remove(m, thermal_told, &tag), 0);
    CHECK_INT(remove(m, thermal_told, &tag), 22);
    CHECK_INT(remove(other, thermal_told, &tag), 22);
    release(m);
    release(other);
}

#if MG_GUEST_CODE

/*
 * An interface proxy of Unity's (jni/mg_jni_loop.c): a call through it and its
 * being disabled exclude each other, as they do under the proxy's lock in the
 * engine's own Java. One thread calls through a proxy as fast as it can while
 * this one disables the proxy and then "deletes" what was behind it; no call
 * may find it deleted. On a phone a film skipped with a tap did exactly that
 * to its decoder's thread before there was a lock. (Here, where a native
 * method can be a function of this program: it is called as guest code.)
 */
typedef struct proxied {
    volatile i32 alive, stop, calls, dead;
    volatile i32 quits, done;           /* a handler that quits the loop it runs on, and when it has returned */
} proxied;

/* The JNIEnv's own functions, by their places in its table, as an app's library calls them. */
typedef mg_jobj *(*jni_find_class_fn)(void *, const char *);
typedef void *(*jni_id_fn)(void *, mg_jobj *, const char *, const char *);
typedef mg_jobj *(*jni_object_a_fn)(void *, mg_jobj *, void *, const mg_jvalue *);
typedef void (*jni_void_a_fn)(void *, mg_jobj *, void *, const mg_jvalue *);
typedef u8 (*jni_boolean_a_fn)(void *, mg_jobj *, void *, const mg_jvalue *);
typedef mg_jobj *(*jni_string_fn)(void *, const char *);
typedef mg_jobj *(*jni_element_fn)(void *, mg_jobj *, i32);
enum { JNI_FIND_CLASS = 6, JNI_NEW_OBJECT_A = 30, JNI_METHOD_ID = 33, JNI_OBJECT_A = 36, JNI_BOOLEAN_A = 39, JNI_VOID_A = 63, JNI_STATIC_ID = 113,
       JNI_STATIC_OBJECT_A = 116, JNI_STATIC_VOID_A = 143, JNI_NEW_STRING_UTF = 167, JNI_ARRAY_ELEMENT = 173, JNI_REGISTER = 215 };

static void *proxied_invoke(void *env, void *cls, i64 handle, void *iface, void *method, void *args)
{
    proxied *p = (proxied *)(mg_addr)handle;
    int i;
    (void)cls; (void)iface; (void)method;
    if (p->quits) {
        /*
         * A last message to a thread, whose handler ends the thread's loop from inside. 1: Looper.myLooper().quit().
         * 2: message.getTarget().getLooper().quit(), which is how Unity 2020 ends a decoder's thread. 3: it forgets to.
         */
        void **table = *(void ***)env;
        jni_id_fn id = (jni_id_fn)table[JNI_METHOD_ID];
        mg_jobj *looper_cls = ((jni_find_class_fn)table[JNI_FIND_CLASS])(env, "android/os/Looper");
        mg_jobj *looper = NULL;
        if (p->quits == 1) {
            void *mine = ((jni_id_fn)table[JNI_STATIC_ID])(env, looper_cls, "myLooper", "()Landroid/os/Looper;");
            looper = ((jni_object_a_fn)table[JNI_STATIC_OBJECT_A])(env, looper_cls, mine, NULL);
        } else if (p->quits == 2) {
            mg_jobj *message_cls = ((jni_find_class_fn)table[JNI_FIND_CLASS])(env, "android/os/Message");
            mg_jobj *handler_cls = ((jni_find_class_fn)table[JNI_FIND_CLASS])(env, "android/os/Handler");
            mg_jobj *message = ((jni_element_fn)table[JNI_ARRAY_ELEMENT])(env, (mg_jobj *)args, 0);
            mg_jobj *target = message ? ((jni_object_a_fn)table[JNI_OBJECT_A])(env, message, id(env, message_cls, "getTarget", "()Landroid/os/Handler;"), NULL) : NULL;
            looper = target ? ((jni_object_a_fn)table[JNI_OBJECT_A])(env, target, id(env, handler_cls, "getLooper", "()Landroid/os/Looper;"), NULL) : NULL;
        }
        if (looper) ((jni_void_a_fn)table[JNI_VOID_A])(env, looper, id(env, looper_cls, "quit", "()V"), NULL);
        mg_sleep_ns(40000000ull);
        mg_atomic_xchg(&p->done, looper || p->quits == 3 ? 1 : -1);
        return NULL;
    }
    if (!p->alive) mg_atomic_add(&p->dead, 1);
    for (i = 0; i < 20; i++) mg_thread_yield();
    if (!p->alive) mg_atomic_add(&p->dead, 1);
    mg_atomic_add(&p->calls, 1);
    return NULL;
}

typedef struct proxy_caller {
    mg_jobj *proxy;
    proxied *p;
} proxy_caller;

/* What the main looper's thread found (test_proxies, at its end): its native looper, a descriptor watched on it, its callback's calls. */
typedef struct ui_looper_probe {
    int fd;
    void *looper;
    volatile i32 watched, added, called;
    u32 thread, called_thread;
} ui_looper_probe;

/* ALooper's callback: the descriptor read, once; 0 takes it off the looper. */
static int ui_looper_ready(int fd, int events, void *data)
{
    ui_looper_probe *p = (ui_looper_probe *)data;
    u64 v;
    (void)events;
    mg_fd_read(fd, &v, 8);
    p->called_thread = mg_thread_self_id();
    mg_atomic_add(&p->called, 1);
    return 0;
}

/* On the main looper's thread: its looper, and the descriptor watched on it, as native code that loads there does. */
static void ui_looper_watch(void *arg)
{
    typedef void *(*for_thread_fn)(void);
    typedef int (*add_fd_fn)(void *, int, int, int, void *, void *);
    ui_looper_probe *p = (ui_looper_probe *)arg;
    for_thread_fn for_thread = (for_thread_fn)mg_bionic_find("ALooper_forThread");
    add_fd_fn add_fd = (add_fd_fn)mg_bionic_find("ALooper_addFd");
    p->thread = mg_thread_self_id();
    p->looper = for_thread ? for_thread() : NULL;
    if (p->looper && add_fd) p->added = add_fd(p->looper, p->fd, 0, 1 /* ALOOPER_EVENT_INPUT */, (void *)ui_looper_ready, p);
    mg_atomic_xchg(&p->watched, 1);
}

static MG_HOSTCB void proxy_caller_thread(void *arg)
{
    proxy_caller *c = (proxy_caller *)arg;
    while (!c->p->stop) mg_jni_unref(mg_jni_proxy_call(c->proxy, "java/lang/Runnable", "run", "()V", NULL, 0));
}

static void test_proxies(void)
{
    enum { ROUNDS = 200 };
    /* The JNIEnv's own functions, by their places in its table, as an app's library calls them; JNINativeMethod, three pointers. */
    typedef struct { const char *name, *sig; void *fn; } native_method;
    typedef mg_jobj *(*find_class_fn)(void *, const char *);
    typedef i32 (*register_fn)(void *, mg_jobj *, const native_method *, i32);
    typedef void *(*static_id_fn)(void *, mg_jobj *, const char *, const char *);
    typedef mg_jobj *(*call_object_fn)(void *, mg_jobj *, void *, const mg_jvalue *);
    typedef void (*call_void_fn)(void *, mg_jobj *, void *, const mg_jvalue *);
    static const char bridge[] = "bitter/jnibridge/JNIBridge";
    static const char invoke_sig[] = "(JLjava/lang/Class;Ljava/lang/reflect/Method;[Ljava/lang/Object;)Ljava/lang/Object;";
    void *env;
    void **table;
    native_method m;
    mg_jobj *cls;
    void *new_id, *off_id;
    i32 dead = 0, calls = 0;
    int round, waited;
    say("interface proxies: a call and a disable keep out of each other's way");
    mg_jni_init();
    mg_jni_loop_install();
    env = mg_jni_env();
    table = *(void ***)env;
    cls = ((find_class_fn)table[6])(env, bridge);
    m.name = "invoke";
    m.sig = invoke_sig;
    m.fn = (void *)proxied_invoke;
    ((register_fn)table[215])(env, cls, &m, 1);
    CHECK(mg_jni_native(bridge, "invoke", invoke_sig) == (void *)proxied_invoke);
    /* (A native found by its name alone, with the signature it was registered with, and the class's natives said: the Unity driver's initJni.) */
    {
        char said[400];
        const char *sig = mg_jni_native_sig(bridge, "invoke");
        CHECK(sig && !strcmp(sig, invoke_sig) && !mg_jni_native_sig(bridge, "noSuchNative"));
        CHECK(mg_jni_natives_said(bridge, said, sizeof(said)) == 1 && !strncmp(said, "invoke(JLjava/lang/Class;", 25));
    }
    new_id = ((static_id_fn)table[113])(env, cls, "newInterfaceProxy", "(J[Ljava/lang/Class;)Ljava/lang/Object;");
    off_id = ((static_id_fn)table[113])(env, cls, "disableInterfaceProxy", "(Ljava/lang/Object;)V");
    CHECK(new_id && off_id);
    if (!new_id || !off_id) return;
    for (round = 0; round < ROUNDS; round++) {
        proxied p;
        proxy_caller caller;
        mg_jvalue a[2];
        mg_thread *t;
        memset(&p, 0, sizeof(p));
        p.alive = 1;
        memset(a, 0, sizeof(a));
        a[0].j = (i64)(mg_addr)&p;
        caller.proxy = ((call_object_fn)table[116])(env, cls, new_id, a);
        caller.p = &p;
        if (!caller.proxy) break;
        t = mg_thread_start(proxy_caller_thread, &caller, 256 * 1024, "test-proxy");
        for (waited = 0; waited < 2000000 && p.calls < 3; waited++) mg_thread_yield();
        memset(a, 0, sizeof(a));
        a[0].l = caller.proxy;
        ((call_void_fn)table[143])(env, cls, off_id, a);
        /* What the engine does next: the object behind the proxy goes. */
        mg_atomic_xchg(&p.alive, 0);
        for (waited = 0; waited < 50; waited++) mg_thread_yield();
        mg_atomic_xchg(&p.stop, 1);
        mg_thread_join(t);
        dead += p.dead;
        calls += p.calls;
    }
    CHECK_INT(round, ROUNDS);
    CHECK_INT(dead, 0);
    CHECK(calls >= ROUNDS * 3);

    /*
     * A HandlerThread ended the way Unity ends a decoder's: a last message whose handler quits the loop from inside, then
     * join -- which must not return before that handler has, because what the handler runs on is deleted next.
     */
    say("a HandlerThread: join waits for a loop that quits from inside, and does not wait for ever for one that never does");
    for (round = 1; round <= 3; round++) {
        proxied p;
        mg_jvalue a[2];
        mg_jobj *ht_cls = ((jni_find_class_fn)table[JNI_FIND_CLASS])(env, "android/os/HandlerThread");
        mg_jobj *h_cls = ((jni_find_class_fn)table[JNI_FIND_CLASS])(env, "android/os/Handler");
        mg_jobj *m_cls = ((jni_find_class_fn)table[JNI_FIND_CLASS])(env, "android/os/Message");
        jni_id_fn id = (jni_id_fn)table[JNI_METHOD_ID];
        jni_object_a_fn object_a = (jni_object_a_fn)table[JNI_OBJECT_A];
        jni_void_a_fn void_a = (jni_void_a_fn)table[JNI_VOID_A];
        mg_jobj *ht, *looper, *proxy, *handler, *msg;
        memset(&p, 0, sizeof(p));
        p.alive = 1;
        p.quits = round;
        memset(a, 0, sizeof(a));
        a[0].l = ((jni_string_fn)table[JNI_NEW_STRING_UTF])(env, "test-decoder");
        ht = ((jni_object_a_fn)table[JNI_NEW_OBJECT_A])(env, ht_cls, id(env, ht_cls, "<init>", "(Ljava/lang/String;)V"), a);
        void_a(env, ht, id(env, ht_cls, "start", "()V"), NULL);
        looper = object_a(env, ht, id(env, ht_cls, "getLooper", "()Landroid/os/Looper;"), NULL);
        CHECK(ht && looper);
        CHECK(((jni_boolean_a_fn)table[JNI_BOOLEAN_A])(env, ht, id(env, ht_cls, "isAlive", "()Z"), NULL) != 0);
        memset(a, 0, sizeof(a));
        a[0].j = (i64)(mg_addr)&p;
        proxy = ((jni_object_a_fn)table[JNI_STATIC_OBJECT_A])(env, cls, new_id, a);
        memset(a, 0, sizeof(a));
        a[0].l = looper;
        a[1].l = proxy;
        handler = ((jni_object_a_fn)table[JNI_NEW_OBJECT_A])(env, h_cls, id(env, h_cls, "<init>", "(Landroid/os/Looper;Landroid/os/Handler$Callback;)V"), a);
        memset(a, 0, sizeof(a));
        a[0].i = 1;
        msg = object_a(env, handler, id(env, h_cls, "obtainMessage", "(I)Landroid/os/Message;"), a);
        CHECK(proxy && handler && msg);
        if (ht && looper && proxy && handler && msg) {
            void_a(env, msg, id(env, m_cls, "sendToTarget", "()V"), NULL);
            void_a(env, ht, id(env, ht_cls, "join", "()V"), NULL);
            CHECK_INT(p.done, 1);
            CHECK(((jni_boolean_a_fn)table[JNI_BOOLEAN_A])(env, ht, id(env, ht_cls, "isAlive", "()Z"), NULL) == 0);
            memset(a, 0, sizeof(a));
            a[0].l = proxy;
            ((jni_void_a_fn)table[JNI_STATIC_VOID_A])(env, cls, off_id, a);
        }
    }

    /*
     * The main thread's native looper (mg_jni_loop.c, looper_thread): ALooper_forThread there gives one, as on Android's UI
     * thread, where Unity's engine takes it as it loads, and a descriptor watched on it with a callback has the callback run
     * on that thread once it is ready -- and only then.
     */
    say("the main looper's thread: a native looper, whose descriptors' callbacks it runs");
    {
        ui_looper_probe probe;
        u64 one = 1;
        memset(&probe, 0, sizeof(probe));
        probe.fd = mg_fd_eventfd(0, 04000);
        CHECK(probe.fd >= 0);
        mg_jni_loop_call(NULL, ui_looper_watch, &probe);
        for (waited = 0; waited < 1000 && !probe.watched; waited++) mg_sleep_ns(2000000ull);
        CHECK(probe.watched && probe.looper != NULL && probe.added == 1);
        mg_sleep_ns(30000000ull);
        CHECK_INT(probe.called, 0);
        mg_fd_write(probe.fd, &one, 8);
        for (waited = 0; waited < 1000 && !probe.called; waited++) mg_sleep_ns(2000000ull);
        CHECK_INT(probe.called, 1);
        CHECK(probe.called_thread == probe.thread && probe.thread != mg_thread_self_id());
        say("  looper %p on the main thread %u; the callback ran %d times, on thread %u", probe.looper, (unsigned)probe.thread, (int)probe.called,
            (unsigned)probe.called_thread);
        mg_sleep_ns(30000000ull);
        if (probe.fd >= 0) mg_fd_close(probe.fd);
    }
}

static int host_times_three(int v) { return v * 3; }
/* Called by guest code with the guest's floats: on 32-bit ARM softfp's, bits in, bits out. */
static gdouble host_hypot(gdouble a, gdouble b) { return mg_gdb(sqrt(mg_gd(a) * mg_gd(a) + mg_gd(b) * mg_gd(b))); }

/*
 * MG_TESTS_SKIP=name,name...: guest functions of the test libraries that are not called (a function that returns 0 is,
 * and the check of it fails) -- to see what comes after one that ends the process, as one can on a processor whose
 * guest code has just begun to run.
 */
static int skipped_call(void) { return 0; }

static void *guest_fn(mg_lib *lib, const char *name)
{
    const char *list = getenv("MG_TESTS_SKIP"), *at = list ? strstr(list, name) : NULL;
    size_t n = strlen(name);
    while (at && ((at != list && at[-1] != ',') || (at[n] && at[n] != ','))) at = strstr(at + 1, name);
    if (!at) return mg_ld_sym(lib, name);
    say("  (%s is not called: MG_TESTS_SKIP)", name);
    return (void *)skipped_call;
}

#define SYM(lib, name) mg_ld_sym(lib, name)
#define FN(lib, type, name) MG_GFN(type, guest_fn(lib, name))

/*
 * Called by guest code on a thread of its own (t_stack_threads) with its stack as pthread_getattr_np says it and a local's
 * address: the same stack as the host says it (mg_thread_stack_bounds: on Windows the TEB's, what the system goes by) and
 * as the thread's record says it (what the collectors scan and the census counts), the local within it -- and, where the
 * threads' stacks' region is (bionic/mg_pthread.c, region_main: 32-bit ARM), one of the region's.
 */
static int host_stack_seen(void *lo, size_t size, void *sp)
{
    void *blo = NULL, *bhi = NULL;
    mg_gthread *g = mg_gthread_self();
    mg_thread_stack_bounds(&blo, &bhi);
    if (blo != lo || bhi != (void *)((u8 *)lo + size)) return 0;
    if (g->stack_lo != lo || g->stack_hi != (void *)((u8 *)lo + size)) return 0;
    if ((u8 *)sp < (u8 *)lo || (u8 *)sp >= (u8 *)lo + size) return 0;
    if (MG_ARCH_ARM32 && mg_stack_region_size() && (!mg_stack_region_has(lo) || g->region == NULL)) return 0;
    return 1;
}

/* The region's stacks back to `stacks` at most: a thread gives its stack back as it leaves it, after a join has returned. */
static bool stack_region_settled(u32 stacks)
{
    mg_stack_region_info r;
    int i;
    for (i = 0; i < 500; i++) {
        if (!mg_stack_region_stats(&r) || r.stacks <= stacks) return true;
        mg_sleep_ns(10000000ull);
    }
    return false;
}

/*
 * Guest threads on the threads' stacks' region (bionic/mg_pthread.c, region_main; 32-bit ARM's, where the region is: on
 * the others the same threads on the host's own stacks, which every check but the region's holds for too). Sixteen
 * threads of the default stack find it as pthread_getattr_np, the host and the thread's record say it, each a stack of
 * the region of 1 MB and no two the same; four of 512 KB go 450 KB deep, a kilobyte a frame; pthread_exit 200 frames down
 * gives the thread's value; a thread of 832 KB that has ended leaves its stack to the next of its size, in its place; and
 * 20 rounds of 16 threads of 640 KB to 1 MB, with 64 detached ones, all run and give every stack back.
 */
/* The stack a native thread that asked for `asked` bytes gets: the cap's where it asked for more and up to 1 MB (mg_pthread.c, stack_capped). */
static size_t stack_expected(size_t asked)
{
    const size_t cap = (size_t)mg_pthread_stack_cap() << 10;
    return cap && asked > cap && asked <= ((size_t)(1024 + 64) << 10) ? cap : asked;
}

static void test_stack_region_guest(mg_lib *lib)
{
    typedef int (*seen_fn)(void *, size_t, void *);
    typedef int (*threads_fn)(int, size_t, size_t, int, seen_fn, void **, size_t *);
    threads_fn threads = (threads_fn)SYM(lib, "t_stack_threads");
    /* (The region turned on for this test where it can be had -- 32-bit ARM's -- and put back as it was after.) */
    const u32 region_was = mg_stack_region_size();
    const bool region = MG_ARCH_ARM32 && (mg_stack_region_set(256), mg_stack_region_size() > 0);
    const size_t kb = 1024, dflt = stack_expected(1024 * kb), small = stack_expected(832 * kb);
    mg_stack_region_info before, after;
    void *los[16], *lo1 = NULL, *lo2 = NULL, *lo3 = NULL;
    size_t sizes[16], size1 = 0, size2 = 0, size3 = 0;
    int i, k, distinct = 1, in_region = 0;
    char capped[300];
    CHECK(threads != NULL);
    if (!threads) {
        mg_stack_region_set(region_was);
        return;
    }
    threads = MG_GFN(threads_fn, threads);
    memset(&before, 0, sizeof(before));
    (void)mg_stack_region_stats(&before);
    /* (Bionic's 1 MB where none was asked; a 32-bit process's cap of it, 384 KB.) */
    CHECK_INT(threads(16, 0, dflt, 0, host_stack_seen, los, sizes), 0);
    for (i = 0; i < 16; i++) {
        for (k = 0; k < i; k++) distinct = distinct && los[k] != los[i];
        in_region += mg_stack_region_has(los[i]) && sizes[i] == dflt;
    }
    CHECK(distinct);
    if (region) CHECK_INT(in_region, 16);
    /* (More than 1 MB asked: kept, capped or not.) */
    CHECK_INT(threads(4, 1280 * kb, 1280 * kb, 450, host_stack_seen, NULL, NULL), 0);
    CHECK_INT(FN(lib, int (*)(void), "t_stack_exit")(), 42);
    CHECK(stack_region_settled(before.stacks));
    CHECK_INT(threads(1, 832 * kb, small, 0, NULL, &lo1, &size1), 0);
    CHECK(stack_region_settled(before.stacks));
    CHECK_INT(threads(1, 832 * kb, small, 0, NULL, &lo2, NULL), 0);
    if (region) CHECK(lo1 && lo2 == lo1 && size1 == small && mg_stack_region_has(lo1));
    /* A stack of the region had again holds nothing of the thread before it (it is decommitted between them). */
    {
        void *two[2] = { NULL, NULL };
        long dirty = FN(lib, long (*)(size_t, void **), "t_stack_reused")(1280 * kb, two);
        if (region) {
            CHECK(two[0] && two[1] == two[0]);
            CHECK_INT(dirty, 0);
        } else {
            CHECK(dirty >= 0);
        }
    }
    /* The cap: 640 KB asked, the cap's given (a 32-bit process); 320 KB asked, 320 KB given. */
    CHECK_INT(threads(1, 640 * kb, stack_expected(640 * kb), 0, NULL, &lo3, &size2), 0);
    CHECK_INT(threads(1, 320 * kb, 320 * kb, 0, NULL, &lo3, &size3), 0);
    if (mg_pthread_stack_cap() && sizeof(void *) == 4) {
        CHECK(size2 < 640 * kb && size2 >= (size_t)mg_pthread_stack_cap() * kb && size2 <= ((size_t)mg_pthread_stack_cap() + 64) * kb);
        CHECK(mg_pthread_stack_cap_said(capped, sizeof(capped)) > 0 && strstr(capped, "libt_basic.so") != NULL);
    }
    CHECK(size3 >= 320 * kb && size3 < 640 * kb);
    CHECK_INT(FN(lib, int (*)(int, int), "t_stack_churn")(20, 64), 20 * 16 + 64);
    CHECK(stack_region_settled(before.stacks));
    memset(&after, 0, sizeof(after));
    (void)mg_stack_region_stats(&after);
    if (region) CHECK(after.given - before.given >= 16 + 4 + 1 + 2 + 2 + 20 * 16 + 64 && after.past == before.past);
    mg_stack_region_set(region_was);
    capped[0] = 0;
    (void)mg_pthread_stack_cap_said(capped, sizeof(capped));
    say("  threads' stacks %s: 16 of the default (%u KB) as each finds its own, 4 of 1280 KB 450 KB deep, pthread_exit 200 frames "
        "down, an ended thread's %u KB had by the next in its place, 640 KB asked given %u KB, %u threads started and joined or "
        "ended (the region: %u stacks given out, %u in %u pieces now, %u MB at the most); %s", region ? "in the region" : "of the host's own",
        (unsigned)(dflt >> 10), (unsigned)(small >> 10), (unsigned)(size2 >> 10), 20 * 16 + 64, (unsigned)(after.given - before.given),
        (unsigned)after.stacks, (unsigned)after.pieces, (unsigned)(after.most >> 20), capped[0] ? capped : "no cap");
}

/*
 * A thread stopped as the collector stops one (mg_thread_suspend: dvm/mg_dvm_gc.c takes the registers it reads for the
 * thread's own, and keeps what they point at) while it keeps coming back from signals: t_gcr_spin (guest/t_basic.c) holds
 * a mark in each register in a loop that changes none of them, and another thread of the library's sends it a signal as
 * soon as the one before was handled -- on Windows each goes back to the loop through NtContinue. Stopped twenty thousand
 * times, a little apart, wherever it is found in the loop its registers must be the marks. (Not x18 on ARM64, the
 * platform's, which the spinner leaves as it is: GCR_SKIP.)
 */
#if MG_ARCH_X86_64 || MG_ARCH_ARM64
#define GCR_MARK 0x6d67000047430000ull
#else
#define GCR_MARK 0x47430000ull
#endif
#if MG_ARCH_ARM64
#define GCR_SKIP (1u << 18)
#else
#define GCR_SKIP 0u
#endif

static void test_stop_signalled(mg_lib *lib)
{
    mg_addr loop = MG_CODE_ADDR(SYM(lib, "t_gcr_loop")), end = MG_CODE_ADDR(SYM(lib, "t_gcr_loop_end"));
    mg_thread_regs regs;
    mg_thread *h;
    int tid, i, k, stopped = 0, in_loop = 0, wrong = 0;
    u32 wrong_regs = 0;
    long handled;
    char first[240] = "none";
    u64 began = mg_time_monotonic_ns();
    tid = FN(lib, int (*)(void), "t_gcr_start")();
    CHECK(tid > 0 && loop && end > loop);
    if (tid <= 0) return;
    h = mg_gthread_host_of_tid(tid);
    CHECK(h != NULL);
    for (i = 0; h && i < 20000; i++) {
        u64 until;
        if (!mg_thread_suspend(h, &regs)) continue;
        stopped++;
        if (MG_CODE_ADDR(regs.pc) >= loop && MG_CODE_ADDR(regs.pc) < end) {
            u32 bad = 0;
            in_loop++;
            for (k = 0; k < regs.n; k++)
                if (!(GCR_SKIP & (1u << k)) && (u64)regs.r[k] != GCR_MARK + (u64)k) bad |= 1u << k;
            if (bad && !wrong) {
                size_t n = (size_t)snprintf(first, sizeof(first), "the first at stop %d:", i);
                for (k = 0; k < regs.n && n + 24 < sizeof(first); k++)
                    if (bad & (1u << k)) n += (size_t)snprintf(first + n, sizeof(first) - n, " r[%d] %llx", k, (unsigned long long)regs.r[k]);
            }
            if (bad) wrong++;
            wrong_regs |= bad;
        }
        mg_thread_resume(h);
        /* (Let go for 0 to 60 us: stops at every point of a signal's way back.) */
        until = mg_time_monotonic_ns() + (u64)(i % 7) * 10000ull;
        while (mg_time_monotonic_ns() < until) {}
    }
    handled = FN(lib, long (*)(void), "t_gcr_finish")();
    say("  stopped %d times while signalled, %d in the loop, %d of them with registers not its own (mask %x; %s); %ld signals handled, %u ms",
        stopped, in_loop, wrong, (unsigned)wrong_regs, first, handled, (unsigned)((mg_time_monotonic_ns() - began) / 1000000u));
    {
        char report[320];
        mg_thread_suspend_report(report, sizeof(report));
        say("  stops of threads so far: %s", report);
    }
    CHECK_INT(stopped, 20000);
    CHECK(in_loop > 100);
    CHECK_INT(wrong, 0);
    CHECK(handled > 100);
}

#if MG_ARCH_X86_64 || (MG_ARCH_X86 && MG_HOST_WINDOWS)
/*
 * A thread stopped as the collector stops one while the handler of a signal sent to it waits -- spinning in guest code
 * (how 0), or in sigsuspend (how 1), as Boehm's and Mono's collectors park a thread for a whole collection of theirs:
 * t_gcw_start (guest/t_basic.c) sends the signal to a spinner holding a mark in each register. Every one of them must be
 * among what the collector looks at -- the registers mg_thread_suspend gives, those it gives of the code the thread was
 * interrupted in, and the thread's stack from sp up -- at every stop, or an object the interrupted code held in that
 * register alone could be freed under it meanwhile.
 */
#if MG_ARCH_X86_64
#define GCW_MARK 0x6d67000057410000ull
#define GCW_REGS 15
#else
#define GCW_MARK 0x57410000ull
#define GCW_REGS 7
#endif

/* Which mark a word is, as a bit (k for register k's), or 0. */
static u32 gcw_mark_bit(mg_addr w)
{
    u64 k = (u64)w - GCW_MARK;
    return k < GCW_REGS ? 1u << k : 0;
}

static void test_stop_in_handler(mg_lib *lib, int how)
{
    void *stack[2] = { NULL, NULL };
    mg_thread_regs regs;
    mg_thread *h = NULL;
    const u32 all = (1u << GCW_REGS) - 1;
    u32 missing = 0, first_regs = 0, first_was = 0, first_stack = 0;
    int tid, i, k, stopped = 0, short_of = 0;
    long done;
    tid = FN(lib, int (*)(int, void **), "t_gcw_start")(how, stack);
    CHECK(tid > 0);
    if (tid > 0) h = mg_gthread_host_of_tid(tid);
    CHECK(h != NULL);
    for (i = 0; h && i < 200; i++) {
        u32 in_regs = 0, in_was = 0, on_stack = 0;
        u64 until;
        if (!mg_thread_suspend(h, &regs)) continue;
        stopped++;
        /* (The words the collector takes, as it takes them: dvm/mg_dvm_gc.c, conservative_roots and scan_words.) */
        for (k = 0; k < regs.n; k++) in_regs |= gcw_mark_bit(regs.r[k]);
        for (k = 0; k < regs.n_was; k++) in_was |= gcw_mark_bit(regs.was[k]);
        if (regs.sp >= (mg_addr)stack[0] && regs.sp < (mg_addr)stack[1]) {
            const mg_addr *w = (const mg_addr *)MG_ALIGN_UP(regs.sp, sizeof(mg_addr));
            for (; w + 1 <= (const mg_addr *)stack[1]; w++) on_stack |= gcw_mark_bit(*w);
        }
        mg_thread_resume(h);
        if (stopped == 1) {
            first_regs = in_regs;
            first_was = in_was;
            first_stack = on_stack;
        }
        if ((in_regs | in_was | on_stack) != all) {
            short_of++;
            missing |= all & ~(in_regs | in_was | on_stack);
        }
        until = mg_time_monotonic_ns() + (u64)(i % 5) * 10000ull;
        while (mg_time_monotonic_ns() < until) {}
    }
    done = FN(lib, long (*)(void), "t_gcw_finish")();
    say("  stopped %d times while its handler waited %s: %d with registers it was interrupted with nowhere the collector looks (mask %x); "
        "at the first, marks in its registers %x, in those given of the code it interrupted %x, on its stack %x; the handler's end %ld",
        stopped, how ? "in sigsuspend" : "in guest code", short_of, (unsigned)missing, (unsigned)first_regs, (unsigned)first_was,
        (unsigned)first_stack, done);
    CHECK_INT(stopped, 200);
    CHECK_INT(short_of, 0);
    CHECK_INT(done, 0);
}
#endif

/* What t_round_sum (guest/t_basic.c) adds up, with the host's libm. */
static i64 round_sum_expected(int n)
{
    i64 sum = 0;
    int i;
    for (i = 0; i < n; i++) {
        float x = (float)(i - n / 2) * 0.37109375f + 0.25f;
        double d = (double)x * 1.5;
        sum += (i64)lroundf(x) * 3 + (i64)lrintf(x) * 5 + (i64)roundf(x) * 7 + (i64)floorf(x) * 11 + (i64)ceilf(x) * 13 + (i64)truncf(x) * 17
               + (i64)rintf(x) * 19 + (i64)lround(d) * 23 + (i64)lrint(d) * 29 + (i64)floor(d) * 31 + (i64)ceil(d) * 37 + (i64)round(d) * 41
               + llroundf(x) * 43 + llround(d) * 47;
    }
    return sum;
}

static void test_library(mg_lib *lib, const char *what, const char *scratch)
{
    char buf[128], word[16];
    int a = 0, *counter;
    float f = 0;
    double ip = 0;
    mg_ld_stats st;
    say("guest library: %s", what);
    mg_ld_get_stats(lib, &st);
    CHECK_INT(st.unresolved, 0);
    /* (x86_64: t_fs_left's access of the segment through a register, which nothing can take the place of, is left.) */
    CHECK_INT(st.tp_reads_failed, MG_ARCH_X86_64 ? 1 : 0);

    /* Relocations, data, constructors. */
    CHECK_INT(FN(lib, int (*)(void), "t_ctor_ran")(), 1234);
    CHECK_INT(FN(lib, int (*)(int, int), "t_add")(40, 2), 42);
    /* r9 the guest keeps across calls into the host: on iOS only the entries of mg_host_entry keep it (docs/IOS-ABI.md).
       32-bit ARM's register: the library has the function there alone. */
#if MG_ARCH_ARM32
    CHECK_INT(FN(lib, int (*)(void), "t_r9_kept")(), 1);
#endif
    counter = FN(lib, int *(*)(void), "t_counter_ptr")();
    CHECK(counter && *counter == 5);
    CHECK(!strcmp(FN(lib, const char *(*)(int), "t_name")(2), "two"));
    CHECK(!strcmp(FN(lib, const char *(*)(void), "t_hello")(), "hello from guest"));
    CHECK(SYM(lib, "t_exported_value") && *(int *)SYM(lib, "t_exported_value") == 0x1234);

    /* Floating point across the boundary, both ways. */
    CHECK(near(mg_gd(FN(lib, gdouble (*)(gdouble, gfloat), "t_fmul")(mg_gdb(1.5), mg_gfb(4.0f))), 6.0));
    /* (int, float, double, float, int, double): on ARM r0, r1, [r2:r3], then the stack -- float, int, pad, double. */
    CHECK(near(mg_gf(FN(lib, gfloat (*)(int, gfloat, gdouble, gfloat, int, gdouble), "t_mixed")(1, mg_gfb(2.0f), mg_gdb(3.0), mg_gfb(4.0f), 5, mg_gdb(6.5))), 21.5));
    CHECK(near(mg_gf(FN(lib, gfloat (*)(gfloat), "t_sqrt")(mg_gfb(2.25f))), 1.5));
    CHECK(near(mg_gd(FN(lib, gdouble (*)(gdouble), "t_sin")(mg_gdb(0.5))), sin(0.5)));
    CHECK(near(mg_gd(FN(lib, gdouble (*)(gdouble, gdouble), "t_pow")(mg_gdb(2.0), mg_gdb(10.0))), 1024.0));
    CHECK_INT(FN(lib, long (*)(gdouble), "t_lround")(mg_gdb(-2.5)), -3);
    {
        /* libm's rounding through the library's PLT (ARM entries in the ARM one, as Geekbench's are), against the host's. */
        u64 began = mg_time_monotonic_ns();
        i64 got = FN(lib, i64 (*)(int), "t_round_sum")(8192);
        CHECK(got == round_sum_expected(8192));
        say("  libm's rounding through the PLT: 8192 x 14 calls in %.1f ms", (double)(mg_time_monotonic_ns() - began) / 1e6);
    }
    CHECK(near(mg_gd(FN(lib, gdouble (*)(gdouble, double *), "t_modf")(mg_gdb(3.75), &ip)), 0.75) && near(ip, 3.0));
    CHECK(near(mg_gd(FN(lib, gdouble (*)(const char *), "t_strtod")("-12.5e2")), -1250.0));
    CHECK(near(mg_gd(FN(lib, gdouble (*)(void *, gdouble, gdouble), "t_call_d")((void *)host_hypot, mg_gdb(3.0), mg_gdb(4.0))), 5.0));

    /* Variadics. */
    CHECK_INT(FN(lib, int (*)(char *, int), "t_format")(buf, sizeof(buf)), (int)strlen("42 str 3.142 1234567890123 z beef"));
    CHECK(!strcmp(buf, "42 str 3.142 1234567890123 z beef"));
    CHECK_INT(FN(lib, int (*)(const char *, int *, float *, char *), "t_scan")("17 2.5 word", &a, &f, word), 3);
    CHECK(a == 17 && near(f, 2.5) && !strcmp(word, "word"));
    CHECK_INT(FN(lib, int (*)(void), "t_sum")(), 21);
    FN(lib, void (*)(void), "t_log")();

    /* Integer helpers the compiler calls. */
    CHECK(FN(lib, i64 (*)(i64, i64), "t_div64")(-1234567890123ll, 1000) == -1234567890ll);
    CHECK(FN(lib, i64 (*)(i64, i64), "t_mod64")(-1234567890123ll, 1000) == -123);
    CHECK(FN(lib, u64 (*)(u64, u64), "t_udiv64")(0xFFFFFFFFFFFFFFFFull, 0x10000) == 0xFFFFFFFFFFFFull);
    CHECK_INT(FN(lib, unsigned (*)(unsigned, unsigned), "t_udiv")(1000000, 7), 142857);
    CHECK_INT(FN(lib, int (*)(int, int), "t_mod")(-17, 5), -2);

    /* The heap, callbacks, setjmp, errno. */
    CHECK_INT(FN(lib, int (*)(void), "t_heap")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_sort")(), 1);
    CHECK_INT(FN(lib, int (*)(void *, int), "t_callback")((void *)host_times_three, 5), 16);
    CHECK_INT(FN(lib, int (*)(void), "t_setjmp")(), 77);
    CHECK_INT(FN(lib, int (*)(void), "t_errno")(), GE_NOENT);

    /* Thread-local storage through the thread pointer, and threads. */
    CHECK_INT(FN(lib, int (*)(void), "t_tls_get")(), 100);
    FN(lib, void (*)(int), "t_tls_set")(555);
    CHECK_INT(FN(lib, int (*)(void), "t_tls_get")(), 555);
    counter = FN(lib, int *(*)(void), "t_tls_addr")();
    CHECK(counter && *counter == 555);
    FN(lib, void (*)(int), "t_tls_set")(100);
    CHECK_INT(FN(lib, int (*)(int, int), "t_threads")(8, 2000), 16000);
    /* (bionic's keys: the top bit set; 0 or the bare index is no key, refused, and touches no key's value) */
    CHECK_INT(FN(lib, int (*)(void), "t_key_flag")(), 0);
    /* (fdsan, Android 10's: QQ Music's libfd_scan_setter.so calls android_fdsan_set_error_level from dlsym unchecked) */
    CHECK_INT(FN(lib, int (*)(void), "t_fdsan")(), 0);
    CHECK_INT(FN(lib, int (*)(void), "t_initstate")(), 0);
    CHECK_INT(FN(lib, int (*)(void), "t_tls_app_slot")(), 0);
    /* A wait is woken by what it waits on: a byte passed back and forth over two pipes, with 32 other threads waiting
       in epoll_wait each on an eventfd of its own (an app's Loopers), and with none. */
    {
        long long alone = FN(lib, long long (*)(int, int), "t_wait_herd")(0, 2000);
        long long herd = FN(lib, long long (*)(int, int), "t_wait_herd")(32, 2000);
        say("  2000 round trips over two pipes: %lld us with no other waiter, %lld us with 32 waiting elsewhere", alone, herd);
        /* (Each change woke every waiter: 87 ms and 1.76 s. On a PC busy with other work the two take a millisecond or
           three each, where its scheduling alone is a factor of three: 1056 and 3190 us once, so 20 ms passes too.) */
        CHECK(alone > 0 && herd > 0 && (herd < alone * 3 || herd < 20000));
    }
    /* Four thousand megabytes mapped and unmapped in two pieces each: the addresses come back. */
    CHECK_INT(FN(lib, int (*)(int), "t_map_pieces")(4096), 0);
    /* A 300 KB frame written bottom first, on this thread and on a new one. */
    CHECK_INT(FN(lib, int (*)(int), "t_big_frame")(10), 56);
    /* Threads' stacks as the threads, the host and the collectors find them: on 32-bit ARM the threads' stacks' region's. */
    test_stack_region_guest(lib);
    /* Signals between threads: a thread stopped and let go twenty times, wherever it was found. */
    CHECK_INT(FN(lib, int (*)(int), "t_signals")(20), 0);
    /* pause: a thread waits in it past a signal it has blocked, until a handler has run on it. */
    CHECK_INT(FN(lib, int (*)(void), "t_pause")(), 0);
    /* tkill and tgkill by a thread's id (Mono's collector stops threads so): the handler runs on the thread named. */
    CHECK_INT(FN(lib, int (*)(void), "t_tkill")(), 0);
    /* A wait on a condition ends when it is signalled or broadcast: not when another waiter of it is sent a signal, nor
       after a handler ran on the waiting thread -- such a return waits again (TikTok Lite's libavmdlv2.so waits once, with
       no predicate, for its task's run to end, and released what the running task read). */
    {
        int before = mg_pthread_cond_rewaits();
        CHECK_INT(FN(lib, int (*)(void), "t_cond_waits_kept")(), 0);
        CHECK(mg_pthread_cond_rewaits() > before);
    }
    /* A thread stopped as the collector stops one, 20000 times while signals keep sending it back: its registers its own. */
    test_stop_signalled(lib);
#if MG_ARCH_X86_64 || (MG_ARCH_X86 && MG_HOST_WINDOWS)
    /* And one stopped while a signal's handler waits on it, spinning and in sigsuspend: the interrupted code's registers too. */
    test_stop_in_handler(lib, 0);
    test_stop_in_handler(lib, 1);
#endif
    /* The registers a function keeps for its caller, as they were after each of 300 signals to a thread spinning with marks
       in them, each sent some microseconds after its handler ran for the one before: on Windows, on its way back from
       that interruption (host/mg_host_win32.c, mg_thread_interrupt). */
    {
        long changed = FN(lib, long (*)(int), "t_signal_regs")(300);
        if (changed > 0) say("  registers that came back changed, the first time: %s", FN(lib, const char *(*)(long), "t_signal_regs_seen")(0));
        CHECK_INT(changed, 0);
    }
    {
        char report[448];
        mg_thread_interrupt_report(report, sizeof(report));
        say("  threads interrupted in guest code: %s", report);
    }
    /* Sixteen threads in rounds for a second, short turns on a normal and a recursive mutex: no round stalls. (When a
       woken waiter that lost the race took the lock as uncontended, a thread was left asleep on a free mutex: on this
       PC's x64 build one round in about a thousand, and t_threads hung now and then.) After the checks that time
       waits: just before t_wait_herd it pushed that one's ratio past its bound in a third of the runs. */
    {
        u64 t0 = mg_time_monotonic_ns();
        int rounds = FN(lib, int (*)(int, int, int), "t_mutex_stress")(16, 20, 1000);
        say("  %d rounds of 16 threads taking two mutexes 20 times each, in %d ms (-2: a round stalled)", rounds,
            (int)((mg_time_monotonic_ns() - t0) / 1000000));
        CHECK(rounds >= 100);
    }
    /* A reader kept out by a waiting writer goes in when the writer gives up (pthread_rwlock_timedwrlock): it slept on
       until the next unlock. */
    CHECK_INT(FN(lib, int (*)(void), "t_rwlock_writer_gives_up")(), 0);
    /* A timed rwlock wait ends at its deadline however often it is woken: a writer waits 250 ms for the lock while ten
       readers let go of it one by one every 100 ms. (Each wait was given the whole timeout again: woken by every
       unlock, the writer waited on until the last reader had gone, a second on, and took the lock.) */
    {
        int ms = -1, e = FN(lib, int (*)(int *), "t_rwlock_deadline")(&ms);
        say("  a writer's 250 ms pthread_rwlock_timedwrlock, readers leaving every 100 ms: %d after %d ms", e, ms);
        CHECK(e == GE_TIMEDOUT && ms >= 240 && ms < 600);
    }

    /* Files, the made-up /proc, properties, dlopen. */
    snprintf(buf, sizeof(buf), "/scratch");
    (void)scratch;
    CHECK_INT(FN(lib, int (*)(const char *), "t_files")(buf), 1);
    /* mmap(MAP_FIXED) over the library's own image, anonymous and from a file (bionic/mg_libc_mem.c, over_image: issue #35). */
    CHECK_INT(FN(lib, int (*)(const char *), "t_mmap_over_image")(buf), 2);
    CHECK_INT(FN(lib, int (*)(void), "t_proc")(), 1);
#if MG_ARCH_ARM32
    /* AT_HWCAP says SDIV (idiva, idivt) and VFPv4 where the processor has SDIV, and neither where it has not -- a Surface
       RT's Cortex-A9, as qemu-arm -cpu cortex-a9 plays it: an app that chose its code by them would fault there on VFPv4's
       instructions, or be trapped at every division. NEON either way. */
    {
        gulong words[64];
        size_t n = mg_bionic_auxv_words(words, MG_COUNT(words)), i;
        unsigned long hwcap = 0;
        for (i = 0; i + 1 < n; i += 2)
            if (words[i] == 16) hwcap = (unsigned long)words[i + 1];
        say("  AT_HWCAP 0x%lx: the processor %s SDIV", hwcap, mg_cpu_arm_divide() ? "has" : "has no");
        CHECK_INT((hwcap >> 18) & 1, mg_cpu_arm_divide() ? 1 : 0);
        CHECK_INT((hwcap >> 16) & 1, mg_cpu_arm_divide() ? 1 : 0);
        CHECK_INT((hwcap >> 12) & 1, 1);
    }
#endif
    CHECK_INT(FN(lib, int (*)(void), "t_boot_id")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_cpu_topology")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_cpu_freq")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_cpu_folders")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_proc_status")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_proc_statm")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_proc_pid")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_proc_dir")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_smaps")(), 4);
    CHECK_INT(FN(lib, int (*)(void), "t_props")(), 28);
    CHECK_INT(FN(lib, int (*)(void), "t_dl")(), 4);
    CHECK_INT(FN(lib, int (*)(void), "t_dl_absent")(), 0);
    CHECK_INT(FN(lib, int (*)(void), "t_loader_dl")(), 5);
#if MG_ARCH_ARM32
    /* (Thumb's hooks on libc's hookable entries, and a Thumb or ARM udf as an app's trap: 32-bit ARM's alone.) */
    CHECK_INT(FN(lib, int (*)(void), "t_libc_inline_hook")(), 0);
#endif
    CHECK_INT(FN(lib, int (*)(void), "t_own_code_hook")(), 0);
    {
        /*
         * A JNIEnv function hooked as an app hooks ART's (jni/mg_jni.c, the functions' stubs): GetVersion's page made writable
         * by mprotect, a jump to the hook written over its first instructions, the original called through a trampoline of
         * them; AppGuard's hook of FatalError (Ark ReCode) wrote into the core's own code. And what the stub costs a call:
         * GetVersion through the table, stubs and the core's own functions in it by turns.
         */
        enum { CALLS = 200000 };
        const void *lo = NULL;
        size_t size = 0;
        void **env;
        mg_addr get_version;
        u64 t0, t1, t2;
        int stubbed, direct;
        mg_jni_init();
        env = (void **)mg_jni_env();
        get_version = (mg_addr)((void **)*env)[4] & ~(mg_addr)1;
        CHECK(mg_jni_stubs(&lo, &size) && get_version >= (mg_addr)lo && get_version < (mg_addr)lo + size);
        CHECK_INT(FN(lib, int (*)(void *), "t_jni_hook")(env), 0);
        t0 = mg_time_monotonic_ns();
        stubbed = FN(lib, int (*)(void *, int), "t_jni_calls")(env, CALLS);
        t1 = mg_time_monotonic_ns();
        mg_jni_stubs_for_tests(false);
        direct = FN(lib, int (*)(void *, int), "t_jni_calls")(env, CALLS);
        t2 = mg_time_monotonic_ns();
        mg_jni_stubs_for_tests(true);
        CHECK(stubbed == CALLS && direct == CALLS);
        say("  a JNI call (GetVersion) through its stub %.1f ns, the core's function in the table %.1f ns", (double)(t1 - t0) / CALLS,
            (double)(t2 - t1) / CALLS);
    }
#if MG_ARCH_ARM32 || MG_ARCH_X86_64 || MG_ARCH_X86
    /* (An app's trap delivered to its handler: a udf's SIGILL on 32-bit ARM, sti's SIGSEGV and ud2's SIGILL on the x86s.) */
    CHECK_INT(FN(lib, int (*)(void), "t_trap_hook")(), 0);
#endif
#if MG_ARCH_ARM32
    /* (A plain SIGILL handler's probe, OpenSSL's: the undefined instruction's signal given to it, twice at one place.) */
    CHECK_INT(FN(lib, int (*)(void), "t_sigill_probe")(), 2);
#endif
#if MG_ARCH_X86_64 || MG_ARCH_X86
    CHECK_INT(FN(lib, int (*)(void), "t_self_writing_page")(), 0);
#endif
    CHECK_INT(FN(lib, int (*)(void), "t_libc_more")(), 6);
    CHECK_INT(FN(lib, int (*)(void), "t_shm")(), 9);
    CHECK_INT(FN(lib, int (*)(void), "t_ashmem")(), 10);
    CHECK_INT(FN(lib, int (*)(void), "t_shm_views")(), 6);
    CHECK_INT(FN(lib, int (*)(void), "t_mremap")(), 5);
    CHECK_INT(FN(lib, int (*)(void), "t_mmap_hint")(), 3);
    CHECK_INT(FN(lib, int (*)(void), "t_mmap_refused")(), 5);
    {
        /*
         * Mappings at addresses picked at random, as Chromium's: on a 32-bit host lined up where Windows has room, together,
         * not scattered over the gigabyte the addresses are picked in (bionic/mg_libc_mem.c, hint_followed: Bili-Space's
         * WebView, issue #38); on a 64-bit one where they are asked for. Every one lined up as asked, either way.
         */
        unsigned long sc[3] = {0, 0, 0};
        u32 followed0 = 0, lined0 = 0, followed = 0, lined = 0;
        mg_mmap_hints(&followed0, &lined0, NULL);
        CHECK_INT(FN(lib, int (*)(unsigned long *), "t_mmap_scatter")(sc), 64);
        mg_mmap_hints(&followed, &lined, NULL);
        say("  64 mappings at addresses picked at random: over %lu MB, %lu cut from larger ones, %lu not lined up; addresses followed %u, "
            "taken for how to line up %u", sc[0], sc[1], sc[2], followed - followed0, lined - lined0);
        CHECK_INT(sc[2], 0);
        /* (Within half the gigabyte, where its random addresses spread over all of it, 1001 MB under qemu: the host's own
           placement decides the rest, 141 MB to 259 there. Not on an Android phone, where the process is an app's, its
           addresses cut up by ART's spaces and the zygote's libraries before the core's first mapping: the kernel puts
           each in the highest hole it fits, 1003 MB to 1275 apart on an Xperia Z Ultra -- said, not checked.) */
#if !defined(MG_HOST_ANDROID)
        if (sizeof(void *) == 4) CHECK(sc[0] < 512);
#endif
    }
    {
        /*
         * A WebView's mappings as X's on a 32-bit phone (0.1.0.758), scaled down (t_chromium_maps): what the app holds, the
         * addresses its mappings span, what of them it unmapped and is kept until the rest goes, its views of shared memory,
         * and how far apart they lie -- placed as 0.1.0.758 placed them (an address followed where free and otherwise the
         * mapping anywhere, not lined up; nothing at the top, no pieces: mg_mmap_set_follow_hints(2)) and as now. The same
         * mappings either way, every one lined up as Chromium wants it in the end.
         */
        int pass;
        for (pass = 0; pass < 2; pass++) {
            unsigned long ch[4] = { 0, 0, 0, 0 };
            u64 spanned0 = 0, reserved0 = 0, spanned1 = 0, reserved1 = 0, kept0, kept1, shm0 = 0, shm1 = 0, files = 0;
            int made;
            if (pass == 0) {
                mg_mmap_set_follow_hints(2);
                mg_mmap_set_pieces(0);
                mg_mmap_set_high(0);
                mg_mmap_set_app_high(0);
            }
            mg_g_mapped_addresses(&spanned0, &reserved0);
            kept0 = mg_mmap_kept_unmapped();
            mg_mmap_view_usage(&shm0, &files);
            made = FN(lib, int (*)(unsigned long *), "t_chromium_maps")(ch);
            mg_g_mapped_addresses(&spanned1, &reserved1);
            kept1 = mg_mmap_kept_unmapped();
            mg_mmap_view_usage(&shm1, &files);
            CHECK(made > 0);
            if (made > 0) CHECK_INT(FN(lib, int (*)(void), "t_chromium_maps_free")(), made);
            mg_mmap_set_follow_hints(-1);
            mg_mmap_set_pieces(-1);
            mg_mmap_set_high(-1);
            mg_mmap_set_app_high(-1);
            say("  a WebView's mappings %s: %d, %lu KB the app's; they span %llu KB of addresses (%llu KB of it unmapped by the app and kept), "
                "its views of shared memory %llu KB; over %lu MB; %lu cut from larger ones, %lu not lined up",
                pass ? "now" : "placed as 0.1.0.758 placed them", made, ch[0] >> 10, (unsigned long long)((spanned1 - spanned0) >> 10),
                (unsigned long long)((kept1 - kept0) >> 10), (unsigned long long)((shm1 - shm0) >> 10), ch[1], ch[2], ch[3]);
            CHECK_INT(ch[3], 0);
            /*
             * (Now none cut from a larger mapping: each lined up as it was asked for. How far apart they lie, and whether the
             * old way had to cut, is the host's placement's: under qemu 932 MB and 273 to 575, nothing cut either way, as the
             * lined-up address after the one given back is free there. On the phone 758 kept a cut 4 MB for each of 16 super
             * pages and 512 KB for each of some 180 pages of V8's, 77 MB of X's 2 GB: the WebView's mappings in its log.)
             */
            if (pass == 1 && sizeof(void *) == 4) CHECK_INT(ch[2], 0);
        }
    }
    CHECK_INT(FN(lib, int (*)(void), "t_surface_control")(), 4);
    CHECK_INT(FN(lib, int (*)(void), "t_hardware_buffer")(), 6);
    CHECK_INT(FN(lib, int (*)(void), "t_aaudio")(), 2);
    CHECK_INT(FN(lib, int (*)(void), "t_cpuclock")(), 6);
    CHECK_INT(FN(lib, int (*)(const char *), "t_ffcalls")(buf), 7);
    /* Go's runtime, as a library: its init function finds the auxiliary vector past envp, and its calls by number go. */
    CHECK_INT(FN(lib, int (*)(void), "t_init_auxv")(), 1);
    CHECK_INT(FN(lib, int (*)(void), "t_vdso")(), 0);
    /* The linker's list of libraries as Mir Pay's libgp.so finds it: /proc/self/stat, the first stack, AT_PHDR, DT_DEBUG. */
    CHECK_INT(FN(lib, int (*)(void), "t_link_map_walk")(), 0);
    /* libc.so as shadowhook's xDL finds it: dl_iterate_phdr's walk, the executable first, then the system's libraries. */
    CHECK_INT(FN(lib, int (*)(void), "t_iterate_phdr_libc")(), 0);
    /* liblog's event log writers, which that code looks up in liblog.so's symbols. */
    CHECK_INT(FN(lib, int (*)(void), "t_event_log")(), 0);
    /* The same list from the executable's file and maps, as T-Bank's and Mir Pay's unpacked protection code finds it. */
    CHECK_INT(FN(lib, int (*)(void), "t_exe_file_walk")(), 0);
    /* System calls by number of code written into anonymous memory and made executable: the core's (32-bit ARM), with the
       flag written-svc. */
    mg_patch_set_written_svc(MG_WRITTEN_SVC_ALWAYS);
    CHECK_INT(FN(lib, int (*)(void), "t_anon_code_svc")(), 0);
#if MG_ARCH_ARM32
    /* Every shape with written-svc; without a flag only a system call stub's (r7 set just before the svc and just after it),
       which is what DexProtector's code in T-Bank and Avito has, both calls of t_anon_code_svc too; the others are left as
       written, to the host (under qemu, Linux); none with no-written-svc. */
    CHECK_INT(FN(lib, int (*)(int), "t_anon_code_svc_shape")(0), 1);
    CHECK_INT(FN(lib, int (*)(int), "t_anon_code_svc_shape")(1), 1);
    CHECK_INT(FN(lib, int (*)(int), "t_anon_code_svc_shape")(2), 1);
    mg_patch_set_written_svc(MG_WRITTEN_SVC_DEFAULT);
    CHECK_INT(FN(lib, int (*)(void), "t_anon_code_svc")(), 0);
    CHECK_INT(FN(lib, int (*)(int), "t_anon_code_svc_shape")(0), 1);
#if !defined(__QNXNTO__)
    /* (Not on QNX, the shapes left as written: a Linux system call so is one of QNX's kernel calls there, with Linux's
       registers -- the Leap's ran on into the next page, unmapped, now one and now another. Under qemu it is Linux's own.) */
    CHECK_INT(FN(lib, int (*)(int), "t_anon_code_svc_shape")(1), 0);
    CHECK_INT(FN(lib, int (*)(int), "t_anon_code_svc_shape")(2), 0);
    mg_patch_set_written_svc(MG_WRITTEN_SVC_NEVER);
    CHECK_INT(FN(lib, int (*)(int), "t_anon_code_svc_shape")(0), 0);
#endif
    mg_patch_set_written_svc(MG_WRITTEN_SVC_DEFAULT);
#endif
    mg_patch_set_written_svc(-1);
    CHECK_INT(FN(lib, int (*)(const char *), "t_go_calls")(buf), 0);
    CHECK_INT(FN(lib, int (*)(const char *), "t_go_net_files")(buf), 0);
    /* /proc/self/map_files as Android's, with maps and status: what Google Play's PairIP reads as it starts (issue 20). */
    CHECK_INT(FN(lib, int (*)(const char *), "t_map_files")(buf), 0);
    /* The JNI function table in maps, in libart.so's line, where Discord Phoenix's runtime looks for it to patch it; a function's stub in libart.so's code. */
    mg_jni_init();
    CHECK_INT(FN(lib, int (*)(void *const *, void *const *), "t_jni_table_in_maps")((void *const *)mg_jni_env(), (void *const *)mg_jni_vm()), 0);
#if MG_ARCH_X86_64
    /* System calls of the library's own (x86/mg_patch_x86.c): six of its seven led out to the core, the seventh left. */
    CHECK_INT(st.svc_sites, 6);
    CHECK_INT(FN(lib, int (*)(void), "t_raw_syscall")(), 0);
    /* Accesses of the thread pointer's segment through a register, Go's and C's initial-exec ones (x86/mg_patch_x86.c):
       nineteen led out to pieces of island, t_fs_left's left; on this thread and a new one, registers and flags kept, a
       thread interrupted two hundred times in the middle of them. */
    CHECK_INT(st.tp_led_out, 19);
    CHECK_INT(FN(lib, int (*)(void), "t_fs_access")(), 0);
#endif
#if MG_ARCH_X86
    /* x86's `int 0x80` of the library's own, made a system call where Windows faults at it (mg_core.c). */
    CHECK_INT(FN(lib, int (*)(void), "t_x86_int80")(), 0);
#endif
    CHECK_INT(FN(lib, int (*)(void), "t_ifunc")(), 205);
    CHECK_INT(FN(lib, int (*)(void), "t_chrome_cmdline")(), 3);
    CHECK_INT(FN(lib, int (*)(const char *), "t_flock")(buf), 3);
    /* Named pipes as Realm makes and uses them (mkfifo by mknod, O_RDWR, poll, edge-triggered epoll), and as Linux has them. */
    CHECK_INT(FN(lib, int (*)(const char *), "t_fifo")(buf), 31);
    /* A listing's descriptor (dirfd), as Rust's std stats each entry by it (fstatat). */
    CHECK_INT(FN(lib, int (*)(const char *), "t_dirfd")(buf), 3);
    /* Realm's reader view: a file mapped shared over a reservation (MAP_FIXED) is kept in step with its commits (bionic/mg_libc_mem.c, fixed_file_join). */
    CHECK_INT(FN(lib, int (*)(const char *), "t_realm_view")(buf), 7);
    /* (No Android root here, so no /system/fonts: an empty iterator, opened and closed; the fonts themselves under the apps' runs.) */
    CHECK(FN(lib, int (*)(void), "t_fonts")() >= 0);
    CHECK_INT(FN(lib, int (*)(void), "t_timerfd")(), 8);
    CHECK_INT(FN(lib, int (*)(void), "t_timerfd_syscall")(), 4);
    /* signalfd (Apple Music's libdispatch.so) and getopt_long (its libmediaplatform.so), bionic's/Linux's (t_basic.c). */
    CHECK_INT(FN(lib, int (*)(void), "t_signalfd")(), 12);
    CHECK_INT(FN(lib, int (*)(void), "t_getopt")(), 10);
    CHECK_INT(FN(lib, int (*)(void), "t_fnmatch")(), 16);
    CHECK_INT(FN(lib, int (*)(const char *), "t_stack")("a string that fits"), 18);
}

/*
 * The app's libraries and the runtime's, kept apart (ld/mg_ld.h): there is a
 * libt_same.so of each kind, and a library of each kind that needs
 * "libt_same.so". The runtime's are loaded first, so that anything that
 * looked for a library or a symbol by name alone would find the wrong one.
 *
 * The runtime's two are in the folder runtime/ beside the others: on a phone
 * <package>/selftest/runtime, which tools/build-appx.sh packs. A package
 * without it once failed here as if the linker mixed the two kinds; it is now
 * said as what it is.
 */
static void test_guest_kinds(const char *libdir)
{
    char *runtime_dir = mg_sprintf("%s/runtime", libdir), *probe = mg_sprintf("%s/libt_ruser.so", runtime_dir);
    mg_lib *ruser, *user, *rsame, *same, *in = NULL;
    mg_stat st;
    bool there;
    say("guest libraries: the app's and the runtime's of one name");
    there = mg_path_stat(probe, &st, NULL) && !st.is_dir;
    if (!there) say("  %s is not there: the runtime's test libraries were not packed with the others", probe);
    CHECK(there);
    free(probe);
    mg_ld_add_runtime_dir(runtime_dir);
    free(runtime_dir);
    if (!there) return;
    /* Each kind is looked for only where it is kept. */
    CHECK(mg_ld_load_runtime("libt_basic.so") == NULL && mg_ld_load("libt_ruser.so") == NULL);
    ruser = mg_ld_load_runtime("libt_ruser.so");
    CHECK(ruser && mg_ld_init(ruser) && mg_ld_lib_is_runtime(ruser));
    /* What it needs was loaded with it, as the runtime's; the app has no library of that name yet. */
    rsame = mg_ld_find_runtime_lib("libt_same.so");
    CHECK(rsame && mg_ld_lib_is_runtime(rsame) && mg_ld_find_lib("libt_same.so") == NULL);
    user = mg_ld_load("libt_user.so");
    CHECK(user && mg_ld_init(user) && !mg_ld_lib_is_runtime(user));
    same = mg_ld_find_lib("libt_same.so");
    CHECK(same && same != rsame && !mg_ld_lib_is_runtime(same) && mg_ld_find_runtime_lib("libt_same.so") == rsame);
    if (!ruser || !user || !same || !rsame) return;
    /* Each got the libt_same.so of its own kind. */
    CHECK_INT(FN(ruser, int (*)(void), "t_ruser_which")(), 202);
    CHECK_INT(FN(user, int (*)(void), "t_user_which")(), 101);
    /* Its thread-local pointer, relocated, in this thread's block, which existed before the library did. */
    CHECK_INT(FN(user, int (*)(void), "t_user_tls_len")(), 19);
    /* A name only the other kind exports is not bound across: the weak import stays zero on both sides. */
    CHECK_INT(FN(ruser, int (*)(void), "t_ruser_stray")(), -1);
    CHECK_INT(FN(user, int (*)(void), "t_user_stray")(), -1);
    /* dlsym(RTLD_DEFAULT), which is the app's: its own libraries, never the runtime's. */
    CHECK(mg_ld_sym(NULL, "t_same_app_only") != NULL && mg_ld_sym(NULL, "t_same_runtime_only") == NULL && mg_ld_sym(NULL, "t_ruser_which") == NULL);
    CHECK(mg_ld_lib_of(mg_ld_sym(NULL, "t_same_which")) == same);
    /* dlsym's own handles -- 32-bit bionic's RTLD_DEFAULT and RTLD_NEXT, 64-bit bionic's (0 and -1) -- are the app's
       libraries, never a library: -1 was read as one at 0x127 (the Play Store's sign-in on an x64 PC, 0.1.0.699). */
    {
        void *(*sym)(void *, const char *) = (void *(*)(void *, const char *))mg_bionic_find("dlsym");
        void *want = mg_ld_sym(NULL, "t_same_app_only");
        CHECK(sym != NULL && want != NULL);
        if (sym) {
            CHECK(sym(NULL, "t_same_app_only") == want && sym((void *)~(mg_addr)0, "t_same_app_only") == want);
            CHECK(sym((void *)(mg_addr)0xFFFFFFFFu, "t_same_app_only") == want && sym((void *)(mg_addr)0xFFFFFFFEu, "t_same_app_only") == want);
        }
    }
    /* And by kind: where the runtime looks for its classes' native methods, and the app for its own. */
    CHECK(mg_ld_sym_among(true, "t_same_which", &in) != NULL && in == rsame);
    CHECK(mg_ld_sym_among(false, "t_same_which", &in) != NULL && in == same);
    CHECK(mg_ld_sym_among(true, "t_user_which", &in) == NULL && in == NULL && mg_ld_sym_among(false, "t_ruser_which", NULL) == NULL);
    /* Loading either again by name gives the one already there. */
    CHECK(mg_ld_load("libt_same.so") == same && mg_ld_load_runtime("libt_same.so") == rsame);
    /* A service has its own copy of a client's library, and resolves dependencies there. */
    {
        char *same_path = mg_sprintf("%s/libt_same.so", libdir), *user_path = mg_sprintf("%s/libt_user.so", libdir);
        mg_lib *service_same, *service_user;
        int previous = mg_ld_set_scope(15);
        CHECK(mg_ld_find_lib("libt_same.so") == NULL && mg_ld_sym(NULL, "t_same_app_only") == NULL);
        service_same = mg_ld_load_file(same_path);
        service_user = mg_ld_load_file(user_path);
        CHECK(service_same && service_same != same && service_same != rsame);
        CHECK(service_user && service_user != user && mg_ld_init(service_user));
        if (service_user) {
            CHECK_INT(FN(service_user, int (*)(void), "t_user_which")(), 101);
            CHECK(mg_ld_sym_deep(service_user, "t_same_which", &in) != NULL && in == service_same);
        }
        CHECK(mg_ld_sym_among(false, "t_same_which", &in) != NULL && in == service_same);
        CHECK(mg_ld_find_runtime_lib("libt_same.so") == rsame);
        mg_ld_set_scope(previous);
        CHECK(mg_ld_find_lib("libt_same.so") == same && mg_ld_sym_among(false, "t_same_which", &in) != NULL && in == same);
        free(same_path); free(user_path);
    }
    /*
     * A library loaded by the path the app named it by (System.load of a file in its data folder, as Facebook's SoLoader loads
     * what it unpacked into lib-compressed) is named by that path, as Android's linker names it: dladdr's dli_fname, which
     * libdexload.so takes the folder of to find its siblings there (it crashed in strlen on the bare name, 0.1.0.826); and an
     * app's library from the APK by its path in the app's library folder, as maps says.
     */
    {
        typedef struct { const char *fname; const void *fbase; const char *sname; const void *saddr; } dl_info_t;
        int (*dl_addr)(const void *, dl_info_t *) = (int (*)(const void *, dl_info_t *))mg_bionic_find("dladdr");
        static const char guest[] = "/data/data/megler.test/lib-compressed/libt_user.so";
        char *user_path = mg_sprintf("%s/libt_user.so", libdir), *same_path = mg_sprintf("%s/libt_same.so", libdir);
        int previous = mg_ld_set_scope(16);
        mg_lib *by_path = mg_ld_load_file(same_path) ? mg_ld_load_file_at(user_path, guest) : NULL;
        dl_info_t di;
        mg_ld_set_scope(previous);
        CHECK(dl_addr != NULL && by_path != NULL);
        if (dl_addr && by_path) {
            void *fn = mg_ld_sym_deep(by_path, "t_user_which", NULL);
            CHECK(!strcmp(mg_ld_lib_path(by_path), guest));
            memset(&di, 0, sizeof(di));
            CHECK(fn && dl_addr(fn, &di) && di.fname && !strcmp(di.fname, guest) && di.fbase == mg_ld_lib_base(by_path));
            say("  a library loaded by its path is named %s by dladdr", di.fname ? di.fname : "(nothing)");
            memset(&di, 0, sizeof(di));
            fn = mg_ld_sym_deep(user, "t_user_which", NULL);
            CHECK(fn && dl_addr(fn, &di) && di.fname && di.fname[0] == '/' && strstr(di.fname, "/lib/") && !strcmp(strrchr(di.fname, '/'), "/libt_user.so"));
            say("  and one of the APK's %s", di.fname ? di.fname : "(nothing)");
        }
        free(user_path);
        free(same_path);
    }
}

#if !MG_ARCH_X86
/*
 * A goroutine's stack in Go's heap, given back with madvise and run on again (core/tests/guest/t_go.c: a library of Go's
 * by its build ID note). Given back as Go's runtime gives its heap's pages back, by number from its own code: committed
 * again at once (bionic/mg_libc_mem.c), zero, the app's memory as the frames line counts it as before, and nothing takes
 * a page back -- not the goroutine's first frame on its stack, not a read of the rest of the heap -- there is none to
 * take. (Decommitted instead, that frame's first touch ends the process on Windows: the fault's records are due on the
 * very page the stack pointer is in.) Given back by any other code, on a POSIX host: decommitted, and the goroutine's
 * first touch of its own stack's page is a fault the handler takes on its stack for faults (host/mg_host_posix.c) and
 * repairs.
 */
static void test_go_stack(void)
{
    enum { STACK = 256 * 1024 };
    mg_lib *go = mg_ld_load("libt_go.so");
    mg_ld_stats st;
    u64 given0 = 0, again0 = 0, anon0 = 0, given = 0, again = 0, anon = 0;
    say("guest library: a goroutine's stack in Go's heap, given back with madvise and run on again");
    CHECK(go && mg_ld_init(go));
    if (!go) return;
    CHECK(mg_ld_lib_is_go(go));
    mg_ld_get_stats(go, &st);
#if MG_ARCH_ARM32
    /* Its Thumb svc a trap; its four ARM ones, Go's runtime's way, led out to the core (arm/mg_patch.c). */
    CHECK_INT(st.svc_sites, 5);
    CHECK_INT(st.svc_led_out, 4);
    {
        /*
         * Made so, on the thread's own stack and on a goroutine's of two kilobytes with no memory below it, here and on four
         * threads of their own (t_go_arm_svc): registers, flags and VFP registers kept, nothing written below the
         * goroutine's sp but the way out's 16 bytes; the 500 calls on goroutines' stacks made on the threads' stacks for
         * system calls. A trap's handler ran below such a stack's sp, where Windows laid the trap's records: MCO
         * Advanced's libgojni.so ended so as its runtime started (package 669).
         */
        u32 made0 = 0, on0 = 0, made = 0, on = 0;
        mg_core_svc_calls(&made0, &on0);
        CHECK_INT(FN(go, long (*)(void), "t_go_arm_svc")(), 0);
        mg_core_svc_calls(&made, &on);
        say("  ARM svc led out: %u calls, %u of them on a stack for system calls", made - made0, on - on0);
        CHECK(made - made0 == 1305 && on - on0 >= 500 && on - on0 < made - made0);
    }
    /*
     * SIGURG, Go's async preemption, sent by tgkill to a thread on a goroutine's stack whose handler asked for its alternate
     * signal stack (SA_ONSTACK): run on that stack, spinning and inside a futex wait led out to the core, its own call by
     * number inside the wait's coming back right (t_go_arm_altstack). WhatsApp's libgojni.so threw "non-Go code set up
     * signal handler without SA_ONSTACK flag" and ended (HP Elite x3, 0.1.0.886).
     */
    say("  a signal's handler on the thread's alternate signal stack (SA_ONSTACK), spinning and inside a call led out");
    CHECK_INT(FN(go, long (*)(void), "t_go_arm_altstack")(), 0);
#else
    /* (Its calls of three arguments and of six: t_go_syscall3, t_go_syscall6.) */
    CHECK_INT(st.svc_sites, 2);
#if MG_ARCH_ARM64
    /* (Led out to the core, as every library's svc on ARM64: arm64/mg_patch_arm64.c.) */
    CHECK_INT(st.svc_led_out, 2);
#endif
#endif
#if MG_ARCH_ARM32
    /* Its ARM reads of the thread pointer, Go's load_g's way, through the island: the guest's. */
    CHECK(FN(go, mg_addr (*)(mg_addr), "t_go_arm_tp_add")(8) == (mg_addr)mg_guest_tp_get() + 8);
    CHECK(FN(go, mg_addr (*)(void), "t_go_arm_tp_lit")() == (mg_addr)mg_guest_tp_get() + 12);
#endif
    /* prctl by number: the names Go's runtime gives its mappings refused as a kernel without them refuses them (EINVAL),
       a thread's name set and read as libc's prctl does it (MCO Advanced's libgojni.so, package 669). */
    CHECK_INT(FN(go, long (*)(void), "t_go_prctl")(), 0);
    CHECK_INT(FN(go, long (*)(long), "t_go_heap_new")(3), 14);
    mg_mmap_given_back(&given0, &again0);
    mg_mmap_usage(&anon0, NULL);
    CHECK_INT(FN(go, long (*)(long), "t_go_give_back")(0), 0);
    CHECK_INT(FN(go, long (*)(long), "t_go_give_back")(1), 0);
    mg_mmap_given_back(&given, &again);
    mg_mmap_usage(&anon, NULL);
    CHECK(given - given0 == 2 * STACK && anon == anon0);
    CHECK_INT(FN(go, long (*)(long), "t_go_run")(4), 16);
    CHECK_INT(FN(go, long (*)(long), "t_go_nonzero")(1), 0);
    mg_mmap_given_back(&given, &again);
    CHECK(again == again0);
#if defined(__APPLE__)
    /* (Given back by other code, on iOS: fresh zero pages in their place, with their access -- no fault takes them back,
       and a goroutine put on them runs. A fault there would end the process: host/mg_host_darwin.c, mg_mem_discard.) */
    CHECK_INT(FN(go, long (*)(long), "t_go_give_back")(2), 0);
    CHECK_INT(FN(go, long (*)(long), "t_go_nonzero")(0), 0);
    CHECK_INT(FN(go, long (*)(long), "t_go_run")(5), 18);
    mg_mmap_given_back(&given, &again0);
    CHECK(again0 == again);
    /* (Not on QNX: its libc has no SA_ONSTACK, so there is no stack for faults to repair a goroutine's touch of its own
       decommitted stack on -- the signal's frame itself would go on that page. Go's own giving back is kept, above.) */
#elif !defined(_WIN32) && !defined(MG_CORE_ELF) && !defined(__QNXNTO__)
    CHECK_INT(FN(go, long (*)(long), "t_go_give_back")(2), 0);
    mg_mmap_usage(&anon, NULL);
    CHECK(anon0 - anon == STACK);
    CHECK_INT(FN(go, long (*)(long), "t_go_run")(5), 18);
    mg_mmap_given_back(&given, &again0);
    say("  given back by other code: %u KB taken back by the goroutine's faults on its own stack", (unsigned)((again0 - again) >> 10));
    CHECK(again0 > again);
#endif
    FN(go, void (*)(void), "t_go_heap_free")();
}
#endif

#if MG_ARCH_ARM32
/*
 * A library of Go's larger than a branch reaches has ARM sites no island is in reach of: Haven's libgojni.so (148 MB) has
 * its three reads of the thread pointer 43 MB in, which were left as they were, and the app ended writing to address 8 as
 * Go's runtime started (issue #42). The far form (arm/mg_patch.c) without a library of 64 MB: libt_go.so again, as
 * libt_go_far.so, with no island taken to be in reach. Its two ARM reads -- one followed by an add, one by a load of a
 * literal -- read the guest's thread pointer; of its four ARM system calls the two followed by an instruction that can
 * be moved are led out so (getpid's, whose result is the layer's), the two followed by a push or a pop of several are traps.
 */
static void test_go_far(void)
{
    mg_lib *go;
    mg_ld_stats st;
    say("guest library: a library of Go's with no island in a branch's reach, its ARM sites jumping to theirs by address");
    mg_patch_set_far_only(true);
    go = mg_ld_load("libt_go_far.so");
    mg_patch_set_far_only(false);
    CHECK(go && mg_ld_init(go));
    if (!go) return;
    mg_ld_get_stats(go, &st);
    CHECK_INT(st.far_sites, 4);
    CHECK_INT(st.tp_reads, 2);
    CHECK_INT(st.tp_reads_failed, 0);
    CHECK_INT(st.svc_sites, 5);
    CHECK_INT(st.svc_led_out, 2);
    CHECK(FN(go, mg_addr (*)(mg_addr), "t_go_arm_tp_add")(8) == (mg_addr)mg_guest_tp_get() + 8);
    CHECK(FN(go, mg_addr (*)(void), "t_go_arm_tp_lit")() == (mg_addr)mg_guest_tp_get() + 12);
    CHECK_INT(FN(go, long (*)(void), "t_go_arm_getpid")(), FN(go, long (*)(long, long, long, long), "t_go_syscall3")(20, 0, 0, 0));
    CHECK(FN(go, long (*)(void), "t_go_arm_getpid")() > 0);
}

/*
 * A library's Thumb reads of the thread pointer with no island in a branch's reach and no far form (not Go's): Roblox's
 * libroblox.so (76 MB) had six in its middle, left as they were, and read through the processor's number + 8 as it started
 * (issue #82). Each is made a trap the fault handler answers (arm/mg_patch.c, trap_tp_read): libt_text.so again, as
 * libt_text_far.so, with no island taken to be in reach -- its tx_tp (mrc; bx lr) and tx_tp_straddle (the read across a
 * page's end) give the guest's thread pointer.
 */
static void test_tp_trapped(void)
{
    mg_lib *lib;
    mg_ld_stats st;
    say("guest library: Thumb thread-pointer reads with no island in a branch's reach made traps");
    mg_patch_set_far_only(true);
    lib = mg_ld_load("libt_text_far.so");
    mg_patch_set_far_only(false);
    CHECK(lib && mg_ld_init(lib));
    if (!lib) return;
    mg_ld_get_stats(lib, &st);
    CHECK_INT(st.tp_trapped, 2);
    CHECK_INT(st.tp_reads, 2);
    CHECK_INT(st.tp_reads_failed, 0);
    CHECK(FN(lib, void *(*)(void), "tx_tp")() == (void *)mg_tls_thread_pointer());
    CHECK(FN(lib, void *(*)(void), "tx_tp_straddle")() == (void *)mg_tls_thread_pointer());
    CHECK(FN(lib, void *(*)(void), "tx_tp")() == (void *)mg_tls_thread_pointer());
}
#endif

/*
 * The reservations Go's runtime makes for its heap as it starts (t_go_reserve: mallocinit's on a 32-bit processor, by
 * number from the library's code). On a 32-bit host its arena's 516, 260 and 132 MB are refused with ENOMEM
 * (bionic/mg_libc_mem.c, go_up_front_refused), as WhatsApp's libgojni.so took 516 MB of the phone's 2 GB so; its
 * metadata's 2.3 MB, the 4 MB its heap then grows by, 60 MB by number and 64 MB through libc's mmap are not refused, and
 * the 4 MB arena takes writes; 8 MB asked anywhere, as Go asks for its next arena where its hint is not followed, comes lined
 * up on 4 MB, which Go then uses whole (go_lined_up). On a 64-bit host nothing is refused.
 */
static void test_go_reserve(void)
{
    mg_lib *go = mg_ld_load("libt_go.so");
    long out[9];
    u32 refused0 = 0, refused = 0;
    u64 bytes0 = 0, bytes = 0;
    int i;
    say("guest library: the reservations Go's runtime makes for its heap as it starts");
    CHECK(go && mg_ld_init(go));
    if (!go) return;
    mg_mmap_go_refused(&refused0, &bytes0);
    CHECK_INT(FN(go, long (*)(long *), "t_go_reserve")(out), 0);
    mg_mmap_go_refused(&refused, &bytes);
    say("  the arena of 516, 260 and 132 MB: %ld, %ld, %ld; the heap's first 4 MB at %p; %u reservations refused (%u MB)", out[1], out[2], out[3],
        (void *)out[4], refused - refused0, (unsigned)((bytes - bytes0) >> 20));
    for (i = 1; i <= 3; i++) {
        if (sizeof(void *) == 4) CHECK_INT(out[i], -12);
        else CHECK((unsigned long)out[i] < (unsigned long)-4095L);
    }
    CHECK_INT(refused - refused0, sizeof(void *) == 4 ? 3 : 0);
    CHECK(bytes - bytes0 == (sizeof(void *) == 4 ? (u64)(908u << 20) : 0));
    CHECK((unsigned long)out[0] < (unsigned long)-4095L);
    CHECK(out[4] && !((unsigned long)out[4] & ((4ul << 20) - 1)));
    CHECK_INT(out[5], 0);
    CHECK(out[6] != -1);
    CHECK((unsigned long)out[7] < (unsigned long)-4095L);
    if (sizeof(void *) == 4) CHECK_INT(out[8], 1);
    else CHECK(out[8] == 0 || out[8] == 1);
}

/*
 * Imports nothing provides (guest/t_unres.c): the library's line in the log as it loads names each, once however many
 * relocations ask for it, as many as the line has room for and then how many more. DANA's libjabe.so had one and the line
 * said "1 imports are not provided", which one only at the loader's verbosity 2 (0.1.0.678). A function's import is a stub
 * that says so when called and gives 0; a variable's is NULL.
 */
static char g_unres_line[600], g_unres_called[200], g_unres_weak_line[600];
static mg_log_sink g_unres_before;
static void *g_unres_before_user;

static void unres_sink(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "imports are not provided")) mg_strlcpy(g_unres_line, line, sizeof(g_unres_line));
    if (strstr(line, "weak imports nobody provides")) mg_strlcpy(g_unres_weak_line, line, sizeof(g_unres_weak_line));
    if (strstr(line, "which nothing provides")) mg_strlcpy(g_unres_called, line, sizeof(g_unres_called));
    if (g_unres_before) g_unres_before(level, line, g_unres_before_user);
}

static int count_in(const char *s, const char *what)
{
    int n = 0;
    for (s = strstr(s, what); s; s = strstr(s + 1, what)) n++;
    return n;
}

static void test_unresolved_imports(void)
{
    static const char *const names[] = { "mg_absent_one", "mg_absent_two", "mg_absent_data" };
    const char *long_name = "mg_absent_function_whose_name_is_rather_long_number_";
    size_t before = mg_ld_unresolved_count();
    mg_ld_stats st;
    mg_lib *lib;
    char more[64];
    int i, said;
    say("guest library: imports nothing provides, named in the log as it loads");
    mg_log_get_sink(&g_unres_before, &g_unres_before_user);
    mg_log_set_sink(unres_sink, NULL);
    g_unres_line[0] = 0;
    g_unres_weak_line[0] = 0;
    lib = mg_ld_load("libt_unres.so");
    say("  %s", g_unres_line[0] ? g_unres_line : "(no line)");
    say("  %s", g_unres_weak_line[0] ? g_unres_weak_line : "(no line of weak imports)");
    CHECK(lib != NULL && mg_ld_init(lib));
    if (lib) {
        void *thermal;
        mg_ld_get_stats(lib, &st);
        /*
         * Weak imports: the system's AThermal_acquireManager bound (a manager made), one nobody provides 0 and named in a line
         * of its own -- 2GIS's call of AThermal_acquireManager went to 0 with nothing in the log (0.1.0.799) -- and a
         * thread_local's initializer 0 and not named, as it is 0 by design.
         */
        CHECK_INT(st.weak_absent, 1);
        CHECK(strstr(g_unres_weak_line, "ld: libt_unres.so: 1 weak imports nobody provides, 0 as on a phone without them: mg_absent_weak") != NULL);
        CHECK(!strstr(g_unres_weak_line, "AThermal") && !strstr(g_unres_weak_line, "_ZTH"));
        CHECK(!strstr(g_unres_line, "mg_absent_weak"));
        thermal = FN(lib, void *(*)(void), "t_unres_thermal")();
        CHECK(thermal != NULL);
        if (thermal && mg_bionic_find("AThermal_releaseManager")) ((void (*)(void *))mg_bionic_find("AThermal_releaseManager"))(thermal);
        CHECK_INT(FN(lib, int (*)(int), "t_unres_weak")(5), -1);
        CHECK_INT(FN(lib, int (*)(void), "t_unres_tls_init")(), 0);
        CHECK_INT(st.unresolved, 3);
        CHECK_INT((int)(mg_ld_unresolved_count() - before), 3);
        CHECK(strstr(g_unres_line, "ld: libt_unres.so: 3 imports are not provided: ") != NULL);
        for (i = 0; i < 3; i++) CHECK_INT(count_in(g_unres_line, names[i]), 1);
        CHECK(!strstr(g_unres_line, " more"));
        g_unres_called[0] = 0;
        CHECK_INT(FN(lib, int (*)(int), "t_unres_call_one")(5), 7);
        CHECK(strstr(g_unres_called, "mg_absent_one") != NULL);
        CHECK_INT(FN(lib, int (*)(void), "t_unres_call_two")(), 9);
        CHECK(FN(lib, int *(*)(void), "t_unres_data")() == NULL);
        CHECK(FN(lib, void *const *(*)(void), "t_unres_pointers")()[1] == NULL);
    }
    g_unres_line[0] = 0;
    lib = mg_ld_load("libt_unres_many.so");
    say("  %s", g_unres_line[0] ? g_unres_line : "(no line)");
    CHECK(lib != NULL);
    if (lib) {
        mg_ld_get_stats(lib, &st);
        CHECK_INT(st.unresolved, 40);
        CHECK(strstr(g_unres_line, "ld: libt_unres_many.so: 40 imports are not provided: mg_absent_function_whose_name_is_rather_long_number_") != NULL);
        said = count_in(g_unres_line, long_name);
        snprintf(more, sizeof(more), ", and %d more", 40 - said);
        CHECK(said >= 4 && said < 40);
        CHECK(strstr(g_unres_line, more) != NULL);
        CHECK(strlen(g_unres_line) < 400);
    }
    mg_log_set_sink(g_unres_before, g_unres_before_user);
}

/*
 * The system's libc.so (ld/mg_ld.c, "the system's libc.so"; tools/libc-so.py), from system/ beside the libraries
 * (tools/build-guest.sh): loaded as the runtime's, its stubs' GOT entries bound to the core's functions and nothing of its
 * code changed; dlsym of a function the core has gives its stub, of one it has not nothing. libt_libc.so's imports of the C
 * library are bound into it, its versioned ones too, and every way of asking about it -- maps, the file read at the mapped
 * offsets, dladdr, dl_iterate_phdr, dlopen, dlsym -- says the same (guest/t_libc.c). And what the stub costs a call: strlen
 * through it against the core's own, both called through a pointer from guest code.
 */
static void test_system_libc(const char *libdir)
{
    char *path = mg_sprintf("%s/system/libc.so", libdir);
    mg_stat stat;
    mg_lib *libc, *lib;
    mg_ld_stats st;
    void *stub, *core;
    bool there = mg_path_stat(path, &stat, NULL) && !stat.is_dir;
    say("the system's libc.so, a library of its own");
    if (!there) say("  (no system/libc.so in %s: tools/build-guest.sh builds it with the NDK)", libdir);
    free(path);
    if (!there) return;
    libc = mg_ld_system_libc();
    CHECK(libc != NULL && mg_ld_is_system_libc(libc) && mg_ld_lib_is_runtime(libc));
    if (!libc) return;
    mg_ld_get_stats(libc, &st);
    CHECK_INT(st.tp_reads + st.svc_sites + st.plt_entries + st.tp_led_out, 0);
    CHECK_INT(st.unresolved, 0);
    stub = mg_ld_system_function("strlen");
    core = mg_bionic_find("strlen");
    CHECK(stub && core && stub != core && mg_ld_lib_of(stub) == libc);
    CHECK(mg_ld_system_function("megler_no_such_function") == NULL);
    CHECK(mg_ld_sym(NULL, "strlen") == stub);
    lib = mg_ld_load("libt_libc.so");
    CHECK(lib && mg_ld_init(lib));
    if (!lib) return;
    CHECK_INT(FN(lib, int (*)(void), "t_libc_real")(), 0);
    /* ___close and __openat found in libc.so's .symtab, hooked inline and called through, as AppGuard does (Ark ReCode). */
    CHECK_INT(FN(lib, int (*)(void), "t_libc_internal_hooks")(), 0);
    /* sigaction and signal hooked inline at their exports and called through, as Facebook's libdexload does (issue #69). */
    CHECK_INT(FN(lib, int (*)(void), "t_libc_signal_hooks")(), 0);
    CHECK(mg_ld_system_function("___close") == NULL && mg_bionic_find("___close") == NULL);
    {
        void *openat_export = mg_ld_system_function("__openat");
        CHECK(MG_GUEST_LP64 ? openat_export == NULL : openat_export != NULL && mg_ld_lib_of(openat_export) == libc);
    }
    CHECK(FN(lib, void *(*)(void), "t_libc_strlen")() == stub);
    {
        size_t (*calls)(void *, long) = (size_t (*)(void *, long))mg_ld_sym(lib, "t_libc_calls");
        long n = 2000000;
        u64 t0, t1, t2;
        int round;
        double best_stub = 1e30, best_core = 1e30;
        for (round = 0; calls && round < 5; round++) {
            t0 = mg_time_monotonic_ns();
            CHECK_INT(MG_GFN(size_t (*)(void *, long), calls)(stub, n), (size_t)n * 3);
            t1 = mg_time_monotonic_ns();
            CHECK_INT(MG_GFN(size_t (*)(void *, long), calls)(core, n), (size_t)n * 3);
            t2 = mg_time_monotonic_ns();
            if ((double)(t1 - t0) / n < best_stub) best_stub = (double)(t1 - t0) / n;
            if ((double)(t2 - t1) / n < best_core) best_core = (double)(t2 - t1) / n;
        }
        say("  strlen(\"abc\") from guest code through a pointer: %.2f ns a call through libc.so's stub, %.2f ns to the core's own "
            "(the best of 5 rounds of %ld)", best_stub, best_core, n);
    }
    /* The linker as a file and a line of maps, its own functions in its .symtab, do_dlopen hooked (AppGuard's way). */
    CHECK_INT(FN(lib, int (*)(void), "t_linker_real")(), 0);
    {
        /*
         * libart.so as a protector finds it (t_art.cpp): ART's entry points in the file maps names, IsVerificationEnabled's
         * offset and answer; OpenCommon hooked inline, ArtDexFileLoader::Open called from guest code with a DEX header
         * enciphered by the hook's key, which the hook deciphers into its own buffer and opens through the original: the
         * art::DexFile handed back holds the hook's bytes. (The runtime's own opens through it: the libcore tests.)
         */
        enum { KEY = 0x5a };
        mg_lib *art_test = mg_ld_find_runtime_lib("libart.so") ? mg_ld_load("libt_art.so") : NULL;
        if (art_test && mg_ld_init(art_test)) {
            u8 sealed[0x70];
            const u8 *got = NULL, *plain;
            size_t i, size = 0;
            const void *art;
            memset(sealed, 0, sizeof(sealed));
            memcpy(sealed, "dex\n035", 8);
            sealed[0x20] = (u8)sizeof(sealed);                                       /* file_size */
            for (i = 0; i < sizeof(sealed); i++) sealed[i] ^= KEY;
            CHECK_INT(FN(art_test, int (*)(void), "t_art_symbols")(), 0);
            CHECK_INT(FN(art_test, int (*)(int), "t_art_hook")(KEY), 0);
            art = FN(art_test, const void *(*)(const void *, size_t, const char *), "t_art_loader_open")(sealed, sizeof(sealed), "t_art_sealed");
            plain = FN(art_test, const u8 *(*)(void), "t_art_plain")();
            if (art) {
                memcpy(&got, (const u8 *)art + (MG_GUEST_LP64 ? 8 : 4), MG_GUEST_LP64 ? 8 : 4);
                memcpy(&size, (const u8 *)art + 2 * (MG_GUEST_LP64 ? 8 : 4), MG_GUEST_LP64 ? 8 : 4);
            }
            CHECK(art != NULL && plain != NULL && got == plain && size == sizeof(sealed) && plain[0] == 'd');
            CHECK_INT(FN(art_test, int (*)(void), "t_art_calls")(), 1);
            CHECK_INT(FN(art_test, int (*)(void), "t_art_deciphered")(), 1);
            CHECK(!strcmp(FN(art_test, const char *(*)(void), "t_art_location")(), "t_art_sealed"));
            CHECK_INT(FN(art_test, int (*)(void), "t_art_unhook")(), 0);
        } else {
            say("  (libart.so's entry points are not tried: no system libart.so, or no libt_art.so)");
        }
    }
    /* /proc/self/task and /proc/self/fd: the process's threads and descriptors. */
    CHECK_INT(FN(lib, int (*)(void), "t_proc_tasks")(), 0);
    /* bionic's call graph: open and its kin, fopen, close and fclose through the hooks on __openat and ___close. */
    CHECK_INT(FN(lib, int (*)(const char *), "t_libc_hooks_see_opens")("/scratch/t_libc_hooks"), 0);
    CHECK(mg_ld_libc_function("open") != NULL && mg_ld_lib_of(mg_ld_libc_function("open")) == libc &&
          mg_ld_libc_function("close") == mg_ld_system_function("close") && mg_ld_libc_function("___close") == NULL);
    {
        /* What an open and a close cost now: libc.so's open (its code, then __openat's stub) against the core's own; of
           /dev/null, which no host file is behind (a host file's open is the most of the time, under qemu 0.6 ms). */
        long (*oc)(void *, void *, const char *, long) = (long (*)(void *, void *, const char *, long))mg_ld_sym(lib, "t_libc_open_close");
        void *lib_open = mg_ld_system_function("open"), *lib_close = mg_ld_system_function("close");
        void *core_open = mg_bionic_find("open"), *core_close = mg_bionic_find("close");
        long n = 20000;
        u64 t0, t1, t2;
        int round;
        double best_lib = 1e30, best_core = 1e30;
        for (round = 0; oc && round < 3; round++) {
            t0 = mg_time_monotonic_ns();
            CHECK_INT(MG_GFN(long (*)(void *, void *, const char *, long), oc)(lib_open, lib_close, "/dev/null", n), n);
            t1 = mg_time_monotonic_ns();
            CHECK_INT(MG_GFN(long (*)(void *, void *, const char *, long), oc)(core_open, core_close, "/dev/null", n), n);
            t2 = mg_time_monotonic_ns();
            if ((double)(t1 - t0) / n < best_lib) best_lib = (double)(t1 - t0) / n;
            if ((double)(t2 - t1) / n < best_core) best_core = (double)(t2 - t1) / n;
        }
        say("  open and close of /dev/null from guest code: %.0f ns the pair through libc.so's open and close (__openat, "
            "___close), %.0f ns to the core's own (the best of 3 rounds of %ld)", best_lib, best_core, n);
    }
}

#if MG_ARCH_X86_64 || MG_ARCH_X86
/*
 * Code a library unpacks as it runs (x86/mg_patch_x86.c; libt_sealed.so, guest/t_sealed.c), as Clash of Clans' protection
 * does its game's: its two enciphered pages left as the file has them when it is loaded -- no site read out of their
 * noise, the decoys there whole -- and walked once the library has deciphered them in place and made them executable
 * again, so that the stack guard, the thread pointer and getpid by number come out as Android gives them. And a read of
 * the stack guard written into anonymous memory, which no walk sees: done at the fault it gives on Windows x64
 * (mg_patch_tp_fault); on Linux %fs is glibc's and under WOW64 x86's %gs has a base of its own, and it reads either without
 * a fault, so that part runs on Windows x64 alone.
 */
static void test_unpacked_code(const char *libdir)
{
    char *path = mg_sprintf("%s/libt_sealed.so", libdir);
    mg_stat stat;
    mg_lib *lib;
    mg_ld_stats st, was;
    void **tp;
    long out[3] = { 0, 0, 0 };
    say("guest library: libt_sealed.so's code, enciphered in its file and unpacked as it runs");
    if (!mg_path_stat(path, &stat, NULL)) {
        say("  (no libt_sealed.so in %s: tools/build-guest.sh makes it)", libdir);
        free(path);
        return;
    }
    free(path);
    lib = mg_ld_load("libt_sealed.so");
    CHECK(lib != NULL);
    if (!lib) return;
    CHECK(mg_ld_init(lib));
    mg_ld_get_stats(lib, &st);
    CHECK_INT(st.packed_pages, 2);
    CHECK_INT(st.unpacked_pages, 0);
    CHECK_INT(st.svc_sites, 0);
    CHECK_INT(st.tp_reads_failed, 0);
    CHECK_INT(FN(lib, int (*)(void), "t_sealed_intact")(), 0);
    was = st;
    CHECK_INT(FN(lib, int (*)(void), "t_sealed_open")(), 0);
    mg_ld_get_stats(lib, &st);
    CHECK_INT(st.unpacked_pages, 2);
    CHECK_INT(st.tp_reads - was.tp_reads, 2);
    CHECK_INT(st.tp_late, 0);
#if MG_ARCH_X86_64
    CHECK_INT(st.svc_sites - was.svc_sites, 1);
#endif
    tp = (void **)mg_guest_tp_get();
    CHECK(FN(lib, long (*)(void), "t_sealed_guard")() == (long)tp[5]);
    CHECK(FN(lib, void *(*)(void), "t_sealed_self")() == (void *)tp);
    CHECK_INT(FN(lib, int (*)(void), "t_sealed_pid")(), FN(lib, int (*)(void), "t_sealed_libc_pid")());
#if MG_HOST_WINDOWS && MG_ARCH_X86_64
    CHECK_INT(FN(lib, int (*)(long *), "t_sealed_written")(out), 0);
    CHECK(out[0] == (long)tp[5] && out[1] == (long)tp[5]);
#else
    (void)out;
    say("  (the stack guard's read written into anonymous memory is Windows x64's alone: it reads glibc's %%fs on Linux, and"
        " WOW64's %%gs on x86, without a fault)");
#endif
}
#endif

/*
 * Weak imports bound where bionic's linker binds them, and 0 elsewhere (guest/t_weak.c). Discord Phoenix's
 * liblibdiscord_wasm_host.so imports folly's sdallocx weakly and calls it for a sized free when it is there; React
 * Native's libreactnative.so, which it does not need, exports a variable of that name in its .bss. Where that library had
 * loaded first, the import was bound to the variable, and the first sized free executed it (0.1.0.758, a Surface 2). An
 * import that is not weak is still found in any library of its kind, where Android would have refused the library.
 */
static void test_weak_imports(void)
{
    void *(*dl_open)(const char *, int) = (void *(*)(const char *, int))mg_bionic_find("dlopen");
    mg_lib *def, *glob, *root, *use;
    say("guest library: weak imports bound in the global group and the root's closure, and 0 elsewhere");
    def = mg_ld_load("libt_weakdef.so");
    CHECK(def != NULL && mg_ld_init(def));
    CHECK(dl_open != NULL);
    glob = dl_open ? (mg_lib *)dl_open("libt_weakglob.so", sizeof(mg_addr) == 8 ? 0x100 : 2) : NULL;
    CHECK(glob != NULL && glob == mg_ld_find_lib("libt_weakglob.so"));
    root = mg_ld_load("libt_weakroot.so");
    CHECK(root != NULL && mg_ld_init(root));
    use = mg_ld_find_lib("libt_weakuse.so");
    CHECK(use != NULL && mg_ld_find_lib("libt_weaksib.so") != NULL);
    if (!def || !glob || !use) return;
    /* folly's variable left alone: the import 0, and the sized free a free. */
    CHECK(SYM(def, "sdallocx") != NULL);
    CHECK(FN(use, void *(*)(void), "t_weakuse_sdallocx")() == NULL);
    if (FN(use, void *(*)(void), "t_weakuse_sdallocx")() == NULL)
        CHECK_INT(FN(use, int (*)(void *, size_t), "t_weakuse_sized_free")(((void *(*)(size_t))mg_bionic_find("malloc"))(1032), 1032), 0);
    /* A function of a library outside its groups: 0 too. */
    CHECK_INT(FN(use, int (*)(void), "t_weakuse_target")(), -1);
    /* The global group's, and a sibling's in the root's closure: bound. */
    CHECK_INT(FN(use, int (*)(void), "t_weakuse_global")(), 42);
    CHECK_INT(FN(use, int (*)(void), "t_weakuse_sibling")(), 9);
    /* Not weak: any library of its kind, as before. */
    CHECK_INT(FN(use, int (*)(void), "t_weakuse_strong")(), 77);
}

/*
 * The system's libraries an app opens by name: those that are here open; those of whose functions none is here are not
 * found, as on a phone without them -- the Neural Networks API and Vulkan, and the binder's NDK, which Chromium on an
 * Android of API 29 or later takes to be there once it opens and calls through unlooked-at (Chrome 138's renderer called a
 * null pointer, report #133).
 */
static void test_dlopen_system_libs(void)
{
    void *(*dl_open)(const char *, int) = (void *(*)(const char *, int))mg_bionic_find("dlopen");
    const char *(*dl_error)(void) = (const char *(*)(void))mg_bionic_find("dlerror");
    static const char *const absent[] = { "libbinder_ndk.so", "libneuralnetworks.so", "libvulkan.so" };
    size_t i;
    say("dlopen: the system's libraries by name, those with nothing here not found");
    CHECK(dl_open != NULL && dl_error != NULL);
    if (!dl_open || !dl_error) return;
    CHECK(dl_open("libandroid.so", 0) != NULL && dl_open("liblog.so", 0) != NULL);
    for (i = 0; i < MG_COUNT(absent); i++) {
        const char *e;
        CHECK(dl_open(absent[i], 0) == NULL);
        e = dl_error();
        CHECK(e != NULL && strstr(e, absent[i]) != NULL && strstr(e, "not found") != NULL);
    }
}

#if !MG_ARCH_ARM32
/*
 * C++ exceptions thrown in one library and caught in another through libc.so's unwinder (bionic/mg_unwind.c): libt_cxx.so
 * has the C++ runtime and no unwinder, libt_cxx_user.so catches, with a destructor in each frame between whose cleanup
 * ends in _Unwind_Resume -- Microsoft Word's start ended there, the call coming back from a stub (issue #47) -- rethrows
 * from a catch, and walks its stack with _Unwind_Backtrace. Left out with a line where the NDK did not build them.
 */
static void test_cxx_exceptions(const char *libdir)
{
    char *path = mg_sprintf("%s/libt_cxx_user.so", libdir);
    mg_stat stat;
    mg_lib *lib;
    void *pcs[8];
    int n;
    bool there = mg_path_stat(path, &stat, NULL);
    free(path);
    if (!there) {
        say("(C++ exceptions are not tried: libt_cxx_user.so is not there -- tools/build-guest.sh makes it with the NDK)");
        return;
    }
    say("guest library: a C++ exception from one library caught in another, through libc's _Unwind_Resume");
    lib = mg_ld_load("libt_cxx_user.so");
    CHECK(lib != NULL && mg_ld_init(lib));
    if (!lib) return;
    CHECK(mg_bionic_find("_Unwind_Resume") != NULL && mg_bionic_find("_Unwind_RaiseException") != NULL);
    CHECK_INT(FN(lib, int (*)(int), "t_cxx_catch")(0), 1100);
    CHECK_INT(FN(lib, int (*)(int), "t_cxx_catch")(7), 711);
    CHECK_INT(FN(lib, int (*)(int), "t_cxx_catch")(-1), -811);
    CHECK_INT(FN(lib, int (*)(int), "t_cxx_rethrow")(3), 31001);
    /* Many in a row: nothing left behind on the stack or in the runtime's exception state. */
    for (n = 0; n < 200; n++) CHECK_INT(FN(lib, int (*)(int), "t_cxx_catch")(n % 5 + 1), (n % 5 + 1) * 100 + 11);
    say("guest library: _Unwind_Backtrace over its frames");
    memset(pcs, 0, sizeof(pcs));
    n = FN(lib, int (*)(void **, int), "t_cxx_backtrace")(pcs, 8);
    say("  %d frames: %p %p %p", n, pcs[0], pcs[1], pcs[2]);
    CHECK(n >= 2 && n <= 8);
    CHECK(mg_ld_lib_of(pcs[0]) == lib && mg_ld_lib_of(pcs[1]) == lib);
    CHECK((u8 *)pcs[1] > (u8 *)SYM(lib, "t_cxx_backtrace") && (u8 *)pcs[1] < (u8 *)SYM(lib, "t_cxx_backtrace") + 64);
}
#endif

#if MG_ARCH_ARM32
/*
 * The crash report of a thread at a small pc (mg_core.c), each under a guard as the runtime calls a service's natives:
 * a call through a pointer a little past null (t_call_small) is said to be one, lr a return address after it; a return
 * through a frame whose saved lr was written over (t_return_smashed, lr in the library's data, as DANA's libjabe.so's was
 * when it ended itself: DexGuard's answer to a sum of its code that differs; t_return_smashed_sp, lr on the stack) is not:
 * the report says lr is no return address, and how much of the library's code the loader changed. It said a call through a
 * null pointer for libjabe.so (0.1.0.678).
 */
static char g_small_pc_report[1100];
static mg_log_sink g_small_pc_before;
static void *g_small_pc_before_user;

static void small_pc_sink(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "fault: ") && strstr(line, "at pc 00000014")) mg_strlcpy(g_small_pc_report, line, sizeof(g_small_pc_report));
    if (g_small_pc_before) g_small_pc_before(level, line, g_small_pc_before_user);
}

static void test_small_pc_report(mg_lib *lib, const char *what)
{
    static const char *const names[] = { "t_call_small", "t_return_smashed", "t_return_smashed_sp" };
    char changed[96];
    int i;
    say("the crash report of a thread at a small pc, %s: a call through a pointer near null; a return through a saved lr written over", what);
    if (!mg_guest_tp_get()) {
        say("  (this thread has never run Android code: no guard can be had for the faults)");
        CHECK(mg_guest_tp_get() != NULL);
        return;
    }
    snprintf(changed, sizeof(changed), "the loader changed %s's code in ", mg_ld_lib_name(lib));
    mg_log_get_sink(&g_small_pc_before, &g_small_pc_before_user);
    mg_log_set_sink(small_pc_sink, NULL);
    for (i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
        void *fn = SYM(lib, names[i]);
        bool faulted = false;
        g_small_pc_report[0] = 0;
        CHECK(fn != NULL);
        if (!fn) continue;
        (void)mg_jni_call_native_guarded(fn, NULL, "()I", NULL, &faulted);
        CHECK(faulted);
        CHECK(strstr(g_small_pc_report, "executing at pc 00000014") != NULL);
        if (i == 0) {
            CHECK(strstr(g_small_pc_report, "a call through a null pointer") != NULL);
            CHECK(strstr(g_small_pc_report, "\n  called from ") != NULL && strstr(g_small_pc_report, "not a call") == NULL);
        } else {
            CHECK(strstr(g_small_pc_report, "a call through a null pointer") == NULL);
            CHECK(strstr(g_small_pc_report, "not a call: lr is no return address") != NULL);
        }
        /* lr in the library's data: named, and what the loader changed of the library's code said. */
        if (i == 1) CHECK(strstr(g_small_pc_report, "\n  lr: ") != NULL && strstr(g_small_pc_report, changed) != NULL);
    }
    mg_log_set_sink(g_small_pc_before, g_small_pc_before_user);
}

/*
 * The crash report of an instruction the processor refuses (mg_core.c, refused_code), under a guard as above: it says the
 * state the code is in and the code's bytes around the instruction, the instruction's own after a bar.
 */
static char g_refused_report[1500];

static void refused_sink(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "fault: illegal instruction")) mg_strlcpy(g_refused_report, line, sizeof(g_refused_report));
    if (g_small_pc_before) g_small_pc_before(level, line, g_small_pc_before_user);
}

static void test_refused_report(mg_lib *lib, bool thumb)
{
    void *fn = SYM(lib, "t_refused");
    bool faulted = false;
    say("the crash report of an instruction the processor refuses, %s: the code's bytes around it", thumb ? "Thumb-2" : "ARM mode");
    CHECK(fn != NULL);
    if (!fn || !mg_guest_tp_get()) {
        CHECK(mg_guest_tp_get() != NULL);
        return;
    }
    mg_log_get_sink(&g_small_pc_before, &g_small_pc_before_user);
    mg_log_set_sink(refused_sink, NULL);
    g_refused_report[0] = 0;
    (void)mg_jni_call_native_guarded(fn, NULL, "()I", NULL, &faulted);
    mg_log_set_sink(g_small_pc_before, g_small_pc_before_user);
    CHECK(faulted);
    CHECK(strstr(g_refused_report, thumb ? "\n  the code there (Thumb), the refused instruction after the bar:"
                                         : "\n  the code there (ARM), the refused instruction after the bar:") != NULL);
    CHECK(strstr(g_refused_report, thumb ? " | 42 de " : " | f4 23 f1 e7 ") != NULL);
    if (!strstr(g_refused_report, " | ")) say("  %s", g_refused_report[0] ? g_refused_report : "(no report)");
}

/*
 * SWP and SWPB in a library's ARM code (guest/t_basic.c), which an ARMv8 processor refuses and the fault handler then does
 * (mg_core.c, arm/mg_kuser.h): a word and a byte are exchanged, what was there given, the byte's neighbours left; one whose
 * condition fails changes nothing. Where the processor runs them itself the same holds.
 */
static void test_swp(mg_lib *lib)
{
    static volatile u32 word;
    static volatile u8 bytes[8];
    int i;
    say("SWP and SWPB in ARM code");
    word = 0x11223344u;
    for (i = 0; i < 8; i++) bytes[i] = (u8)(i + 1);
    CHECK(FN(lib, u32 (*)(volatile u32 *, u32), "t_swp_word")(&word, 5) == 0x11223344u && word == 5);
    CHECK(FN(lib, u32 (*)(volatile u32 *, u32), "t_swp_word")(&word, 0xfffffff0u) == 5 && word == 0xfffffff0u);
    CHECK(FN(lib, u32 (*)(volatile u8 *, u32), "t_swp_byte")(&bytes[2], 0x1ffu) == 3 && bytes[2] == 0xff);
    CHECK(FN(lib, u32 (*)(volatile u8 *, u32), "t_swp_byte")(&bytes[7], 0x80u) == 8 && bytes[7] == 0x80);
    CHECK(bytes[0] == 1 && bytes[1] == 2 && bytes[3] == 4 && bytes[4] == 5 && bytes[5] == 6 && bytes[6] == 7);
    CHECK(FN(lib, u32 (*)(volatile u32 *, u32), "t_swp_never")(&word, 9) == 77 && word == 0xfffffff0u);
}
#endif

#if MG_ARCH_ARM32
static void test_droidguard_syscall(const mg_lib *basic)
{
    mg_lib *lib;
    mg_ld_stats stats;
    mg_addr svc, target;
    bool watched = mg_breakpoints_available() && mg_breakpoints_stop();
    int before = mg_breakpoint_count();

    say("guest library: DroidGuard's syscall with its original instruction where the host can watch it");
    CHECK(!mg_patch_lib_pristine(basic));
    {
        /* NetEase's NIS, by its file's name or its soname (issue #35). */
        mg_lib nis;
        memset(&nis, 0, sizeof(nis));
        nis.name = (char *)"libnesec.so";
        CHECK(mg_patch_lib_pristine(&nis));
        nis.name = (char *)"libnesec2.so";
        nis.soname = (char *)"libsecexe.so";
        CHECK(mg_patch_lib_pristine(&nis));
    }
    lib = mg_ld_load("libt_pristine.so");
    CHECK(lib != NULL);
    if (!lib) return;
    CHECK(mg_patch_lib_pristine(lib));
    CHECK(mg_ld_init(lib));
    svc = (mg_addr)SYM(lib, "t_pristine_pid");
    CHECK(svc != 0 && (svc & 3) == 0);
    if (!svc || (svc & 3) != 0) return;
    svc += 8;                              /* push {r7,lr}; mov r7,#20; svc #0 */
    CHECK_INT(mg_rd32((const void *)svc), watched ? 0xEF000000u : 0xE7F00AF6u);
    /* (Two system calls: t_pristine_pid's and t_pristine_syscall's, as many as the slots that stop a thread leave room for;
       its thread-pointer read is answered at its use.) */
    CHECK(mg_breakpoint_count() >= before + (watched ? 1 : 0) && mg_breakpoint_count() <= before + (watched ? 2 : 0));
    CHECK(mg_patch_svc_target(svc, &target) && target == svc + 4);
    mg_ld_get_stats(lib, &stats);
    /* (Its PLT the linker's on a host with breakpoints, whether or not they stop a thread there: no breakpoint is for it.) */
    CHECK_INT(stats.plt_entries, mg_breakpoints_available() ? 0 : 3);
    CHECK_INT(FN(lib, int (*)(void), "t_pristine_pid")(), 4242);
    CHECK_INT(FN(lib, int (*)(void), "t_pristine_libc_pid")(), 4242);
    /*
     * exit_group from DroidGuard's VM, which runs under the guard its native methods are called with: by its syscall()
     * stub (the svc a patched one's trap here, stopped at its hardware breakpoint on a phone), by libc's syscall() and by
     * _exit. On Android each ends DroidGuard's process (com.google.android.gms.unstable) and nothing else: here each ends
     * that call -- the thread back at its setjmp, the call said to have been ended so, with its status -- and the app goes
     * on. Before, each ended the app (and on the Lumia 930, where the svc went to Windows, the call came back into the
     * data after it).
     */
    mg_jni_init();
    {
        static const char *const fns[] = { "t_pristine_exit_group", "t_pristine_syscall_exit", "t_pristine_libc_exit" };
        int i;
        for (i = 0; i < 3; i++) {
            mg_jvalue arg;
            bool faulted = false;
            int status = -1;
            void *fn = SYM(lib, fns[i]);
            CHECK(fn != NULL);
            if (!fn) continue;
            arg.j = 0;
            arg.i = 40 + i;
            mg_jni_call_native_guarded(fn, NULL, "(I)V", &arg, &faulted);
            CHECK(faulted);
            CHECK(mg_jni_guard_exited(&status));
            CHECK_INT(status, 40 + i);
            CHECK(!mg_jni_guard_exited(NULL));
        }
    }
    CHECK_INT(FN(lib, int (*)(void), "t_pristine_pid")(), 4242);
}

/*
 * A library left as the file has it (arm/mg_patch.c): which of its sites take hardware breakpoints, and which
 * thread-pointer reads are answered where their value is first used. The sites of a piece of code made here, in the order
 * the loader gives them breakpoints: the system calls, then the reads whose value goes elsewhere, then those answered at
 * their use, which take none. TikTok Lite 47.8.2's libmetasec_ov.so had seven sites, the phones six breakpoints: its
 * syscall() stub's svc was patched, and the library ended the process over its sum of that stub.
 */
static void test_pristine_sites(void)
{
    static const u16 thumb[] = {
        0xEE1D, 0x0F70, 0x69C0, 0x4770,            /* 0x00 mrc r0; ldr r0, [r0, #28]; bx lr          at its use, 0x04 */
        0xEE1D, 0x1F70, 0x6880, 0x69C9, 0x4770,    /* 0x08 mrc r1; ldr r0, [r0, #8]; ldr r1, [r1, #28]  at its use, 0x0e */
        0xEE1D, 0x0F70, 0x4770,                    /* 0x12 mrc r0; bx lr                              returned: a breakpoint */
        0xEE1D, 0x2F70, 0xF8D2, 0x3010, 0x4770,    /* 0x18 mrc r2; ldr.w r3, [r2, #16]                at its use, 0x1c */
        0xEE1D, 0x0F70, 0x9000, 0x6800, 0x4770,    /* 0x22 mrc r0; str r0, [sp]; ...                  stored: a breakpoint */
        0x2714, 0xDF00, 0x4770,                    /* 0x2c movs r7, #20; svc 0 at 0x2e */
        0xBF08, 0xEE1D, 0x0F70, 0x6800, 0x4770,    /* 0x32 it eq; mrc r0 at 0x34; ldr r0, [r0]         in an IT block: a breakpoint */
    };
    static const u32 arm[] = {
        0xEE1D3F70u, 0xE5933004u,                  /* 0x3c mrc r3; ldr r3, [r3, #4]                   at its use, 0x40 */
        0xEE1D0F70u, 0xE12FFF1Eu,                  /* 0x44 mrc r0; bx lr                              a breakpoint */
        0xE3A07014u, 0xEF000000u,                  /* 0x4c mov r7, #20; svc 0 at 0x50 */
        0xEE1D0F70u, 0xE5B01004u, 0xE12FFF1Eu,     /* 0x54 mrc r0; ldr r1, [r0, #4]!                  written back: a breakpoint */
    };
    static const struct {
        u32 at;
        bool thumb, svc, at_use;
        int reg;
        u32 use;
        i32 offset;
    } want[] = {
        { 0x2e, true, true, false, -1, 0, 0 },     { 0x50, false, true, false, -1, 0, 0 },
        { 0x12, true, false, false, 0, 0, 0 },     { 0x22, true, false, false, 0, 0, 0 },
        { 0x34, true, false, false, 0, 0, 0 },     { 0x44, false, false, false, 0, 0, 0 },
        { 0x54, false, false, false, 0, 0, 0 },    { 0x00, true, false, true, 0, 0x04, 28 },
        { 0x08, true, false, true, 1, 0x0e, 28 },  { 0x18, true, false, true, 2, 0x1c, 16 },
        { 0x3c, false, false, true, 3, 0x40, 4 },
    };
    u32 code[(sizeof(thumb) + sizeof(arm)) / 4 + 1];
    mg_pristine_site sites[16];
    mg_lib anywhere;
    u32 n, k;
    say("guest library: a library left as the file has it, its sites in the order they take hardware breakpoints");
    CHECK_INT(sizeof(thumb), 0x3c);
    memset(code, 0, sizeof(code));
    memcpy(code, thumb, sizeof(thumb));
    memcpy((u8 *)code + sizeof(thumb), arm, sizeof(arm));
    memset(&anywhere, 0, sizeof(anywhere));     /* no code sections known: all of it is code */
    n = mg_patch_pristine_sites(&anywhere, (const u8 *)code, sizeof(thumb) + sizeof(arm), sites, MG_COUNT(sites));
    CHECK_INT(n, MG_COUNT(want));
    for (k = 0; k < n && k < MG_COUNT(want); k++) {
        const mg_pristine_site *s = &sites[k];
        bool same = s->at == want[k].at && s->thumb == want[k].thumb && s->svc == want[k].svc && s->at_use == want[k].at_use &&
                    (s->svc || s->reg == want[k].reg) && (!s->at_use || (s->use == want[k].use && s->offset == want[k].offset));
        if (!same)
            say("  site %u: at 0x%x %s %s reg %d, at its use %d (0x%x, %d); expected at 0x%x", (unsigned)k, (unsigned)s->at,
                s->thumb ? "Thumb" : "ARM", s->svc ? "svc" : "read", (int)s->reg, (int)s->at_use, (unsigned)s->use, (int)s->offset,
                (unsigned)want[k].at);
        CHECK(same);
    }
    /* A count alone, with no room given. */
    CHECK_INT(mg_patch_pristine_sites(&anywhere, (const u8 *)code, sizeof(thumb) + sizeof(arm), NULL, 0), MG_COUNT(want));
}

/*
 * A thread-pointer read answered at its use, end to end: the load through a processor's number faults, the fault handler
 * (mg_core.c) puts the guest's thread pointer in the register and the thread makes the load again, in ARM and in Thumb
 * code; any other fault at such a load is not that. And the library's own read, t_pristine_tp_self: left as the file has
 * it where the host has breakpoints (and none taken for it), patched elsewhere, the thread pointer either way.
 */
static void test_pristine_tp_use(void)
{
    mg_lib *lib = mg_ld_load("libt_pristine.so");
    mg_svc_site *was;
    mg_addr arm, thumb, resume = 0, regs[16];
    void *tp = mg_guest_tp_get();
    bool watched = mg_breakpoints_available();
    say("guest library: a thread-pointer read left as the file has it, answered where its value is first used");
    CHECK(lib != NULL && tp != NULL);
    if (!lib || !tp) return;
    arm = (mg_addr)SYM(lib, "t_pristine_tp_use");
    thumb = (mg_addr)SYM(lib, "t_pristine_tp_use_thumb");
    CHECK(arm && !(arm & 3) && (thumb & 1));
    if (!arm || (arm & 3) || !(thumb & 1)) return;
    {
        mg_addr self = (mg_addr)SYM(lib, "t_pristine_tp_self");
        CHECK(self != 0);
        if (self) {
            if (watched) CHECK_INT(mg_rd32((const void *)self), 0xEE1D0F70u);
            CHECK(FN(lib, void *(*)(void), "t_pristine_tp_self")() == tp);
        }
    }
    was = lib->svc_sites;
    /* (The site's own address is the function's: only its use matters to the fault.) */
    mg_patch_record_tp_at_use(lib, (u8 *)arm, false, 0, arm + 4, 0);
    mg_patch_record_tp_at_use(lib, (u8 *)(thumb & ~(mg_addr)1), true, 0, (thumb & ~(mg_addr)1) + 2 + 1, 0);
    CHECK(FN(lib, void *(*)(void), "t_pristine_tp_use")() == tp);
    CHECK(FN(lib, void *(*)(void), "t_pristine_tp_use_thumb")() == tp);
    memset(regs, 0, sizeof(regs));
    regs[0] = 2;
    CHECK(mg_patch_tp_use_fault(arm + 4, false, 2, regs, &resume) && regs[0] == (mg_addr)tp && resume == arm + 4);
    regs[0] = 2;
    CHECK(!mg_patch_tp_use_fault(arm + 4, true, 2, regs, &resume) && regs[0] == 2);           /* the other state */
    CHECK(!mg_patch_tp_use_fault(arm, false, 2, regs, &resume) && regs[0] == 2);              /* not the use */
    CHECK(!mg_patch_tp_use_fault(arm + 4, false, 0x5000, regs, &resume) && regs[0] == 2);     /* elsewhere */
    regs[0] = 0x20000;
    CHECK(!mg_patch_tp_use_fault(arm + 4, false, 0x20000, regs, &resume) && regs[0] == 0x20000);  /* an address */
    /* (The two records taken back: the list is the library's.) */
    while (lib->svc_sites != was) {
        mg_svc_site *s = lib->svc_sites;
        lib->svc_sites = s->next;
        free(s);
    }
}
#endif

/*
 * One library in two of the app's processes, as Chrome's browser and renderer each have their libchrome.so: two linker
 * scopes, each with its APK (megler.Processes gives an isolated process its own), and in each the library loaded by name
 * into a range of 32 MB the process reserved, as Chrome's linker loads it (android_dlopen_ext, ANDROID_DLEXT_RESERVED_ADDRESS),
 * and the range unmapped after it, as that linker unmaps what its library did not take. Each copy runs, with data of its
 * own (a counter of libt_basic.so's that libt_dep.so bumps; the app's own copy keeps its value), and of each range only
 * what its library takes stays the app's, to the megabyte (bionic/mg_libc_mem.c, "pieces"): the rest is the system's
 * again at once, there for another reservation. Then each process ends as megler.Processes ends one
 * (mg_bionic_end_process): its copies unloaded, what is left of its range unmapped, the libraries' own reservations given
 * back -- and the native libraries of the memory line are as they were before.
 */
/*
 * An unloaded library's place in the threads' blocks and its module number used again (ld/mg_tls.c): a library of 1816
 * bytes of thread-local data, as Chrome 158's libchrome.so, loaded and unloaded twenty times -- a process of its own each
 * time, as Chrome starts one for each of its utility services and ends it -- has a place every time, the same one, never
 * where a library still loaded has its own, and its variables are found there (__tls_get_addr). Nine such copies filled the
 * room before, and the renderer after them read its thread-local data at address 0 (HP Elite x3, 0.1.0.795).
 */
static void test_tls_places_again(void)
{
    mg_lib libs[20], keep;
    u32 i, placed = 0;
    memset(libs, 0, sizeof(libs));
    memset(&keep, 0, sizeof(keep));
    keep.has_tls = true;
    keep.tls_memsz = 1816;
    keep.tls_align = 8;
    CHECK(mg_tls_register(&keep));
    for (i = 0; i < MG_COUNT(libs); i++) {
        libs[i].has_tls = true;
        libs[i].tls_memsz = 1816;
        libs[i].tls_align = 8;
        if (!mg_tls_register(&libs[i])) break;
        placed++;
        CHECK(libs[i].tls_offset + 1816 <= keep.tls_offset || keep.tls_offset + 1816 <= libs[i].tls_offset);
        CHECK(libs[i].tls_module != keep.tls_module);
        CHECK(i == 0 || (libs[i].tls_offset == libs[0].tls_offset && libs[i].tls_module == libs[0].tls_module));
        CHECK((u8 *)mg_tls_get_addr(libs[i].tls_module, 4) == (u8 *)mg_tls_thread_pointer() + libs[i].tls_offset + 4);
        mg_tls_forget(&libs[i]);
    }
    say("  a library of 1816 bytes of thread-local data loaded and unloaded %u times: a place each time", placed);
    CHECK_INT((int)placed, (int)MG_COUNT(libs));
    mg_tls_forget(&keep);
}

/*
 * A library whose thread-local data has no place left in the static room (ld/mg_tls.c, "dynamic"): Facebook's
 * libpapayamerged.so, 5.5 KB after its merged libraries had taken most of the 16 KB, was given none and read its variables
 * at address 0 (0.1.0.850). Now it has a module number and a block of its own in each thread, made at the thread's first
 * __tls_get_addr from its initial data, the same block each time; a library loaded later with the same module number gets
 * a block of its own, not the one the unloaded library left.
 */
static void test_tls_dynamic(void)
{
    mg_lib late, later;
    u8 image[16], image2[16];
    u8 *tp = (u8 *)mg_tls_thread_pointer(), *at, *at2;
    u32 i;
    memset(&late, 0, sizeof(late));
    memset(&later, 0, sizeof(later));
    for (i = 0; i < sizeof(image); i++) {
        image[i] = (u8)(0xA0 + i);
        image2[i] = (u8)(0x50 + i);
    }
    late.has_tls = true;
    late.name = (char *)"libpapayamerged.so";
    late.tls_memsz = MG_TLS_STATIC_MAX + 5533;           /* (past the room whatever the loaded libraries hold) */
    late.tls_filesz = sizeof(image);
    late.tls_align = 8;
    late.tls_image = image;
    CHECK(mg_tls_register(&late) && late.tls_dynamic && late.tls_module);
    mg_tls_ready(&late);
    at = (u8 *)mg_tls_get_addr(late.tls_module, 0);
    CHECK(at != NULL && (at < tp || at >= tp + MG_TLS_STATIC_MAX + 256) && ((mg_addr)at & 7) == 0);
    CHECK(at && !memcmp(at, image, sizeof(image)) && at[sizeof(image)] == 0 && at[MG_TLS_STATIC_MAX + 5532] == 0);
    if (at) at[100] = 42;
    CHECK((u8 *)mg_tls_get_addr(late.tls_module, 100) == at + 100 && at && at[100] == 42);
    mg_tls_forget(&late);
    later = late;
    later.tls_image = image2;
    later.tls_ready = false;
    later.tls_dynamic = false;
    later.tls_module = 0;
    CHECK(mg_tls_register(&later) && later.tls_dynamic && later.tls_module == late.tls_module && later.tls_dynamic_id != late.tls_dynamic_id);
    mg_tls_ready(&later);
    at2 = (u8 *)mg_tls_get_addr(later.tls_module, 0);
    CHECK(at2 != NULL && !memcmp(at2, image2, sizeof(image2)) && at2[100] == 0);
    mg_tls_forget(&later);
    say("  a library of thread-local data past the static room: a block of its own in the thread");
}

static void test_process_copies(const char *libdir, const char *scratch, mg_lib *app_dep)
{
    typedef void *(*mmap_fn)(void *, size_t, int, int, int, goff);
    typedef int (*munmap_fn)(void *, size_t);
    enum { NONE = 0, PRIVATE = 0x02, ANONYMOUS = 0x20, MB = 1 << 20, RANGE = 32 * MB, SCOPES = 2 };
    static const char *const names[] = { "lib/" MG_GUEST_ABI "/libt_dep.so", "lib/" MG_GUEST_ABI "/libt_basic.so" };
    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
    char *apk = mg_sprintf("%s/processes.apk", scratch), *dep_path = mg_sprintf("%s/libt_dep.so", libdir);
    char *basic_path = mg_sprintf("%s/libt_basic.so", libdir);
    size_t dep_size = 0, basic_size = 0;
    u8 *dep_file = mg_file_read_all(dep_path, &dep_size), *basic_file = mg_file_read_all(basic_path, &basic_size);
    const u8 *data[2];
    u32 sizes[2];
    u8 *range[SCOPES] = { NULL, NULL };
    mg_lib *copy[SCOPES] = { NULL, NULL };
    int app_count, s, shm = -1;
    u64 images = mg_ld_image_bytes(), given = mg_mmap_pieces_given();
    u32 views = 0;
    void *view = NULL;
    say("guest library: one library in two of the app's processes, each loaded into a range of its own and the rest of it given back");
    CHECK(mmap_ && munmap_ && dep_file && basic_file);
    data[0] = dep_file;
    data[1] = basic_file;
    sizes[0] = (u32)dep_size;
    sizes[1] = (u32)basic_size;
    if (!mmap_ || !munmap_ || !dep_file || !basic_file || !stored_apk(apk, names, data, sizes, 2)) goto out;
    app_count = *FN(mg_ld_find_lib("libt_basic.so"), int *(*)(void), "t_counter_ptr")();
    for (s = 0; s < SCOPES; s++) {
        int scope = 50 + s, previous;
        char why[200];
        u64 kept = mg_mmap_kept_unmapped();
        u8 *q;
        CHECK(mg_ld_add_service_apk(apk, scope));
        previous = mg_ld_set_scope(scope);
        /* (Pieces as on a 32-bit host, whatever this one is.) */
        mg_mmap_set_pieces(1);
        range[s] = (u8 *)mmap_(NULL, RANGE, NONE, PRIVATE | ANONYMOUS, -1, 0);
        mg_mmap_set_pieces(-1);
        CHECK(range[s] && range[s] != (u8 *)(mg_addr)-1);
        if (!range[s] || range[s] == (u8 *)(mg_addr)-1) {
            range[s] = NULL;
            mg_ld_set_scope(previous);
            break;
        }
        copy[s] = mg_ld_load_placed("libt_dep.so", range[s], RANGE, false, false, why, sizeof(why));
        CHECK(copy[s] && copy[s] != app_dep && mg_ld_lib_scope(copy[s]) == scope && (u8 *)mg_ld_lib_base(copy[s]) == range[s]);
        CHECK(copy[s] && mg_ld_init(copy[s]));
        CHECK(munmap_(range[s], RANGE) == 0);
        mg_ld_set_scope(previous);
        if (!copy[s]) break;
        /* What the library takes, to the megabyte, is all that stays of the range: the rest can be reserved again. */
        {
            size_t held = MG_ALIGN_UP(mg_ld_lib_extent(copy[s]), (size_t)MB);
            CHECK(held < RANGE && mg_mmap_kept_unmapped() - kept < MB);
            q = (u8 *)mg_mem_reserve_at(range[s] + held, RANGE - held);
            CHECK(q == range[s] + held);
            if (q) mg_mem_release(q, RANGE - held);
            say("  process %d: its copy at %p, %u KB of the 32 MB range kept, the other %u KB given back", s + 1, (void *)range[s],
                (unsigned)(held >> 10), (unsigned)((RANGE - held) >> 10));
        }
        CHECK_INT(FN(copy[s], int (*)(int, int), "d_add_twice")(1, 2), 5);
    }
    if (copy[0] && copy[1]) {
        /* Each copy's data its own: libt_basic.so's counter, 5 as loaded, bumped twice in the first process and once in the second. */
        CHECK(FN(copy[0], void *(*)(void), "d_add_ptr")() != FN(copy[1], void *(*)(void), "d_add_ptr")());
        CHECK_INT(FN(copy[0], int (*)(void), "d_bump")(), 6);
        CHECK_INT(FN(copy[0], int (*)(void), "d_bump")(), 7);
        CHECK_INT(FN(copy[1], int (*)(void), "d_bump")(), 6);
        CHECK_INT(*FN(mg_ld_find_lib("libt_basic.so"), int *(*)(void), "t_counter_ptr")(), app_count);
        CHECK(mg_mmap_pieces_given() - given >= 2 * (RANGE - 2 * MB));
        /* A view of shared memory the first process's copy maps, which its end takes back (mg_mem_unmap_made_by): views
           were nobody's, and each of Chrome's ended utility processes left its own behind. */
        shm = mg_fd_shm_create("process-view", 65536);
        CHECK(shm >= 0);
        views = mg_views_kb();
        view = shm >= 0 ? FN(copy[0], void *(*)(int, int), "d_map_shared")(shm, 65536) : NULL;
        CHECK(view && view != (void *)(mg_addr)-1 && mg_views_kb() >= views + 64);
        if (view == (void *)(mg_addr)-1) view = NULL;
    }
    /* Each process ends: its copies out of the linker, what is left of its range unmapped, their reservations given back. */
    for (s = 0; s < SCOPES; s++) {
        mg_lib *libs[8];
        int n = mg_ld_unload_scope(50 + s, libs, 8);
        if (s == 0 && view) {
            CHECK(mg_mem_unmap_made_by(libs, n) >= 65536);
            CHECK_INT((int)mg_views_kb(), (int)views);
        }
        if (!range[s]) continue;
        CHECK_INT(n, 2);
        CHECK(munmap_(range[s], RANGE) == 0);
        mg_ld_release_unloaded(libs, n);
    }
    /* (Both gone before either range is tried: the second process's may have been reserved where the first gave back.) */
    for (s = 0; s < SCOPES; s++) {
        u8 *q = range[s] ? (u8 *)mg_mem_reserve_at(range[s], RANGE) : NULL;
        CHECK(!range[s] || q == range[s]);
        if (q) mg_mem_release(q, RANGE);
    }
    CHECK(mg_ld_image_bytes() == images);
    if (shm >= 0) ((int (*)(int))mg_bionic_find("close"))(shm);
out:
    mg_path_remove(apk, NULL);
    free(dep_file);
    free(basic_file);
    free(apk);
    free(dep_path);
    free(basic_path);
}

/* What libt_text.so's tx_walk(x) comes to (guest/t_text.c): 96 functions numbered 0..7, 10..17, ... 110..117, each the next's times 3 plus its number. */
static int text_walk_expected(int x)
{
    unsigned r = (unsigned)(x + 95);
    int k;
    for (k = 94; k >= 0; k--) r = r * 3u + (unsigned)((k / 8) * 10 + k % 8);
    return (int)r;
}

static unsigned text_table_expected(void)
{
    unsigned s = 0, i;
    for (i = 0; i < 32768; i++) s += (i + 7u) * (i & 7u);
    return s;
}

/* libt_text.so's functions in one copy, each what it must come to; how many came to something else. */
static int text_calls(mg_lib *lib)
{
    int bad = 0;
    if (FN(lib, int (*)(int), "tx_walk")(5) != text_walk_expected(5)) bad++;
    if (FN(lib, unsigned (*)(void), "tx_table_sum")() != text_table_expected()) bad++;
    if (FN(lib, void *(*)(void), "tx_tp")() != (void *)mg_tls_thread_pointer()) bad++;
    if (FN(lib, void *(*)(void), "tx_tp_straddle")() != (void *)mg_tls_thread_pointer()) bad++;
    if (FN(lib, int (*)(void), "tx_svc")() != 0) bad++;
#if MG_ARCH_ARM64
    if (FN(lib, unsigned long (*)(void), "tx_ctr")() != MG_ARM64_CTR_EL0) bad++;
#endif
    if (FN(lib, int (*)(const char *), "tx_strlen")("hello") != 6) bad++;
    return bad;
}

/* A thread of test_shared_text's that waits for the others and then runs a copy's code at once with them: its first touches. */
typedef struct text_racer {
    mg_lib *lib;
    volatile i32 *ready, *go;
    int k, bad;
} text_racer;

static MG_HOSTCB void text_race(void *arg)
{
    text_racer *r = (text_racer *)arg;
    int i;
    mg_atomic_add(r->ready, 1);
    while (!mg_atomic_add(r->go, 0)) { }
    for (i = 0; i < 3; i++) {
        if (FN(r->lib, int (*)(int), "tx_walk")(r->k + i) != text_walk_expected(r->k + i)) r->bad++;
        if (FN(r->lib, unsigned (*)(void), "tx_table_sum")() != text_table_expected()) r->bad++;
    }
}

/*
 * A library's code shared between its copies in two scopes (ld/mg_ld_text.c): the first copy makes a text of its code and
 * read-only data, filled as touched where the host allows it (not x86_64 Windows: the red zone); the second, loaded before
 * the first has run, maps the text's views, its own committed memory only what is not in them, and runs first (calls
 * across 96 pages, 128 KB of read-only data, its thread-pointer reads, system call, CTR_EL0 read and PLT patched as the
 * first copy's), filling the pages at its own addresses; the first runs on what it filled; each copy's end gives back its
 * views, and the text goes with the last. Then a third copy, of a text of its own again, run by eight threads at once from
 * its first touch.
 */
static void test_shared_text(const char *libdir, const char *scratch)
{
    static const char *const names[] = { "lib/" MG_GUEST_ABI "/libt_text.so" };
    char *apk = mg_sprintf("%s/text.apk", scratch), *path = mg_sprintf("%s/libt_text.so", libdir);
    size_t size = 0;
    u8 *file = mg_file_read_all(path, &size);
    const u8 *data[1];
    u32 sizes[1];
    mg_lib *a = NULL, *b = NULL, *libs[8];
    mg_ld_text_info ia, ib;
    u32 views0 = mg_views_kb(), views1;
    u64 images0 = mg_ld_image_bytes(), images1, bytes = 0, filled = 0, shared = 0, bytes0 = 0, filled0 = 0, shared0 = 0, loaded;
    int previous, n;
    const bool demand = !(MG_ARCH_X86_64 && MG_HOST_WINDOWS);
    /* The commit charge as Windows counts it, where the host says it: private, and of the sections the process made. */
    u64 commit[3][2] = { { 0, 0 }, { 0, 0 }, { 0, 0 } };
    bool charged = mg_mem_commit_charge(&commit[0][0], &commit[0][1]);
    mg_ld_text_totals(&bytes0, &filled0, &shared0);
    say("guest library: libt_text.so's code shared by its copies in two scopes");
    if (!mg_section_code_views()) {
        /* (iOS: a view of vm_map's copy is the section as it was when made, and a text is filled after its views are.) */
        say("  (not here: the host has no copy-on-write views of a section that show what is written to it later)");
        goto out;
    }
    if (!file) {
        say("  (no libt_text.so in %s: tools/build-guest.sh makes it)", libdir);
        goto out;
    }
    if (!mg_section_code_views()) {
        /* (ashmem's, on an Android phone's kernel without memfd: its views are copies, and each copy keeps its code.) */
        say("  (left out: a section's views do not run code here, or do not show what is filled in later -- mg_section_code_views)");
        goto out;
    }
    data[0] = file;
    sizes[0] = (u32)size;
    CHECK(stored_apk(apk, names, data, sizes, 1));
    CHECK(mg_ld_add_service_apk(apk, 60) && mg_ld_add_service_apk(apk, 61));
    previous = mg_ld_set_scope(60);
    a = mg_ld_load("libt_text.so");
    mg_ld_set_scope(previous);
    CHECK(a && mg_ld_init(a));
    if (!a) goto out;
    CHECK(mg_ld_text_info_of(a, &ia) && !ia.shared && ia.users == 1 && ia.first_scope == 60 && ia.demand == demand);
    /* Loaded and its constructors run: of its pages only what relocation and the symbol tables touched is filled. */
    loaded = ia.filled;
    CHECK(!demand || loaded < ia.bytes / 4);
    views1 = mg_views_kb();
    images1 = mg_ld_image_bytes();
    if (charged) mg_mem_commit_charge(&commit[1][0], &commit[1][1]);
    /* The second copy loaded at once, before the first has run: most of the text not filled yet. */
    previous = mg_ld_set_scope(61);
    b = mg_ld_load("libt_text.so");
    mg_ld_set_scope(previous);
    CHECK(b && b != a && mg_ld_init(b));
    if (!b) goto unload;
    CHECK(mg_ld_text_info_of(b, &ib) && ib.shared && ib.users == 2 && ib.bytes == ia.bytes);
    if (charged) {
        /*
         * What each copy costs of the commit Windows counts: the first its private memory and its text's section (charged
         * whole to the process that makes it); the second its private memory alone, its views read-execute (a copy-on-write
         * view is charged its whole size as it is mapped).
         */
        mg_mem_commit_charge(&commit[2][0], &commit[2][1]);
        say("  commit charged: the first copy %d KB private and %d KB of sections, the second %d KB private and %d KB of sections",
            (int)((i64)(commit[1][0] - commit[0][0]) / 1024), (int)((i64)(commit[1][1] - commit[0][1]) / 1024),
            (int)((i64)(commit[2][0] - commit[1][0]) / 1024), (int)((i64)(commit[2][1] - commit[1][1]) / 1024));
        CHECK((i64)(commit[2][0] - commit[1][0]) < (i64)(ib.bytes / 4));
        CHECK(commit[1][1] == (u64)-1 || (i64)(commit[2][1] - commit[1][1]) < (i64)(ib.bytes / 4));
    }
    /* The second copy's code is views of the first's text: as much address space as views, none of it its own memory. */
    say("  the text %u KB, the second copy's own %u KB of it; views %u KB more, the copy's private memory %u KB", (unsigned)(ib.bytes >> 10),
        (unsigned)(ib.own >> 10), (unsigned)(mg_views_kb() - views1), (unsigned)((mg_ld_image_bytes() - images1) >> 10));
    CHECK(ib.bytes >= 256 * 1024 && ib.own < ib.bytes / 2);
    CHECK(mg_views_kb() - views1 >= (u32)((ib.bytes - ib.own) >> 10));
    CHECK(mg_ld_image_bytes() - images1 < ib.bytes / 4);
    mg_ld_text_totals(&bytes, &filled, &shared);
    CHECK(shared >= ib.bytes);
    /*
     * The second copy's span in the fault handler's list at its own address: it went in at 0 once (a copy of another's text
     * listed before its base was known), and Edge's renderer ended at its first touch of a page the browser had not filled
     * (0.1.0.819). And what the report says of a page of it.
     */
    if (demand) {
        char why[600];
        const u8 *at = (const u8 *)FN(b, void *(*)(void), "tx_ctr");
        CHECK(mg_ld_text_explain((mg_addr)at, (mg_addr)at, false, true, why, sizeof(why)) > 0);
        say("  a page of the second copy's code, as a report would say it:%s", why);
        CHECK(strstr(why, "libt_text.so") && strstr(why, "the fault handler's list has this copy there"));
        CHECK(mg_ld_text_explain(0x1000, 0x1000, false, false, why, sizeof(why)) == 0);
    }
    /* The second copy runs first, on pages nobody has filled: its faults fill them, at its own addresses. */
    CHECK_INT(text_calls(b), 0);
    CHECK(mg_ld_text_info_of(b, &ib));
    say("  the second copy run first: %u KB of the text filled once loaded, %u KB once it ran", (unsigned)(loaded >> 10), (unsigned)(ib.filled >> 10));
    CHECK(!demand || ib.filled >= loaded + 96 * MG_PAGE);
    /* The first runs on what the second filled: nothing more read. */
    CHECK_INT(text_calls(a), 0);
    CHECK(mg_ld_text_info_of(a, &ia) && ia.filled == ib.filled);
    /*
     * The second copy's end: its views and reservations given back, the text kept for the first. (Its views to the kilobyte:
     * the text's writable view that fills go through is a granule, or less at the span's end, wherever the last fill was.)
     */
    views1 = mg_views_kb();
    n = mg_ld_unload_scope(61, libs, 8);
    CHECK_INT(n, 1);
    mg_ld_release_unloaded(libs, n);
    CHECK_INT((int)(views1 - mg_views_kb()), (int)((ib.bytes - ib.own) >> 10));
    CHECK(mg_ld_text_info_of(a, &ia) && ia.users == 1);
    CHECK_INT(text_calls(a), 0);
unload:
    n = mg_ld_unload_scope(60, libs, 8);
    CHECK_INT(n, 1);
    mg_ld_release_unloaded(libs, n);
    CHECK_INT((int)mg_views_kb(), (int)views0);
    CHECK(mg_ld_image_bytes() == images0);
    /* The text went with its last copy: its section and its pages. */
    mg_ld_text_totals(&bytes, &filled, &shared);
    CHECK(bytes == bytes0 && filled == filled0 && shared == shared0);
    /* A copy of a text of its own again, nothing of it filled, run by eight threads at once: their first touches meet. */
    {
        enum { RACERS = 8 };
        text_racer r[RACERS];
        mg_thread *th[RACERS];
        volatile i32 ready = 0, go = 0;
        mg_lib *c;
        int i, bad = 0;
        CHECK(mg_ld_add_service_apk(apk, 62));
        previous = mg_ld_set_scope(62);
        c = mg_ld_load("libt_text.so");
        mg_ld_set_scope(previous);
        CHECK(c && mg_ld_init(c) && mg_ld_text_info_of(c, &ia) && !ia.shared && ia.users == 1);
        if (c) {
            for (i = 0; i < RACERS; i++) {
                r[i].lib = c;
                r[i].ready = &ready;
                r[i].go = &go;
                r[i].k = i * 7;
                r[i].bad = 0;
                th[i] = mg_thread_start(text_race, &r[i], 256u * 1024u, "text-racer");
                CHECK(th[i] != NULL);
            }
            while (mg_atomic_add(&ready, 0) < RACERS) mg_thread_yield();
            mg_atomic_xchg(&go, 1);
            for (i = 0; i < RACERS; i++) {
                if (th[i]) mg_thread_join(th[i]);
                bad += r[i].bad;
            }
            CHECK(mg_ld_text_info_of(c, &ia));
            say("  a third copy, a text of its own run by %d threads at once from its first touch: %d wrong results, %u KB filled",
                RACERS, bad, (unsigned)(ia.filled >> 10));
            CHECK_INT(bad, 0);
            CHECK_INT(text_calls(c), 0);
            n = mg_ld_unload_scope(62, libs, 8);
            CHECK_INT(n, 1);
            mg_ld_release_unloaded(libs, n);
        }
        CHECK_INT((int)mg_views_kb(), (int)views0);
        mg_ld_text_totals(&bytes, &filled, &shared);
        CHECK(bytes == bytes0 && filled == filled0);
    }
    /*
     * A library that is a file of the app's, loaded by its path (System.load, as Facebook's SoLoader loads libcoldstart.so,
     * 35 MB, from lib-compressed): read where it is, not into a buffer of its size, and its code filled as touched from the
     * file, not a private copy of all of it (0.1.0.877) -- even once the file is deleted, as SoLoader may delete what it
     * unpacked: the loader's handle keeps it.
     */
    {
        char *dir = mg_sprintf("%s/by-path", scratch), *own = mg_sprintf("%s/by-path/libt_text.so", scratch);
        mg_lib *c;
        mg_path_mkdirs(dir);
        CHECK(mg_file_write_all(own, file, size));
        images1 = mg_ld_image_bytes();
        previous = mg_ld_set_scope(63);
        c = mg_ld_load_file_at(own, "/data/data/megler.test/lib-compressed/libt_text.so");
        mg_ld_set_scope(previous);
        CHECK(c && mg_ld_init(c));
        /* (Where nothing is filled as touched, x86_64 Windows, a private copy as before: no text.) */
        memset(&ia, 0, sizeof(ia));
        memset(&ib, 0, sizeof(ib));
        CHECK(!c || mg_ld_text_info_of(c, &ia) == demand);
        CHECK(!demand || (!ia.shared && ia.users == 1 && ia.demand));
        if (c) {
            say("  a copy loaded by its path: %u KB of its text filled once loaded, its private memory %u KB", (unsigned)(ia.filled >> 10),
                (unsigned)((mg_ld_image_bytes() - images1) >> 10));
            CHECK(!demand || (ia.filled < ia.bytes / 4 && mg_ld_image_bytes() - images1 < ia.bytes / 2));
            CHECK(mg_path_remove(own, NULL));
            CHECK_INT(text_calls(c), 0);
            CHECK(!demand || mg_ld_text_info_of(c, &ib));
            say("  and %u KB once it ran, its file deleted meanwhile", (unsigned)(ib.filled >> 10));
            CHECK(!demand || ib.filled >= ia.filled + 96 * MG_PAGE);
            n = mg_ld_unload_scope(63, libs, 8);
            CHECK_INT(n, 1);
            mg_ld_release_unloaded(libs, n);
        }
        CHECK_INT((int)mg_views_kb(), (int)views0);
        mg_ld_text_totals(&bytes, &filled, &shared);
        CHECK(bytes == bytes0 && filled == filled0);
        mg_path_remove(own, NULL);
        mg_path_rmdir(dir, NULL);
        free(own);
        free(dir);
    }
out:
    mg_path_remove(apk, NULL);
    free(file);
    free(apk);
    free(path);
}

/* An APK of one entry deflated, as an app's carries a library it has compressed (extractNativeLibs). False when it cannot be written. */
static bool deflated_apk(const char *path, const char *name, const u8 *data, u32 size)
{
    z_stream s;
    u16 nl = (u16)strlen(name);
    u32 crc = (u32)crc32(crc32(0L, Z_NULL, 0), data, (uInt)size), packed;
    size_t cap, at = 0, cd;
    u8 *z;
    bool ok;
    memset(&s, 0, sizeof(s));
    if (deflateInit2(&s, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) return false;
    cap = 256 + 2 * (46 + (size_t)nl) + deflateBound(&s, size);
    z = (u8 *)mg_alloc(cap);
    s.next_in = (Bytef *)data;
    s.avail_in = size;
    s.next_out = z + 30 + nl;
    s.avail_out = (uInt)(cap - 30 - nl - 2 * (46 + (size_t)nl) - 22);
    ok = deflate(&s, Z_FINISH) == Z_STREAM_END;
    packed = (u32)s.total_out;
    deflateEnd(&s);
    if (!ok) {
        free(z);
        return false;
    }
    mg_wr32(z, 0x04034b50u); mg_wr16(z + 4, 20); mg_wr16(z + 6, 0); mg_wr16(z + 8, 8);
    mg_wr32(z + 10, 0); mg_wr32(z + 14, crc); mg_wr32(z + 18, packed); mg_wr32(z + 22, size);
    mg_wr16(z + 26, nl); mg_wr16(z + 28, 0);
    memcpy(z + 30, name, nl);
    at = 30 + nl + packed;
    cd = at;
    memset(z + at, 0, 46);
    mg_wr32(z + at, 0x02014b50u); mg_wr16(z + at + 4, 20); mg_wr16(z + at + 6, 20); mg_wr16(z + at + 10, 8);
    mg_wr32(z + at + 16, crc); mg_wr32(z + at + 20, packed); mg_wr32(z + at + 24, size); mg_wr16(z + at + 28, nl);
    memcpy(z + at + 46, name, nl);
    at += 46 + nl;
    memset(z + at, 0, 22);
    mg_wr32(z + at, 0x06054b50u); mg_wr16(z + at + 8, 1); mg_wr16(z + at + 10, 1); mg_wr32(z + at + 12, (u32)(at - cd)); mg_wr32(z + at + 16, (u32)cd);
    at += 22;
    ok = mg_file_write_all(path, z, at);
    free(z);
    return ok;
}

/*
 * A library linked for 16 KB pages (libt_text16k.so: libt_text.so's code, -z max-page-size=16384, its read-only data a
 * segment of its own) as the NDK's libc++_shared.so has been since r27: its code 16 KB past its read-only data, so that
 * three pages of no segment's lie between them in the span its copies share (ld/mg_ld_text.c). They are not committed. A
 * text filled whole -- every one on x86_64 Windows, a library deflated in its APK on every host -- read the first copy's
 * span whole, those pages too: HŽPP ended at every start in Megler.exe's memcpy as React Native's libfbjni.so brought in
 * libc++_shared.so (0.1.0.825). Stored, as an app's are, and deflated: each copy loaded, its text made, its code run, the
 * pages between no-access as bionic leaves them.
 */
static void test_text_gap(const char *libdir, const char *scratch)
{
    static const char *const names[] = { "lib/" MG_GUEST_ABI "/libt_text16k.so" };
    char *path = mg_sprintf("%s/libt_text16k.so", libdir);
    size_t size = 0;
    u8 *file = mg_file_read_all(path, &size);
    int k;
    say("guest library: libt_text16k.so, linked for 16 KB pages, pages of no segment's in the code its copies share");
    if (!mg_section_code_views()) {
        say("  (not here: the host's copies of a library are copies of its code, test_shared_text)");
        goto out;
    }
    if (!file) {
        say("  (no libt_text16k.so in %s: tools/build-guest.sh makes it)", libdir);
        CHECK(file != NULL);
        goto out;
    }
    if (!mg_section_code_views()) {
        /* (ashmem's, on an Android phone's kernel without memfd: its views are copies, and each copy keeps its code.) */
        say("  (left out: a section's views do not run code here, or do not show what is filled in later -- mg_section_code_views)");
        goto out;
    }
    for (k = 0; k < 2; k++) {
        const u8 *data[1];
        u32 sizes[1];
        mg_lib *lib, *libs[4];
        mg_ld_text_info info;
        mg_addr ro_end = 0, code = (mg_addr)-1, gap;
        int previous, i, n;
        bool committed = false;
        int prot = -2;
        /* (An APK of its own each: the first stays open as its scope's.) */
        char *apk = mg_sprintf("%s/text16k-%s.apk", scratch, k ? "deflated" : "stored");
        data[0] = file;
        sizes[0] = (u32)size;
        CHECK(k ? deflated_apk(apk, names[0], file, (u32)size) : stored_apk(apk, names, data, sizes, 1));
        CHECK(mg_ld_add_service_apk(apk, 63 + k));
        previous = mg_ld_set_scope(63 + k);
        /* (Its second granule each copy's own, as 32-bit ARM's PLT makes one: its run of read-only data goes from a view into it.) */
        mg_ld_text_test_own(true);
        lib = mg_ld_load("libt_text16k.so");
        mg_ld_text_test_own(false);
        mg_ld_set_scope(previous);
        CHECK(lib && mg_ld_init(lib));
        if (!lib) {
            free(apk);
            break;
        }
        /* The pages between its read-only segment and its code, which lie in the span the text holds. */
        for (i = 0; i < lib->phnum; i++) {
            const ElfW(Phdr) *p = &lib->phdr[i];
            if (p->p_type != PT_LOAD || (p->p_flags & PF_W)) continue;
            if (!(p->p_flags & PF_X) && p->p_vaddr == lib->vmin) ro_end = MG_ALIGN_UP(p->p_vaddr + p->p_memsz, (mg_addr)MG_PAGE);
            if ((p->p_flags & PF_X) && MG_ALIGN_DOWN(p->p_vaddr, (mg_addr)MG_PAGE) < code) code = MG_ALIGN_DOWN(p->p_vaddr, (mg_addr)MG_PAGE);
        }
        gap = ro_end;
        CHECK(ro_end && code != (mg_addr)-1 && code > ro_end);
        CHECK(mg_ld_text_info_of(lib, &info) && lib->tlo <= gap && code < lib->thi);
        say("  %s: its read-only data to +0x%llx, its code from +0x%llx, the span its text holds +0x%llx..0x%llx, filled %s",
            k ? "deflated in its APK" : "stored in its APK", (unsigned long long)ro_end, (unsigned long long)code,
            (unsigned long long)lib->tlo, (unsigned long long)lib->thi, info.demand ? "as touched" : "whole");
        CHECK(!k || !info.demand);
        CHECK(info.own > 0);
        /*
         * A text filled whole: every page of its segments in the span with its segment's access at once, the views' and the
         * copy's own granule's alike, where the host says a page's access. (A run of them went from a view into the granule
         * of the copy's own and Windows refused it whole: the views stayed no-access, and relocation's read of the symbols
         * ended the app -- Messenger on Windows 10 Mobile, 0.1.0.825.)
         */
        if (!info.demand) {
            int wrong = 0, seen = 0;
            mg_addr a;
            for (a = lib->tlo; a < lib->thi; a += MG_PAGE) {
                int want = 0, got = -2;
                bool c = false;
                for (i = 0; i < lib->phnum; i++) {
                    const ElfW(Phdr) *p = &lib->phdr[i];
                    if (p->p_type != PT_LOAD || (p->p_flags & PF_W) || a < MG_ALIGN_DOWN(p->p_vaddr, (mg_addr)MG_PAGE) ||
                        a >= MG_ALIGN_UP(p->p_vaddr + p->p_memsz, (mg_addr)MG_PAGE))
                        continue;
                    if (want != MG_PROT_RX) want = (p->p_flags & PF_X) ? MG_PROT_RX : MG_PROT_R;
                }
                if (!want || !mg_mem_page_state(lib->base + a, &c, &got)) continue;
                seen++;
                if (!c || got != want) {
                    if (!wrong) say("  its page +0x%llx: %s, access %d, where its segment's is %d", (unsigned long long)a,
                                    c ? "committed" : "not committed", got, want);
                    wrong++;
                }
            }
            say("  %d pages of its segments in the span with their access, %d not", seen - wrong, wrong);
            CHECK_INT(wrong, 0);
        }
        CHECK_INT(text_calls(lib), 0);
        /* (No access there, as bionic leaves what lies between two segments.) */
        if (code > ro_end && mg_mem_page_state((const u8 *)mg_ld_lib_base(lib) + gap, &committed, &prot))
            CHECK(!committed || prot == MG_PROT_NONE);
        n = mg_ld_unload_scope(63 + k, libs, 4);
        CHECK_INT(n, 1);
        mg_ld_release_unloaded(libs, n);
        mg_path_remove(apk, NULL);
        free(apk);
    }
out:
    free(file);
    free(path);
}

/*
 * A library's code patched by another thread while the library is still being linked: listed, and so in /proc/self/maps,
 * from the moment it is mapped, its code guest code only once it is linked (ld/mg_ld.c, mg_ld_wait_linked). Asphalt 9's
 * mod menu (libXaViewMenu.so) reads maps every second from a thread of its own until libAsphalt9.so is there and then
 * patches its code, mprotect(PROT_READ | PROT_WRITE | PROT_EXEC) and memcpy: mprotect took the page for the host's and
 * refused it, and the memcpy ended the game at its start (0.1.0.836). Here a thread patches libt_text.so's tx_ctr to answer
 * 42 when the loader has listed the library and not linked it yet (the loader's test hook holds the loading thread there
 * till the thread has asked, and 300 ms more): its mprotect waits for the linking and then gives the page, the write lands
 * in this copy, mprotect makes the page executable again, and the copy runs the patched code.
 */
typedef struct linking_racer {
    u8 *code;                   /* tx_ctr's first instruction, set by the hook */
    u8 bytes[8];                /* what it is patched with: an answer of 42 */
    size_t n;
    volatile i32 go, asking, asked, hook_over, after_hook;
    int rwx, rwx_errno, rx;
} linking_racer;

static MG_HOSTCB void linking_race(void *arg)
{
    typedef int (*mprotect_fn)(void *, size_t, int);
    typedef int *(*errno_fn)(void);
    linking_racer *r = (linking_racer *)arg;
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    errno_fn errno_ = (errno_fn)mg_bionic_find("__errno");
    u8 *page;
    while (!mg_atomic_add(&r->go, 0)) mg_sleep_ns(100000ull);
    if (!r->code || !mprotect_ || !errno_) return;
    page = (u8 *)MG_ALIGN_DOWN((mg_addr)r->code, (mg_addr)MG_PAGE);
    mg_atomic_xchg(&r->asking, 1);
    r->rwx = mprotect_(page, MG_PAGE, 7);
    r->rwx_errno = r->rwx ? *errno_() : 0;
    mg_atomic_xchg(&r->after_hook, mg_atomic_add(&r->hook_over, 0));
    mg_atomic_xchg(&r->asked, 1);
    if (r->rwx) return;
    memcpy(r->code, r->bytes, r->n);
    r->rx = mprotect_(page, MG_PAGE, 5);
}

static void linking_hook(mg_lib *lib, void *user)
{
    linking_racer *r = (linking_racer *)user;
    mg_addr fn;
    u64 until;
    if (r->code || mg_ld_lib_scope(lib) != 66 || strcmp(mg_ld_lib_name(lib), "libt_text.so")) return;
    fn = (mg_addr)mg_ld_sym(lib, "tx_ctr");
    if (!fn) return;
#if MG_ARCH_ARM32
    if (fn & 1) {
        static const u8 thumb[4] = { 0x2a, 0x20, 0x70, 0x47 };                          /* movs r0, #42; bx lr */
        memcpy(r->bytes, thumb, sizeof(thumb));
        r->n = sizeof(thumb);
    } else {
        static const u8 arm[8] = { 0x2a, 0x00, 0xa0, 0xe3, 0x1e, 0xff, 0x2f, 0xe1 };    /* mov r0, #42; bx lr */
        memcpy(r->bytes, arm, sizeof(arm));
        r->n = sizeof(arm);
    }
    fn &= ~(mg_addr)1;
#elif MG_ARCH_ARM64
    {
        static const u8 a64[8] = { 0x40, 0x05, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6 };    /* mov w0, #42; ret */
        memcpy(r->bytes, a64, sizeof(a64));
        r->n = sizeof(a64);
    }
#else
    {
        static const u8 x86[4] = { 0x6a, 0x2a, 0x58, 0xc3 };                            /* push 42; pop eax/rax; ret */
        memcpy(r->bytes, x86, sizeof(x86));
        r->n = sizeof(x86);
    }
#endif
    r->code = (u8 *)fn;
    mg_atomic_xchg(&r->go, 1);
    until = mg_time_monotonic_ns() + 5000000000ull;
    while (!mg_atomic_add(&r->asking, 0) && mg_time_monotonic_ns() < until) mg_sleep_ns(100000ull);
    until = mg_time_monotonic_ns() + 300000000ull;
    while (!mg_atomic_add(&r->asked, 0) && mg_time_monotonic_ns() < until) mg_sleep_ns(100000ull);
    mg_atomic_xchg(&r->hook_over, 1);
}

static void test_linking_patch(const char *libdir, const char *scratch)
{
    static const char *const names[] = { "lib/" MG_GUEST_ABI "/libt_text.so" };
    char *apk = mg_sprintf("%s/linking.apk", scratch), *path = mg_sprintf("%s/libt_text.so", libdir);
    size_t size = 0;
    u8 *file = mg_file_read_all(path, &size);
    const u8 *data[1];
    u32 sizes[1];
    linking_racer r;
    mg_thread *th;
    mg_lib *lib, *libs[4];
    int previous, n;
    say("guest library: its code patched by another thread while it is linked (mprotect read-write-execute and a write, as Asphalt 9's mod menu does)");
    if (!file) {
        say("  (no libt_text.so in %s: tools/build-guest.sh makes it)", libdir);
        goto out;
    }
    memset(&r, 0, sizeof(r));
    data[0] = file;
    sizes[0] = (u32)size;
    CHECK(stored_apk(apk, names, data, sizes, 1));
    CHECK(mg_ld_add_service_apk(apk, 66));
    th = mg_thread_start(linking_race, &r, 256u * 1024u, "linking-racer");
    CHECK(th != NULL);
    if (!th) goto out;
    mg_ld_set_linking_hook(linking_hook, &r);
    previous = mg_ld_set_scope(66);
    lib = mg_ld_load("libt_text.so");
    mg_ld_set_scope(previous);
    mg_ld_set_linking_hook(NULL, NULL);
    CHECK(lib && mg_ld_init(lib));
    /* (The hook never saw it: the thread let go.) */
    if (!r.code) mg_atomic_xchg(&r.go, 1);
    mg_thread_join(th);
    say("  the thread's mprotect asked while the library was linked: %d (errno %d), answered %s; mprotect read-execute after the write %d",
        r.rwx, r.rwx_errno, r.after_hook ? "once it was linked" : "before that", r.rx);
    CHECK(r.code != NULL);
    CHECK_INT(r.rwx, 0);
    CHECK(r.after_hook);
    CHECK_INT(r.rx, 0);
    if (lib && r.code && !r.rwx) {
        CHECK_INT((int)FN(lib, unsigned long (*)(void), "tx_ctr")(), 42);
        CHECK_INT(FN(lib, int (*)(int), "tx_walk")(5), text_walk_expected(5));
    }
    if (lib) {
        n = mg_ld_unload_scope(66, libs, 4);
        CHECK_INT(n, 1);
        mg_ld_release_unloaded(libs, n);
    }
out:
    mg_path_remove(apk, NULL);
    free(file);
    free(apk);
    free(path);
}

/* The instructions of a function that answers 42, for the guest's processor, into `bytes`; how many. `fn` loses its Thumb bit. */
static size_t answer_42(mg_addr *fn, u8 bytes[8])
{
#if MG_ARCH_ARM32
    if (*fn & 1) {
        static const u8 thumb[4] = { 0x2a, 0x20, 0x70, 0x47 };                          /* movs r0, #42; bx lr */
        *fn &= ~(mg_addr)1;
        memcpy(bytes, thumb, sizeof(thumb));
        return sizeof(thumb);
    } else {
        static const u8 arm[8] = { 0x2a, 0x00, 0xa0, 0xe3, 0x1e, 0xff, 0x2f, 0xe1 };    /* mov r0, #42; bx lr */
        memcpy(bytes, arm, sizeof(arm));
        return sizeof(arm);
    }
#elif MG_ARCH_ARM64
    static const u8 a64[8] = { 0x40, 0x05, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6 };        /* mov w0, #42; ret */
    (void)fn;
    memcpy(bytes, a64, sizeof(a64));
    return sizeof(a64);
#else
    static const u8 x86[4] = { 0x6a, 0x2a, 0x58, 0xc3 };                                /* push 42; pop eax/rax; ret */
    (void)fn;
    memcpy(bytes, x86, sizeof(x86));
    return sizeof(x86);
#endif
}

/*
 * A library that unpacks its code in place as it loads, as a packer's init function does. Ark ReCode's libil2cpp.so asks
 * for its first 63 MB writable and executable at once -- its code and read-only data, from its first page, in the span its
 * copies share (ld/mg_ld_text.c), to its last code page, past it -- writes 51 MB of code there, and asks for it all back as
 * read-execute. Here libt_text.so, deflated in its APK as libil2cpp.so is (its text filled whole): between one mprotect over
 * all of it and one back, its 128 KB table is rewritten (each word XORed) and tx_ctr made to answer 42. Both calls answer
 * 0, the code runs as rewritten, and the log's account of what changed looks the library's symbols up for what it says
 * alone: it looked them up for every halfword that changed, and on the phone the 25 million of libil2cpp.so's took minutes
 * past the unpacking (0.1.0.844; under qemu the program stood in it).
 */
static void test_unpack_in_place(const char *libdir, const char *scratch)
{
    typedef int (*mprotect_fn)(void *, size_t, int);
    char *apk = mg_sprintf("%s/unpack.apk", scratch), *path = mg_sprintf("%s/libt_text.so", libdir);
    size_t size = 0, n42 = 0;
    u8 *file = mg_file_read_all(path, &size), code42[8];
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    mg_lib *lib = NULL, *libs[4];
    mg_addr end = 0, ctr = 0;
    unsigned *table = NULL, expected = 0, i;
    u32 lookups = 0;
    int previous, n, rwx = -1, rx = -1;
    say("guest library: its code and read-only data rewritten in place between two mprotects over all of it, as a packer's init function unpacks them");
    if (!file) {
        say("  (no libt_text.so in %s: tools/build-guest.sh makes it)", libdir);
        CHECK(file != NULL);
        goto out;
    }
    CHECK(mprotect_ != NULL);
    CHECK(deflated_apk(apk, "lib/" MG_GUEST_ABI "/libt_text.so", file, (u32)size));
    CHECK(mg_ld_add_service_apk(apk, 67));
    previous = mg_ld_set_scope(67);
    lib = mg_ld_load("libt_text.so");
    mg_ld_set_scope(previous);
    CHECK(lib && mg_ld_init(lib));
    if (!lib || !mprotect_) goto unload;
    /* (Its image up to the end of its last segment that is not writable: the first page, in the span, to the last code page.) */
    for (i = 0; i < (unsigned)lib->phnum; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        if (p->p_type == PT_LOAD && !(p->p_flags & PF_W) && p->p_vaddr + p->p_memsz > end) end = p->p_vaddr + p->p_memsz;
    }
    end = MG_ALIGN_UP(end, (mg_addr)MG_PAGE);
    table = (unsigned *)SYM(lib, "tx_table");
    ctr = (mg_addr)SYM(lib, "tx_ctr");
    CHECK(table && ctr && end > lib->vmin);
    if (!table || !ctr) goto unload;
    n42 = answer_42(&ctr, code42);
    for (i = 0; i < 32768; i++) expected += ((i + 7u) ^ 0x5a5a5a5au) * (i & 7u);
    lookups = mg_mmap_code_change_lookups();
    rwx = mprotect_(lib->base + lib->vmin, (size_t)(end - lib->vmin), 7);
    if (!rwx) {
        for (i = 0; i < 32768; i++) table[i] ^= 0x5a5a5a5au;
        memcpy((void *)ctr, code42, n42);
        rx = mprotect_(lib->base + lib->vmin, (size_t)(end - lib->vmin), 5);
    }
    lookups = mg_mmap_code_change_lookups() - lookups;
    say("  mprotect over +0x%llx..0x%llx (the span its text holds to +0x%llx): read-write-execute %d, read-execute again %d; %u lookups of "
        "its symbols for the log", (unsigned long long)lib->vmin, (unsigned long long)end, (unsigned long long)lib->thi, rwx, rx, (unsigned)lookups);
    CHECK_INT(rwx, 0);
    CHECK_INT(rx, 0);
    CHECK(lookups <= 8);
    if (!rx) {
        CHECK(FN(lib, unsigned (*)(void), "tx_table_sum")() == expected);
        CHECK_INT((int)FN(lib, unsigned long (*)(void), "tx_ctr")(), 42);
        CHECK_INT(FN(lib, int (*)(int), "tx_walk")(5), text_walk_expected(5));
    }
unload:
    if (lib) {
        n = mg_ld_unload_scope(67, libs, 4);
        CHECK_INT(n, 1);
        mg_ld_release_unloaded(libs, n);
    }
out:
    mg_path_remove(apk, NULL);
    free(file);
    free(apk);
    free(path);
}

#if MG_ARCH_ARM32
/*
 * A library whose init function is a packer's (arm/mg_patch.c, mg_patch_packed_by_init): its stub in an executable segment
 * of its own past the library's data, named its DT_INIT, the rest of its code the packer's bytes till the stub has run.
 * Those bytes are not walked as it loads: two of Ark ReCode's libil2cpp.so's were taken for Thumb system calls and made
 * traps, in what its stub then inflated and XORed, and what it unpacked was garbled (0.1.0.844). Its program headers are
 * the file's here (5.0.0.116271); libt_text.so's own layout is no packer's. Then libt_text.so loaded as one (the tests'
 * switch, its code segments the packer's bytes): its system call by number (tx_getpid_svc: push {r7}; movw r7, #20;
 * svc 0; pop {r7}) is as the file has it once loaded, and a trap the core answers once the library has written its code and
 * made it executable again, and tx_svc then gives what libc's getpid gives.
 */
static void test_packed_by_init(const char *libdir, const char *scratch)
{
    static const ElfW(Phdr) ark[6] = {
        { PT_LOAD, 0x0, 0x0, 0x0, 0x3f29640, 0x3f29640, PF_R | PF_X, 0x4000 },
        { PT_LOAD, 0x3f29640, 0x3f2d640, 0x3f2d640, 0x189a5c, 0x189a5c, PF_R | PF_W, 0x4000 },
        { PT_LOAD, 0x40b30a0, 0x40bb0a0, 0x40bb0a0, 0x18c4bc, 0x21ac0d, PF_R | PF_W, 0x4000 },
        { PT_DYNAMIC, 0x4240140, 0x406ae30, 0x406ae30, 0xe8, 0xe8, PF_R | PF_W, 4 },
        { PT_ARM_EXIDX, 0x45d100, 0x45d100, 0x45d100, 0x1ca3e0, 0x1ca3e0, PF_R, 4 },
        { PT_LOAD, 0x423f55c, 0x42db55c, 0x42db55c, 0xbcc, 0xbcc, PF_R | PF_X, 0x4000 },
    };
    typedef int (*mprotect_fn)(void *, size_t, int);
    char *apk = mg_sprintf("%s/packed.apk", scratch), *path = mg_sprintf("%s/libt_text.so", libdir);
    size_t size = 0;
    u8 *file = mg_file_read_all(path, &size);
    mprotect_fn mprotect_ = (mprotect_fn)mg_bionic_find("mprotect");
    mg_lib *lib = NULL, *libs[4];
    mg_addr fn = 0;
    const u8 *svc = NULL;
    int previous, n, i;
    say("guest library: a packer's init function in a segment of its own past the data; the code it unpacks walked once unpacked");
    /* Ark ReCode's libil2cpp.so: its DT_INIT 0x42db56c, in the stub's segment; the code before the data is the packer's bytes. */
    CHECK(mg_patch_packed_by_init(ark, 6, 0x42db56c, 0x0));
    CHECK(!mg_patch_packed_by_init(ark, 6, 0x42db56c, 0x42db55c));
    CHECK(!mg_patch_packed_by_init(ark, 6, 0, 0x0));
    /* An init function in the code before the data (a linker's layout): nothing is a packer's. */
    CHECK(!mg_patch_packed_by_init(ark, 6, 0xecc938, 0x0));
    if (!file) {
        say("  (no libt_text.so in %s: tools/build-guest.sh makes it)", libdir);
        CHECK(file != NULL);
        goto out;
    }
    {
        const u8 *data[1];
        u32 sizes[1];
        static const char *const names[] = { "lib/" MG_GUEST_ABI "/libt_text.so" };
        data[0] = file;
        sizes[0] = (u32)size;
        CHECK(stored_apk(apk, names, data, sizes, 1));
    }
    CHECK(mg_ld_add_service_apk(apk, 68));
    previous = mg_ld_set_scope(68);
    mg_patch_set_packed_test("libt_text.so");
    lib = mg_ld_load("libt_text.so");
    mg_patch_set_packed_test(NULL);
    mg_ld_set_scope(previous);
    CHECK(lib && mg_ld_init(lib));
    if (!lib || !mprotect_) goto unload;
    fn = (mg_addr)SYM(lib, "tx_getpid_svc") & ~(mg_addr)1;
    /* Its own layout is a linker's: an init function anywhere in its code makes none of it a packer's. */
    for (i = 0; fn && i < lib->phnum; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        if (p->p_type == PT_LOAD && (p->p_flags & PF_X)) CHECK(!mg_patch_packed_by_init(lib->phdr, lib->phnum, fn - (mg_addr)lib->base, p->p_vaddr));
    }
    CHECK(fn != 0);
    if (!fn) goto unload;
    for (i = 0; i + 2 <= 16 && !svc; i += 2)
        if (mg_rd16((const u8 *)fn + i) == 0xDF00 || mg_rd16((const u8 *)fn + i) == 0xDEA6) svc = (const u8 *)fn + i;
    say("  loaded: %u packed pages; its svc %s", (unsigned)lib->stats.packed_pages,
        !svc ? "not found" : mg_rd16(svc) == 0xDF00 ? "as the file has it" : "made a trap");
    CHECK(lib->stats.packed_pages > 0);
    CHECK(svc && mg_rd16(svc) == 0xDF00);
    if (!svc) goto unload;
    {
        /* Its code page "unpacked" (written as it was) and made executable again: walked, its svc the core's. */
        u8 *page = (u8 *)MG_ALIGN_DOWN((mg_addr)svc, (mg_addr)MG_PAGE);
        u16 was = mg_rd16(page);
        CHECK_INT(mprotect_(page, MG_PAGE, 7), 0);
        *(volatile u16 *)page = was;
        CHECK_INT(mprotect_(page, MG_PAGE, 5), 0);
    }
    say("  unpacked and made executable again: %u of its %u packed pages walked; its svc %s", (unsigned)lib->stats.unpacked_pages,
        (unsigned)lib->stats.packed_pages, mg_rd16(svc) == 0xDEA6 ? "a trap" : "as it was");
    CHECK(lib->stats.unpacked_pages >= 1);
    CHECK(mg_rd16(svc) == 0xDEA6);
    CHECK_INT(FN(lib, int (*)(void), "tx_svc")(), 0);
    CHECK_INT(FN(lib, int (*)(int), "tx_walk")(5), text_walk_expected(5));
unload:
    if (lib) {
        n = mg_ld_unload_scope(68, libs, 4);
        CHECK_INT(n, 1);
        mg_ld_release_unloaded(libs, n);
    }
out:
    mg_path_remove(apk, NULL);
    free(file);
    free(apk);
    free(path);
}
#endif

/* ARM64 under qemu (the POSIX host): x18 clobbered at a timer's signal, as Windows' interrupts put the TEB there. */
#define X18_CLOBBER (MG_ARCH_ARM64 && !MG_HOST_WINDOWS)
#if X18_CLOBBER
#include <signal.h>
#include <sys/time.h>
static volatile u32 g_x18_clobbers;

static void on_x18_clobber(int sig, siginfo_t *si, void *ctx)
{
    (void)sig;
    (void)si;
    ((ucontext_t *)ctx)->uc_mcontext.regs[18] = 0x5E1F000000000000ull | g_x18_clobbers++;
}
#endif

unsigned mg_tests_x18_clobber(unsigned us)
{
#if X18_CLOBBER
    static bool set;
    struct itimerval it;
    if (!set) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_x18_clobber;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGPROF, &sa, NULL);
        set = true;
    }
    memset(&it, 0, sizeof(it));
    it.it_interval.tv_usec = it.it_value.tv_usec = (long)us;
    setitimer(ITIMER_PROF, &it, NULL);
    return g_x18_clobbers;
#else
    (void)us;
    return 0;
#endif
}

#if MG_ARCH_ARM64
/*
 * x18 made virtual (arm64/mg_x18_arm64.c): code that uses x18 as a register of its own, every instruction of it that names
 * x18 rewritten as the library is loaded, so that the real x18 -- Windows' TEB -- is never touched. core/tests/guest/t_x18.c
 * says what each function of libt_x18.so does. Here the POSIX host gives x18 junk behind the code's back at a timer's
 * signal (mg_tests_x18_clobber), as Windows puts the TEB there at every interrupt, and the rewritten copy must give what the
 * same code gives untouched: t_x18_forms's every word as g_x18_forms_want has it (the plain copy, libt_x18_plain.so loaded
 * without the rewriting, gives them run untouched here, and is never run on Windows), every register of t_x18_allregs
 * kept, the jump table's targets, the traps of br and ret x18, blr x18, a branch into the middle, the exclusive
 * sequences from four threads at once (and no store between the exclusive load and store in their island), a signal's
 * handler that writes x18 inside a call, and the core called from rewritten code finding x18 as it was (the TEB on
 * Windows). And the plain copy, clobbered, goes wrong: the clobbering reaches the code. The cost: FMOD's walk through a
 * table with x18 its pointer, timed both ways.
 */

/* The real x18, as the core finds it when rewritten code calls it. */
static u64 core_x18(void)
{
    u64 v;
    __asm__ volatile("mov %0, x18" : "=r"(v));
    return v;
}

/*
 * t_x18_forms's out[0..127] as the plain copy gives them, run untouched under qemu-aarch64 (0x5a5a... the words it leaves
 * as they were): what the rewritten copy must give anywhere, Windows among them, where the plain one is never run.
 */
static const u64 g_x18_forms_want[128] = {
    0x0000000056781234ull, 0x0000000056785682ull, 0x000000000008ee93ull, 0x0000000000000005ull,
    0xffffffffffffeeefull, 0x5555555555552d9cull, 0x0000000007f1b3c3ull, 0xffffffffffff11acull,
    0xc000000000000022ull, 0x0000000000000119ull, 0x0000000000000031ull, 0x000000000000003aull,
    0x0000000000000218ull, 0x0000000000001111ull, 0x0000000000001111ull, 0x5a5a5a5a5a5a5a5aull,
    0x0000000000001111ull, 0xfffffffffffffff9ull, 0x0000000000000011ull, 0x0000000000001111ull,
    0x000011115a5a5a5aull, 0x0000000056785682ull, 0x0000000000000005ull, 0x000000000008ee93ull,
    0x5a5a5affffffffffull, 0xffffffffffffffffull, 0x0000000000005151ull, 0x0000000000005151ull,
    0x0000000000001111ull, 0x0000000000000020ull, 0x0000000000001111ull, 0x0000000000000001ull,
    0x000000000000c4c4ull, 0x0000000000000028ull, 0x000000000000c4c4ull, 0x000000000000000eull,
    0x0000000000000000ull, 0x0000000000000000ull, 0x0123456789abcdefull, 0x0000000089abcdefull,
    0xffffffff89abcdefull, 0x0000000000000001ull, 0x0000000000000001ull, 0x0000000060000000ull,
    0x0000000000000000ull, 0x0000000000000000ull, 0x4000000000000000ull, 0x0000000000000077ull,
    0x0000000000004242ull, 0xfffffffffffffff4ull, 0x0000000000000077ull, 0x0000000000000000ull,
    0x0000000000000005ull, 0x0000000000000008ull, 0x0000000000000028ull, 0x000000000000000dull,
    0x0000000000000028ull, 0x0000000000000001ull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0xfffffffffffffff9ull, 0x0000000000001111ull, 0x5a5a5a5a5a5a5a5aull, 0x0000000000001111ull,
    0xfffffffffffffff9ull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x0000000000000001ull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
    0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull, 0x5a5a5a5a5a5a5a5aull,
};

static u64 x18_spin_want(u64 n)
{
    u64 x = 0;
    for (; n; n--) x = (x + 3) ^ n;
    return x;
}

static u64 x18_mark(int n) { return (u64)(0xA500 + n) << 48 | (u64)(0x0101 * n) << 8 | (u64)n; }

/* What t_x18_allregs leaves in io[18], from the marks. */
static u64 x18_allregs_want(const u64 *r)
{
    u64 x = r[0];
    x += r[1];
    x ^= r[2];
    x += r[3] << 1;
    x ^= r[4] >> 3;
    x += r[5];
    x -= r[6];
    x ^= r[7];
    x += r[8];
    x = x * r[9] + r[10];
    x ^= r[11];
    x += r[12];
    x |= r[13] << 2;
    x += r[14];
    x ^= r[15];
    x += r[16];
    x -= r[17];
    x += r[19];
    x ^= r[20];
    x += r[21];
    x ^= r[22];
    x += r[23];
    x ^= r[24];
    x += r[25];
    x ^= r[26];
    x += r[27];
    x ^= r[28];
    x += r[29];
    x ^= r[30];
    x = x >> 13 | x << 51;
    return x == r[5] ? r[6] : x;
}

/* t_x18_allregs through `lib`: 0, or 100 + the register not kept, 200 for x18's result. */
static long x18_allregs(mg_lib *lib)
{
    u64 io[31];
    int n;
    for (n = 0; n < 31; n++) io[n] = n == 18 ? 0 : x18_mark(n);
    FN(lib, void (*)(u64 *), "t_x18_allregs")(io);
    for (n = 0; n < 31; n++) {
        if (n == 18) continue;
        if (io[n] != x18_mark(n)) return 100 + n;
    }
    {
        u64 marks[31];
        for (n = 0; n < 31; n++) marks[n] = x18_mark(n);
        if (io[18] != x18_allregs_want(marks)) return 200;
    }
    return 0;
}

/* t_x18_forms through `lib` into out: 0, or 1 + the first word that is not as want says. */
static int x18_forms(mg_lib *lib, u64 *out, const u64 *want)
{
    int n;
    memset(out, 0x5A, 128 * sizeof(u64));
    FN(lib, void (*)(u64 *), "t_x18_forms")(out);
    if (!want) return 0;
    for (n = 0; n < 128; n++)
        if (out[n] != want[n]) return 1 + n;
    return 0;
}

typedef struct x18_racer {
    mg_lib *lib;
    long *counter;
    long n;
} x18_racer;

static MG_HOSTCB void x18_atomic_racer(void *arg)
{
    x18_racer *r = (x18_racer *)arg;
    mg_tls_thread_pointer();                    /* (the thread's block, where its virtual x18 is: every guest thread has one) */
    FN(r->lib, void (*)(long *, long), "t_x18_atomic_add")(r->counter, r->n);
    mg_tls_thread_exit();
}

/* Whether `w` writes memory (a store, a store-exclusive's or an atomic's), for the island of an exclusive sequence. */
static bool x18_is_store(u32 w)
{
    if ((w & 0x0A000000u) != 0x08000000u) return false;                       /* not a load or store */
    if ((w & 0x3F000000u) == 0x08000000u) return !((w >> 22) & 1u);           /* exclusive and ordered: L clear */
    if ((w & 0x38000000u) == 0x28000000u) return !((w >> 22) & 1u);           /* pairs */
    if ((w & 0x38000000u) == 0x38000000u) {
        if (((w >> 21) & 1u) && !((w >> 24) & 1u) && ((w >> 10) & 3u) == 0) return true;   /* atomics */
        return ((w >> 22) & 3u) == 0;                                         /* opc 00: a store */
    }
    if ((w & 0x3B000000u) == 0x18000000u) return false;                       /* a literal */
    return !((w >> 22) & 1u);                                                 /* vector structures: L clear */
}

/* The island of the exclusive sequence whose head (its branch now) is at `head`: the words from its ldaxr to its stlxr hold no store. */
static bool x18_seq_clean(const u8 *head)
{
    u32 b = mg_rd32(head), w;
    const u8 *p;
    int i, k = -1;
    if ((b & 0xFC000000u) != 0x14000000u) return false;
    p = head + (i64)((i32)(b << 6) >> 6) * 4;
    for (i = 0; i < 64; i++) {
        w = mg_rd32(p + 4 * i);
        if ((w & 0x3FC00000u) == 0x08400000u) k = i;                          /* the exclusive load */
        else if (k >= 0 && (w & 0x3FC00000u) == 0x08000000u) return true;     /* the exclusive store */
        else if (k >= 0 && x18_is_store(w)) return false;
    }
    return false;
}

static void test_virtual_x18(void)
{
    mg_lib *vx, *plain = NULL;
    mg_ld_stats st;
    u64 out[128], want[128];
    int i;
    say("guest library: x18 made virtual -- code that uses it as a register rewritten to a word of the thread's block");
    mg_patch_set_virtual_x18(1);
    vx = mg_ld_load("libt_x18.so");
    mg_patch_set_virtual_x18(-1);
    CHECK(vx && mg_ld_init(vx));
    if (!vx) return;
    mg_ld_get_stats(vx, &st);
    say("  %u instructions rewritten (%u only read x18), %u exclusive sequences, %u jump tables, %u traps, %u leading runs of "
        "neighbours in one piece, %u left, %u in doubt, %u bytes of island", st.x18_rewritten, st.x18_reads, st.x18_seqs, st.x18_tables,
        st.x18_traps, st.x18_runs, st.x18_left, st.x18_doubt, st.x18_island);
    CHECK_INT(st.x18_rewritten, 227);
    CHECK_INT(st.x18_rewritten - st.x18_reads, 125);
    CHECK_INT(st.x18_seqs, 2);
    CHECK_INT(st.x18_tables, 3);
    CHECK_INT(st.x18_traps, 2);
    CHECK(st.x18_runs > 100);
    CHECK_INT(st.x18_left, 0);
    CHECK_INT(st.x18_doubt, 0);
    CHECK(x18_seq_clean((const u8 *)SYM(vx, "t_x18_atomic_add") + 4));
    CHECK(x18_seq_clean((const u8 *)SYM(vx, "t_x18_cas")));
#if !MG_HOST_WINDOWS
    mg_patch_set_virtual_x18(0);
    plain = mg_ld_load("libt_x18_plain.so");
    mg_patch_set_virtual_x18(-1);
    CHECK(plain && mg_ld_init(plain));
    if (plain) {
        mg_ld_get_stats(plain, &st);
        CHECK_INT(st.x18_rewritten, 0);
        /* The reference, untouched: the plain copy gives the table's words (what the processor itself makes of the code). */
        CHECK_INT(x18_forms(plain, out, g_x18_forms_want), 0);
        CHECK_INT(x18_allregs(plain), 0);
    }
#endif
    memcpy(want, g_x18_forms_want, sizeof(want));
    /* Untouched, the rewritten copy as the plain one. */
    CHECK_INT(x18_forms(vx, out, want), 0);
    CHECK_INT(x18_allregs(vx), 0);
    for (i = -1; i < 6; i++) CHECK_INT(FN(vx, long (*)(long), "t_x18_switch")(i), i >= 0 && i <= 4 ? 100 + i : -1);
    for (i = -1; i < 7; i++) CHECK_INT(FN(vx, long (*)(long), "t_x18_switch2")(i), i >= 1 && i <= 5 ? 199 + i : -1);
    for (i = -1; i < 7; i++) CHECK_INT(FN(vx, long (*)(long), "t_x18_switch3")(i), i >= 1 && i <= 5 ? 299 + i : -1);
    CHECK_INT(FN(vx, long (*)(long), "t_x18_jump")(0), 7);
    CHECK_INT(FN(vx, long (*)(long), "t_x18_jump")(1), 8);
    CHECK_INT(FN(vx, long (*)(void *, long), "t_x18_call")(SYM(vx, "t_x18_twice"), 21), 42);
    CHECK_INT(FN(vx, long (*)(void *, long), "t_x18_tail")(SYM(vx, "t_x18_twice"), 33), 66);
    CHECK_INT(FN(vx, long (*)(long), "t_x18_middle")(0), 101);
    CHECK_INT(FN(vx, long (*)(long), "t_x18_middle")(1), 111);
    CHECK_INT(FN(vx, long (*)(void), "t_x18_signal")(), 0);
    {
        /* The core called by blr x18 finds x18 as it was: Windows' TEB there, the host's own value here. */
        u64 before = core_x18();
        CHECK(FN(vx, u64 (*)(void *, long), "t_x18_call")((void *)core_x18, 0) == before);
        CHECK(core_x18() == before);
    }
    {
        long counter = 5, seen;
        CHECK_INT(FN(vx, long (*)(long *, long, long), "t_x18_cas")(&counter, 5, 9), 1);
        CHECK_INT(counter, 9);
        seen = FN(vx, long (*)(long *, long, long), "t_x18_cas")(&counter, 5, 11);
        CHECK_INT(seen, 9);
        CHECK_INT(counter, 9);
    }
    CHECK(FN(vx, u64 (*)(u64), "t_x18_spin")(100000) == x18_spin_want(100000));
    {
        /*
         * Clobbered: every 100 us of the process's time, x18 given junk wherever the thread is (on Windows the kernel puts
         * the TEB there at every interrupt by itself: the same checks).
         */
        unsigned c0 = mg_tests_x18_clobber(100), c1, c2, c3;
        u64 spun;
        int bad = 0, k;
        mg_thread *t[4];
        x18_racer racer[4];
        long counter = 0;
        for (k = 0; k < 40; k++) {
            if (x18_forms(vx, out, want)) bad++;
            if (x18_allregs(vx)) bad++;
            if (FN(vx, long (*)(long), "t_x18_switch")(k % 5) != 100 + k % 5) bad++;
            if (FN(vx, long (*)(long), "t_x18_switch2")(1 + k % 5) != 200 + k % 5) bad++;
            if (FN(vx, long (*)(long), "t_x18_switch3")(1 + k % 5) != 300 + k % 5) bad++;
            if (FN(vx, long (*)(long), "t_x18_jump")(k & 1) != 7 + (k & 1)) bad++;
            if (FN(vx, long (*)(void *, long), "t_x18_call")(SYM(vx, "t_x18_twice"), k) != 2 * k) bad++;
            if (FN(vx, long (*)(long), "t_x18_middle")(k & 1) != ((k & 1) ? 111 : 101)) bad++;
            if (FN(vx, long (*)(void), "t_x18_signal")()) bad++;
        }
        spun = FN(vx, u64 (*)(u64), "t_x18_spin")(30000000);
        c1 = mg_tests_x18_clobber(100);
        for (k = 0; k < 4; k++) {
            racer[k].lib = vx;
            racer[k].counter = &counter;
            racer[k].n = 20000;
            t[k] = mg_thread_start(x18_atomic_racer, &racer[k], 256u * 1024u, "x18-racer");
        }
        for (k = 0; k < 4; k++)
            if (t[k]) mg_thread_join(t[k]);
        c2 = mg_tests_x18_clobber(100);
        say("  rewritten, x18 clobbered %u times: %d of 280 calls wrong; the spin %s; four threads' exclusive adds came to %ld (%u "
            "clobbers among them)", c1 - c0, bad, spun == x18_spin_want(30000000) ? "right" : "WRONG", counter, c2 - c1);
        CHECK_INT(bad, 0);
        CHECK(!X18_CLOBBER || c1 - c0 > 0);
        CHECK(spun == x18_spin_want(30000000));
        CHECK_INT(counter, 80000);
        /* The plain copy, clobbered, goes wrong: the clobbering reaches code that keeps x18 live. */
        if (plain) {
            c2 = mg_tests_x18_clobber(100);
            spun = FN(plain, u64 (*)(u64), "t_x18_spin")(30000000);
            c3 = mg_tests_x18_clobber(0);
            say("  not rewritten, x18 clobbered %u times: the spin %s", c3 - c2, spun == x18_spin_want(30000000) ? "right" : "wrong, as it must be");
            /* (A clobber or two may fall outside the loop; three cannot all.) */
            CHECK(c3 - c2 < 3 || spun != x18_spin_want(30000000));
        } else {
            mg_tests_x18_clobber(0);
        }
    }
    {
        /* The cost: FMOD's walk through 64 entries of 0x38 bytes with x18 its pointer, 20000 times, rewritten and not. */
        static u8 table[64 * 0x38];
        u64 t0, t1, t2, a, b = 0;
        for (i = 0; i < (int)sizeof(table); i++) table[i] = (u8)(i * 7);
        t0 = mg_time_monotonic_ns();
        a = FN(vx, u64 (*)(const u8 *, long, long), "t_x18_walk")(table, 64, 20000);
        t1 = mg_time_monotonic_ns();
#if !MG_HOST_WINDOWS
        if (plain) b = FN(plain, u64 (*)(const u8 *, long, long), "t_x18_walk")(table, 64, 20000);
        t2 = mg_time_monotonic_ns();
        CHECK(!plain || a == b);
        say("  FMOD's walk, 1.28 million entries: %llu ms rewritten, %llu ms not", (unsigned long long)((t1 - t0) / 1000000ull),
            (unsigned long long)((t2 - t1) / 1000000ull));
#else
        (void)t2;
        (void)b;
        say("  FMOD's walk, 1.28 million entries: %llu ms rewritten (%llx)", (unsigned long long)((t1 - t0) / 1000000ull), (unsigned long long)a);
#endif
    }
}
#endif

/* The same as ANGLE's own, of ANGLE's calling convention, for mg_egl_set_provider: no context needed for its strings. */
static MG_GLAPI const u8 *gpu_host_string(u32 name) { return gpu_get(name); }
static void *gpu_host(const char *name) { return !strcmp(name, "glGetString") ? (void *)gpu_host_string : NULL; }

/*
 * The same through guest code, as a game's engine asks: glGetString through its import of libGLESv2.so's, the host's
 * OpenGL ES the HP Elite x3's ANGLE (above). An app's library (libt_gpuname.so) is told "Adreno (TM) 530" by "Qualcomm"
 * and the host's version strings; one named as the WebView's Chromium is (libwebviewchromium_t.so, the same code) the
 * host's strings, as before. And the core's own call, from no guest library, is told as an app is.
 */
static void test_gpu_name_guest(const char *libdir)
{
    char *path = mg_sprintf("%s/libt_gpuname.so", libdir);
    mg_stat st;
    mg_lib *app, *web;
    const char *(*string)(u32);
    bool there = mg_path_stat(path, &st, NULL);
    free(path);
    say("guest library: glGetString's name of the graphics processor, an app's and the WebView's Chromium's");
    if (!there) {
        say("  (no libt_gpuname.so in %s: tools/build-guest.sh makes it)", libdir);
        return;
    }
    g_gpu_renderer = k_x3_angle;
    g_gpu_vendor = "Google Inc. (Qualcomm)";
    mg_gpu_forget();
    mg_egl_set_provider(gpu_host);
    app = mg_ld_load("libt_gpuname.so");
    web = mg_ld_load("libwebviewchromium_t.so");
    CHECK(app && web && mg_ld_init(app) && mg_ld_init(web));
    if (app) {
        const char *r = FN(app, const char *(*)(u32), "t_gl_string")(0x1F01), *v = FN(app, const char *(*)(u32), "t_gl_string")(0x1F00);
        CHECK(r && !strcmp(r, "Adreno (TM) 530") && v && !strcmp(v, "Qualcomm"));
        say("  an app's library is told \"%s\" by \"%s\"", r ? r : "(nothing)", v ? v : "(nothing)");
        CHECK(FN(app, const char *(*)(u32), "t_gl_string")(0x1F02) == k_x3_version);
        CHECK(FN(app, const char *(*)(u32), "t_gl_string")(0x8B8C) == k_x3_glsl);
    }
    if (web) {
        const char *r = FN(web, const char *(*)(u32), "t_gl_string")(0x1F01), *v = FN(web, const char *(*)(u32), "t_gl_string")(0x1F00);
        CHECK(r == k_x3_angle && v && !strcmp(v, "Google Inc. (Qualcomm)"));
        say("  the WebView's Chromium is told \"%s\" by \"%s\"", r ? r : "(nothing)", v ? v : "(nothing)");
    }
    /* (The core's own code, the tests' here, asks through what a guest is bound to: told as an app is.) */
    string = (const char *(*)(u32))mg_egl_resolve("glGetString");
    CHECK(string && !strcmp(string(0x1F01), "Adreno (TM) 530"));
    mg_egl_set_provider(NULL);
}

/*
 * OpenSL ES as Oboe 1.9 drives it from API 28 on (core/tests/guest/t_opensl_oboe_run says what each result is): the stream's
 * open, which needs the performance mode told back after Realize -- Spotify under ART, told API 28, gave its stream up there
 * and played nothing (0.1.0.934) -- and then a float player fed one buffer at a time from its callback, which the mix must
 * hear: its frames of 0.25 are counted as the mixer gives them out. And its Destroy in the middle of a callback, which waits
 * for it as Android's does.
 */
static volatile i32 g_sl_heard;
static void sl_heard_tap(void *user, const float *mix, int frames)
{
    int k, n = 0;
    (void)user;
    for (k = 0; k < frames; k++) n += mix[2 * k] > 0.24f && mix[2 * k] < 0.26f && mix[2 * k + 1] > 0.24f && mix[2 * k + 1] < 0.26f;
    mg_atomic_add(&g_sl_heard, n);
}

static void test_opensl_oboe(mg_lib *aa)
{
    int r[16];
    say("guest library: an OpenSL ES float player driven as Oboe drives it");
    mg_atomic_xchg(&g_sl_heard, 0);
    mg_audio_tap(sl_heard_tap, NULL);
    CHECK_INT(FN(aa, int (*)(int *), "t_opensl_oboe_run")(r), 1);
    mg_audio_tap(NULL, NULL);
    say("  %d callbacks of 192 frames in 300 ms, %d after the stop; %d frames of it heard", r[9], r[12], (int)g_sl_heard);
    CHECK_INT(r[0], 1);
    CHECK_INT(r[1], 0);
    CHECK_INT(r[2], 4);
    CHECK_INT(r[3], 3);
    CHECK_INT(r[4], 7);
    CHECK_INT(r[5], 2);
    CHECK_INT(r[6], 2);
    CHECK_INT(r[7], 0);
    CHECK_INT(r[8], 0);
    CHECK(r[9] >= 10);
    CHECK_INT(r[10], 0);
    CHECK_INT(r[11], 1);
    CHECK(r[12] <= 1);
    CHECK_INT(r[13], 0);
    /* Destroyed in the middle of its callback: it returns once the callback has (libwilhelm's wait), and none begins after. */
    CHECK_INT(r[14], 0);
    CHECK_INT(r[15], 0);
    /* (Most of 300 ms at 44.1 kHz, 13230 frames; the first chunk and the last may have some of it.) */
    CHECK(g_sl_heard >= 4410);
}

static void test_guest(const char *libdir, const char *scratch)
{
    mg_lib *basic, *dep;
    mg_ld_stats st;
    u64 images;
    char *system_dir = mg_sprintf("%s/system", libdir);
    mg_ld_add_search_dir(libdir);
    mg_fs_mount("/scratch", scratch);
    /* The system's libc.so, where tools/build-guest.sh built it, as an app's Android root has it: loaded before the first
       library, to which (and to every one after it) the C library's imports are bound (test_system_libc). */
    mg_ld_add_runtime_dir(system_dir);
    free(system_dir);
    mg_ld_system_libc();
    images = mg_ld_image_bytes();

    basic = mg_ld_load("libt_basic.so");
    CHECK(basic != NULL);
    if (!basic) return;
    /* Its segments, committed, in what the frames line says of the native libraries: at least a page, at most its extent. */
    CHECK(mg_ld_image_bytes() - images >= MG_PAGE && mg_ld_image_bytes() - images <= mg_ld_lib_extent(basic));
    CHECK(mg_ld_init(basic));
    mg_ld_get_stats(basic, &st);
    CHECK(st.tp_reads >= 4);                        /* the initial-exec TLS accesses */
#if MG_ARCH_ARM32
    CHECK(st.thumb_functions > 20 && st.arm_functions == 0);
    test_library(basic, "Thumb-2", scratch);
#else
    test_library(basic, MG_GUEST_ABI, scratch);
#endif

    /* Loaded first as an app asks with android_dlopen_ext: into a range it reserved; the PLT's tests below run on it there. */
    say("guest library: loaded into a range the app reserved (android_dlopen_ext, ANDROID_DLEXT_RESERVED_ADDRESS)");
    CHECK_INT(FN(basic, int (*)(void), "t_dlext")(), 7);
    dep = mg_ld_load("libt_dep.so");
    CHECK(dep != NULL);
    if (dep) {
        u32 before = mg_core_plt_rescues();
        say(MG_ARCH_ARM32 ? "guest library: calls through a rewritten PLT" : "guest library: calls through a PLT");
        CHECK(mg_ld_init(dep));
        mg_ld_get_stats(dep, &st);
#if MG_ARCH_ARM32
        CHECK_INT(st.plt_entries, 6);                  /* the five functions it calls, and mmap (d_map_shared) */
#endif
        CHECK_INT(FN(dep, int (*)(int, int), "d_add_twice")(1, 2), 5);
        CHECK_INT(FN(dep, int (*)(void), "d_bump")(), 6);
        {
            int *counter = FN(basic, int *(*)(void), "t_counter_ptr")();
            CHECK(counter && *counter == 6);
        }
        CHECK_INT(FN(dep, int (*)(void), "d_hello_len")(), 16);
        CHECK(near(mg_gd(FN(dep, gdouble (*)(gdouble, gfloat), "d_fmul")(mg_gdb(2.0), mg_gfb(3.0f))), 7.0));
        CHECK_INT(FN(dep, int (*)(void), "d_value")(), 0x1234);
        CHECK(FN(dep, void *(*)(void), "d_add_ptr")() == SYM(basic, "t_add"));
        CHECK_INT(FN(dep, int (*)(int), "d_spin")(2000000), 2000000);
#if MG_ARCH_ARM32
        say("  PLT entries rescued after an interrupt: %u", mg_core_plt_rescues() - before);
#else
        (void)before;
#endif
        test_process_copies(libdir, scratch, dep);
        test_shared_text(libdir, scratch);
        test_text_gap(libdir, scratch);
        test_linking_patch(libdir, scratch);
        test_unpack_in_place(libdir, scratch);
#if MG_ARCH_ARM32
        test_packed_by_init(libdir, scratch);
#endif
        test_tls_places_again();
        test_tls_dynamic();
    }

    CHECK(mg_ld_find_lib("libt_basic.so") == basic && mg_ld_lib_of(SYM(basic, "t_add")) == basic);
    CHECK(mg_ld_load("libc.so") == NULL && mg_ld_load("libnothere.so") == NULL);
    test_guest_kinds(libdir);
    test_unresolved_imports();
    test_weak_imports();
    test_dlopen_system_libs();
#if !MG_ARCH_ARM32
    test_cxx_exceptions(libdir);
#endif
#if MG_ARCH_X86_64 || MG_ARCH_X86
    test_unpacked_code(libdir);
#endif
    test_system_libc(libdir);
    test_gpu_name_guest(libdir);
#if MG_ARCH_ARM32
    test_small_pc_report(basic, "Thumb-2");
    test_refused_report(basic, true);
#endif

#if MG_ARCH_ARM32
    test_droidguard_syscall(basic);
    test_pristine_sites();
    test_pristine_tp_use();
    /* Both ISAs must return the shim pid (4242), never the host kernel's pid.
     * Literal r7 loads and a 4-byte-aligned guest sp reproduce Chromium's stub. */
    {
        const char *names[] = { "libt_svc.so", "libt_svc_arm.so" };
        int j;
        mg_patch_set_trap_svc(false);
        for (j = 0; j < 2; ++j) {
            mg_lib *svc = mg_ld_load(names[j]);
            CHECK(svc != NULL);
            if (svc) {
                int saved = *mg_errno_ptr();
                mg_ld_get_stats(svc, &st);
                /* The dead stub's svc: left in Thumb code, behind its branch; taken in ARM code, where every svc 0 is. */
                CHECK_INT(st.svc_sites, j == 0 ? 7 : 8);
                *mg_errno_ptr() = 123;
                CHECK_INT(FN(svc, int (*)(void), "t_svc_getpid")(), 4242);
                CHECK_INT(FN(svc, int (*)(void), "t_svc_literal")(), 4242);
                CHECK_INT(FN(svc, int (*)(void), "t_svc_unknown")(), -38);
                {
                    /* sysinfo by number, as Geekbench 5's own stub makes it: 0, and Linux's 32-bit struct sysinfo filled in
                       (totalram the 5th word, procs the low half of the 11th, mem_unit the 14th). */
                    u32 info[16];
                    memset(info, 0xEE, sizeof(info));
                    CHECK_INT(FN(svc, int (*)(void *), "t_svc_sysinfo")(info), 0);
                    CHECK(info[4] != 0 && info[4] != 0xEEEEEEEEu);
                    CHECK_INT((int)(info[10] & 0xFFFF), 1);
                    CHECK_INT((int)info[13], 1);
                }
                /* An svc whose number was set two instructions back (Chromium's syscall()). */
                CHECK_INT(FN(svc, int (*)(void), "t_svc_far_number")(), 4242);
                CHECK_INT(FN(svc, int (*)(void), "t_svc_dead_stub")(), 7);
                {
                    /* Read-only data in the executable segment: words that look like svc stay as the file has them. */
                    const u32 *data = (const u32 *)SYM(svc, "t_svc_rodata");
                    CHECK(data && data[0] == 0xEF000000u && data[1] == 0xDF002714u);
                }
                if (j == 0) {
                    /* As the file has it: libmetasec_ov.so sums such code, and ends the process when it has changed. */
                    const u8 *stub = (const u8 *)((mg_addr)SYM(svc, "t_svc_dead_stub") & ~(mg_addr)1);
                    bool kept = false;
                    int k;
                    for (k = 0; k < 16; k += 2) kept |= mg_rd16(stub + k) == 0xDF00;
                    CHECK(kept);
                }
                CHECK_INT(FN(svc, int (*)(void *, unsigned), "t_svc_cacheflush")(SYM(svc, "t_svc_getpid"), 2), 0);
                /* compiler-rt's __clear_cache, whose number is finished by movt: patched too, and it succeeds. */
                CHECK_INT(FN(svc, int (*)(void *, unsigned), "t_svc_clear_cache")(SYM(svc, "t_svc_getpid"), 2), 0);
                CHECK_INT(*mg_errno_ptr(), 123);
                *mg_errno_ptr() = saved;
                {
                    /*
                     * The library's code copied, our traps and all, into memory mapped read, write and execute, and run there,
                     * as a packer's stub runs a copy of itself (APKPure's libapi_cfas.so, issues #41 and #97): each trap is
                     * answered as the one it is a copy of. The first one found has every other of the library found at the
                     * same distance: the copy's t_svc_literal answers with the original's bytes no longer alike.
                     */
                    typedef void *(*mmap_fn)(void *, size_t, int, int, int, long);
                    typedef int (*munmap_fn)(void *, size_t);
                    mmap_fn mmap_ = (mmap_fn)mg_bionic_find("mmap");
                    munmap_fn munmap_ = (munmap_fn)mg_bionic_find("munmap");
                    const u8 *a = (const u8 *)((mg_addr)SYM(svc, "t_svc_getpid") & ~(mg_addr)1);
                    const u8 *b = (const u8 *)((mg_addr)SYM(svc, "t_svc_literal") & ~(mg_addr)1);
                    const u8 *lo = (a < b ? a : b) - 32, *hi = (a < b ? b : a) + 64;
                    u8 *mem = mmap_ ? (u8 *)mmap_(NULL, 0x10000, 7, 0x22, -1, 0) : NULL;
                    CHECK(mmap_ && munmap_ && mem && mem != (u8 *)-1 && hi - lo < 0x8000);
                    if (mmap_ && munmap_ && mem && mem != (u8 *)-1 && hi - lo < 0x8000) {
                        u8 *copy = mem + 0x120, *lit = copy + (b - lo), *page = (u8 *)MG_ALIGN_DOWN((mg_addr)(b - 2), (mg_addr)MG_PAGE);
                        u32 thumb = j == 0 ? 1u : 0u;
                        int k, trap = -1;
                        u8 was = 0;
                        memcpy(copy, lo, (size_t)(hi - lo));
                        mg_icache_flush(copy, (size_t)(hi - lo));
                        CHECK_INT(MG_GFN(int (*)(void), (mg_addr)(copy + (a - lo)) | thumb)(), 4242);
                        /* (A byte before the original t_svc_literal's trap changed, and put back after.) */
                        for (k = 0; k < 16 && trap < 0; k += 2)
                            if (j == 0 ? mg_rd16(b + k) == 0xDEA6 : mg_rd32(b + k) == 0xE7F00AF6u) trap = k;
                        CHECK(trap > 0);
                        if (trap > 0 && mg_mem_protect(page, 2 * MG_PAGE, MG_PROT_RWX)) {
                            was = b[trap - 1];
                            ((u8 *)b)[trap - 1] ^= 0x10;
                            CHECK_INT(MG_GFN(int (*)(void), (mg_addr)lit | thumb)(), 4242);
                            ((u8 *)b)[trap - 1] = was;
                            mg_mem_protect(page, 2 * MG_PAGE, MG_PROT_RX);
                        }
                        /*
                         * And a copy made where no recorded trap's surroundings are alike any more (Siralim Ultimate's
                         * cacheflush, run after its stub had mapped over the library, report #163): t_svc_getpid copied
                         * alone, the original's byte before its trap changed, is answered by the number set before it.
                         */
                        {
                            const u8 *apage = (const u8 *)MG_ALIGN_DOWN((mg_addr)(a - 32), (mg_addr)MG_PAGE);
                            u8 *alone = mem + 0x8000;
                            int at = -1;
                            for (k = 0; k < 16 && at < 0; k += 2)
                                if (j == 0 ? mg_rd16(a + k) == 0xDEA6 : mg_rd32(a + k) == 0xE7F00AF6u) at = k;
                            CHECK(at > 0);
                            memcpy(alone, a - 32, 64);
                            mg_icache_flush(alone, 64);
                            if (at > 0 && mg_mem_protect((void *)apage, 2 * MG_PAGE, MG_PROT_RWX)) {
                                was = a[at - 1];
                                ((u8 *)a)[at - 1] ^= 0x10;
                                CHECK_INT(MG_GFN(int (*)(void), (mg_addr)(alone + 32) | thumb)(), 4242);
                                ((u8 *)a)[at - 1] = was;
                                mg_mem_protect((void *)apage, 2 * MG_PAGE, MG_PROT_RX);
                            }
                        }
                        munmap_(mem, 0x10000);
                    }
                }
            }
        }
    }
    /* Diagnostic mode still stops, and is not accepted as a dispatch trap. */
    {
        mg_lib *svc;
        const u8 *fn;
        bool trapped = false, left = false;
        int k;
        mg_patch_set_trap_svc(true);
        svc = mg_ld_load("libt_svc_diag.so");
        mg_patch_set_trap_svc(false);
        CHECK(svc != NULL);
        if (svc) {
            mg_addr target;
            mg_ld_get_stats(svc, &st);
            CHECK_INT(st.svc_sites, 7);
            fn = (const u8 *)((mg_addr)SYM(svc, "t_svc_getpid") & ~(mg_addr)1);
            for (k = 0; k < 16; k += 2) {
                trapped |= mg_rd16(fn + k) == 0xDEA5;
                left |= mg_rd16(fn + k) == 0xDF00;
                CHECK(!mg_patch_svc_target((mg_addr)(fn + k), &target));
            }
            CHECK(trapped && !left);
        }
    }
#elif MG_ARCH_ARM64
    /*
     * ARM64's svc 0 of a library's own, led out to the core through pieces of its island (arm64/mg_patch_arm64.c), not a
     * trap: on Windows a trap is an exception on the guest's stack, dispatched by ntdll's code (GitHub issue 4). What each
     * call must come to is in core/tests/guest/t_svc.c: results, errno, every register but x0 as the kernel keeps them,
     * a signal's handler with a call of its own inside one, goroutines' stacks, and the piece's trap where a thread has
     * no stack for system calls. Counted: 1310 led out (5 + 1 + 2 + 100 + 4 * 300 + 2), the 500 on goroutines' stacks and
     * the signal let through on one made on the threads' stacks for system calls; the trap's call is not counted.
     */
    {
        mg_lib *svc;
        mg_patch_set_trap_svc(false);
        svc = mg_ld_load("libt_svc.so");
        CHECK(svc != NULL);
        if (svc) {
            int saved = *mg_errno_ptr();
            u32 made0 = 0, on0 = 0, made = 0, on = 0;
            say("guest library: ARM64's svc led out to the core");
            mg_ld_get_stats(svc, &st);
            CHECK_INT(st.svc_sites, 3);
            CHECK_INT(st.svc_led_out, 3);
            /* The writes of x18 the loader counts and says (Windows' TEB): t_svc64_x18_writer's ten, never run, and not
               the two words of data after them that read as two more (its mapping symbols say they are data: twelve
               without them); none in the code clang makes for Android, which keeps x18 (libt_basic.so). */
            CHECK_INT(st.x18_writes, 10);
            {
                mg_ld_stats b;
                mg_ld_get_stats(basic, &b);
                CHECK_INT(b.x18_writes, 0);
            }
            /*
             * The reads of CTR_EL0, the cache's type, which Windows refuses in user mode (Telegram's WebView ended on V8's,
             * GitHub issue 4): t_svc64_ctr's and t_svc64_flush's two (one into xzr) made MG_ARM64_CTR_EL0's, and the flush
             * steps by the 64-byte lines it says. And what the fault handler does for one it finds (mg_patch_sys_emulate):
             * the read, the data cache's cleans and the instruction cache's invalidation by address, nothing else.
             */
            CHECK_INT(st.ctr_reads, 3);
            CHECK(FN(svc, u64 (*)(void), "t_svc64_ctr")() == MG_ARM64_CTR_EL0);
            {
                static u8 code[300];
                CHECK(FN(svc, u64 (*)(void *, long), "t_svc64_flush")(code + 7, 250) == ((u64)64 << 32 | 64));
            }
            {
                mg_addr regs[33];
                static u8 line[128];
                memset(regs, 0, sizeof(regs));
                regs[3] = (mg_addr)(line + 70);
                CHECK(mg_patch_sys_emulate(0xD53B0020u | 5u, regs) && regs[5] == MG_ARM64_CTR_EL0);          /* mrs x5, ctr_el0 */
                CHECK(mg_patch_sys_emulate(0xD53B0020u | 31u, regs));                                        /* mrs xzr, ctr_el0 */
                CHECK(mg_patch_sys_emulate(0xD50B7E20u | 3u, regs) && mg_patch_sys_emulate(0xD50B7B20u | 3u, regs) &&
                      mg_patch_sys_emulate(0xD50B7A20u | 3u, regs));                                         /* dc civac, cvau, cvac */
                CHECK(mg_patch_sys_emulate(0xD50B7520u | 3u, regs) && regs[3] == (mg_addr)(line + 70));      /* ic ivau, x3 */
                CHECK(!mg_patch_sys_emulate(0xD50B7420u | 3u, regs));                                        /* dc zva: memory zeroed, not this */
                CHECK(!mg_patch_sys_emulate(0xD5380000u | 1u, regs) && regs[1] == 0);                        /* mrs x1, midr_el1 */
                CHECK(!mg_patch_sys_emulate(0xD53BD040u | 1u, regs));                                        /* mrs x1, tpidr_el0 */
                CHECK(!mg_patch_sys_emulate(0xD503201Fu, regs));                                             /* nop */
            }
            *mg_errno_ptr() = 123;
            mg_core_svc_calls(&made0, &on0);
            CHECK_INT(FN(svc, long (*)(void), "t_svc64_results")(), 0);
            CHECK_INT(FN(svc, long (*)(void), "t_svc64_regs")(), 0);
            CHECK_INT(FN(svc, long (*)(void), "t_svc64_signal")(), 0);
            CHECK_INT(FN(svc, long (*)(void), "t_svc64_stacks")(), 0);
            CHECK_INT(FN(svc, long (*)(void), "t_svc64_fallback")(), 0);
            mg_core_svc_calls(&made, &on);
            say("  %u calls led out, %u of them on a stack for system calls", made - made0, on - on0);
            CHECK(made - made0 == 1310 && on - on0 >= 501 && on - on0 < made - made0);
            CHECK_INT(*mg_errno_ptr(), 123);
            *mg_errno_ptr() = saved;
        }
    }
    /* The flag trap-svc: every site a trap that is not answered (UDF 0xa5), none led out, none a dispatch trap. */
    {
        mg_lib *svc;
        mg_patch_set_trap_svc(true);
        svc = mg_ld_load("libt_svc_diag.so");
        mg_patch_set_trap_svc(false);
        CHECK(svc != NULL);
        if (svc) {
            const u8 *fn = (const u8 *)SYM(svc, "t_svc64_call");
            bool trapped = false, left = false;
            mg_addr target;
            int k;
            mg_ld_get_stats(svc, &st);
            CHECK_INT(st.svc_sites, 3);
            CHECK_INT(st.svc_led_out, 0);
            CHECK_INT(st.x18_writes, 10);
            CHECK(fn != NULL);
            for (k = 0; fn && k < 36; k += 4) {
                trapped |= mg_rd32(fn + k) == 0x000000A5u;
                left |= mg_rd32(fn + k) == 0xD4000001u;
                CHECK(!mg_patch_svc_target((mg_addr)(fn + k), &target));
            }
            CHECK(trapped && !left);
        }
    }
#endif

    /*
     * AAudio as Spotify's core uses it (core/tests/guest/t_aaudio.c says what each result is): libaaudio.so opened by name and
     * its functions looked up; a stream fed by its callback on the mixer's thread, one written to, which takes a second of
     * sound in about a second, and the streams that are refused. The mixer has no output here and keeps time by itself.
     */
    {
        mg_lib *aa = mg_ld_load("libt_aaudio.so");
        int r[20];
        CHECK(aa != NULL);
        if (aa && mg_ld_init(aa)) {
            say("guest library: AAudio streams over the mixer");
            CHECK_INT(FN(aa, int (*)(int *), "t_aaudio_run")(r), 1);
            say("  %d callbacks of %d frames in 300 ms, %d after the stop; a second written in %d ms", r[5], r[2], r[10], r[12]);
            CHECK_INT(r[0], 1);
            CHECK_INT(r[1], 0);
            CHECK_INT(r[2], 480);
            CHECK_INT(r[3], 480002);
            CHECK_INT(r[4], 4);
            CHECK(r[5] >= 10);
            CHECK_INT(r[6], 0);
            CHECK_INT(r[7], 1);
            CHECK_INT(r[8], 0);
            CHECK_INT(r[9], 10);
            CHECK(r[10] <= 1);
            CHECK_INT(r[11], 22050);
            CHECK(r[12] >= 700 && r[12] <= 3000);
            CHECK_INT(r[13], 0);
            CHECK_INT(r[14], -889);
            CHECK_INT(r[15], -883);
            CHECK_INT(r[16], 10);
            CHECK_INT(r[17], 3);
            CHECK_INT(r[18], 0);
            CHECK_INT(r[19], 1);
            test_opensl_oboe(aa);
        }
    }
#if !MG_ARCH_X86
    test_go_stack();
#endif
#if MG_ARCH_ARM32
    test_go_far();
    test_tp_trapped();
#endif
    test_go_reserve();
#if MG_ARCH_ARM64
    test_virtual_x18();
#endif
}

#if MG_ARCH_ARM32
/*
 * The same library built in ARM mode, run as it is. Last of all: on a host
 * that does not keep a thread in ARM state this is where the process ends,
 * and everything else has been said by then. When the probe has already found
 * that out (mg_core_arm_state), it is not attempted.
 */
static void test_guest_arm(const char *scratch)
{
    mg_lib *arm;
    mg_ld_stats st;
    int state = mg_core_arm_state();
    if (state < 0) {
        say("guest library: ARM mode -- not run: the probe found that this device does not keep a thread in ARM state");
        return;
    }
    if (state == 0) say("(the probe has not been run here: if the log ends in the next section, ARM-mode code does not survive on this device)");
    arm = mg_ld_load("libt_basic_arm.so");
    CHECK(arm != NULL);
    if (arm) {
        CHECK(mg_ld_init(arm));
        mg_ld_get_stats(arm, &st);
        CHECK(st.arm_functions > 20);
        test_library(arm, "ARM mode, packed relocations", scratch);
        test_small_pc_report(arm, "ARM mode");
        test_refused_report(arm, false);
        test_swp(arm);
    }
}

/* The mechanisms the port rests on, tried directly. */
static void test_mechanisms(void)
{
    u32 before = mg_core_plt_rescues();
    void *entry = mg_stub(MG_STUB_ARM_ONCE_ENTRY);
    say("mechanisms");
    /* One ARM instruction and back, as a rewritten PLT entry is. */
    CHECK_INT(((int (*)(int))mg_stub(MG_STUB_ARM_ONCE))(41), 42);
    /* The same four bytes entered in Thumb state -- what Windows does to a thread interrupted there -- must fault and be rescued. */
    CHECK_INT(((int (*)(int))((mg_addr)entry | 1u))(7), 7);
    CHECK_INT(mg_core_plt_rescues() - before, 1);
}

/*
 * A thread stopped and resumed while it runs ARM-mode code, as the collector stops every thread of the runtime's
 * (mg_thread_suspend, its registers read, mg_thread_resume; the context is never written back). docs/ARCHITECTURE.md ("ARM
 * mode") says why it is asked: Windows on ARM is Thumb-2 only, and a thread whose context the kernel rebuilt could come
 * back in Thumb state, where ARM code is nonsense -- and real apps' libraries have hundreds of ARM-mode functions. The
 * thread counts in ARM state (mg_stub_arm_count), each turn depending on the one before. Stopped and resumed three thousand
 * times, it must go on counting and return when told; the registers read while it was stopped in the loop must say ARM
 * state. On a device that lost the state the thread would run off and the process end here, at this test's line.
 */
typedef struct arm_count_job {
    volatile u32 words[2];
    volatile u32 result;
    volatile i32 done;
} arm_count_job;

static void arm_count_main(void *p)
{
    arm_count_job *j = (arm_count_job *)p;
    j->result = ((u32 (*)(volatile u32 *))mg_stub(MG_STUB_ARM_COUNT))(j->words);
    mg_atomic_xchg(&j->done, 1);
}

static void test_suspend_arm(void)
{
    static arm_count_job job;
    mg_addr code = (mg_addr)mg_stub(MG_STUB_ARM_COUNT) & ~(mg_addr)1;
    mg_thread_regs regs;
    mg_thread *t;
    int i, stopped = 0, in_loop = 0, arm_state = 0, thumb_state = 0, still = 0;
    u32 seen;
    say("suspending a thread in ARM state");
    memset((void *)&job, 0, sizeof(job));
    t = mg_thread_start(arm_count_main, (void *)&job, 0, "arm-count");
    CHECK(t != NULL);
    if (!t) return;
    while (job.words[0] == 0 && !job.done) mg_thread_yield();
    seen = job.words[0];
    for (i = 0; i < 3000 && !job.done; i++) {
        if (!mg_thread_suspend(t, &regs)) continue;
        stopped++;
        /* Stopped inside the loop's instructions (from its first ARM one, past the bx pc that enters it): what state it says. */
        if ((regs.pc & ~(mg_addr)1) >= code + 4 && (regs.pc & ~(mg_addr)1) < code + 0x24) {
            in_loop++;
            if ((regs.flags & 0x20u) || (regs.pc & 1u)) thumb_state++;
            else arm_state++;
        }
        mg_thread_resume(t);
        if (i % 100 == 99) {
            /* It goes on: the count moves between one stop and the next hundredth. */
            u64 until = mg_time_monotonic_ns() + 200000000ull;
            while (job.words[0] == seen && !job.done && mg_time_monotonic_ns() < until) mg_thread_yield();
            if (job.words[0] == seen) still++;
            seen = job.words[0];
        }
    }
    job.words[1] = 1;
    mg_thread_join(t);
    say("  stopped %d times, %d of them in the ARM loop (%d said ARM state, %d Thumb state); the count reached %u", stopped, in_loop, arm_state,
        thumb_state, (unsigned)job.result);
    CHECK_INT(stopped, 3000);
    CHECK(in_loop > stopped / 2);
    CHECK_INT(thumb_state, 0);
    CHECK_INT(still, 0);
    CHECK(job.done && job.result >= seen);
}
#else
/*
 * The same library with packed relocations (Android's APS2 and RELR) and GNU hash only, its thread-local variables
 * found through __tls_get_addr (global-dynamic): the loader's paths libt_basic_arm.so takes on 32-bit ARM, on this ABI's
 * relocations (tools/build-guest.sh). Last, as that one is.
 */
static void test_guest_packed(const char *scratch)
{
    mg_lib *packed = mg_ld_load("libt_basic_packed.so");
    CHECK(packed != NULL);
    if (packed) {
        CHECK(mg_ld_init(packed));
        test_library(packed, "packed relocations, global-dynamic TLS", scratch);
    }
}
#endif

#include "mg_tests_app.inc"

#endif /* MG_GUEST_CODE */

/*
 * The Dalvik runtime's tests (mg_dvm_tests.c). They start the runtime, which
 * from then on is part of the Java world native code sees: so they come after
 * everything that tests that world as it is without one.
 */
static const char *g_dvm_fixtures, *g_dvm_apk, *g_dvm_android;
static int g_dvm_trace;

void mg_tests_set_dvm_android(const char *root) { g_dvm_android = root; }

#if MG_HOST_ARM32 && !defined(_WIN32)
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../src/elf/mg_elf.h"

typedef struct oom_text {
    mg_addr lo, hi;
} oom_text;

static int oom_text_of(mg_addr bias, const char *name, const void *phdr, unsigned phnum, void *user)
{
    oom_text *t = (oom_text *)user;
    const Elf32_Phdr *ph = (const Elf32_Phdr *)phdr;
    unsigned i;
    if (!name || !strstr(name, "libwebviewchromium.so")) return 0;
    for (i = 0; i < phnum; i++) {
        if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X)) {
            t->lo = bias + ph[i].p_vaddr;
            t->hi = t->lo + ph[i].p_memsz;
            return 1;
        }
    }
    return 0;
}

static void oom_call(void *fn)
{
    ((void (*)(size_t))fn)(123456789u);
}

/* The child of test_chromium_oom_end: the WebView's library loaded, its TerminateBecauseOutOfMemory called. Never returns. */
static void oom_child(const char *apk)
{
    oom_text text = { 0, 0 };
    mg_addr pc, f = 0, call;
    const u16 *h;
    mg_thread *t;
    if (!mg_ld_add_apk(apk) || !mg_ld_load("libwebviewchromium.so")) {
        fprintf(stderr, "oom: the WebView's library did not load\n");
        _exit(3);
    }
    mg_ld_iterate(oom_text_of, &text);
    for (pc = (text.lo + 1) & ~(mg_addr)1; pc + 4 <= text.hi; pc += 2) {
        h = (const u16 *)pc;
        if (h[0] == 0xbe00 && h[1] == 0xde00 && mg_chromium_oom_global(pc + 2)) {
            f = pc - 16;
            break;
        }
    }
    if (!f) {
        fprintf(stderr, "oom: no OnNoMemoryInternal in the library\n");
        _exit(3);
    }
    /* TerminateBecauseOutOfMemory follows it and its literal: a bl to it. Else the function itself is called. */
    call = f;
    h = (const u16 *)(f + 0x18);
    if ((h[0] & 0xf800) == 0xf000 && (h[1] & 0xd000) == 0xd000) {
        u32 s = (h[0] >> 10) & 1, j1 = (h[1] >> 13) & 1, j2 = (h[1] >> 11) & 1;
        i32 off = (i32)((s << 24) | ((1 - (j1 ^ s)) << 23) | ((1 - (j2 ^ s)) << 22) | ((u32)(h[0] & 0x3ff) << 12) | ((u32)(h[1] & 0x7ff) << 1));
        if (s) off -= 1 << 25;
        if (f + 0x18 + 4 + (mg_addr)(intptr_t)off == f) call = f + 0x18;
    }
    fprintf(stderr, "oom: calling %s at +0x%x\n", call == f ? "OnNoMemoryInternal" : "TerminateBecauseOutOfMemory",
            (unsigned)(call - (mg_addr)mg_ld_lib_base(mg_ld_find_lib("libwebviewchromium.so"))));
    /* On a thread that has run no Android code: its fault is reported, and then the process ends, as the signal ends it. */
    t = mg_thread_start(oom_call, (void *)(call | 1), 0, "oom");
    if (t) mg_thread_join(t);
    fprintf(stderr, "oom: it returned\n");
    _exit(4);
}

/*
 * Under qemu, with the Android root that carries the WebView: its library's TerminateBecauseOutOfMemory, called for 123456789
 * bytes in a child process, ends that process with a fault whose report says so (mg_core.c). The real code, the real trap,
 * the report as the phone prints it.
 */
static void test_chromium_oom_end(void)
{
    char *apk;
    static char out[65536], drop[4096];
    size_t got = 0;
    int fds[2], status = 0;
    pid_t pid;
    u64 until;
    const char *line;
    mg_stat st;
    int err = 0;
    if (!g_dvm_android || !g_dvm_android[0]) {
        say("(Chromium's end out of memory is not tried: no Android root, --dvm-android)");
        return;
    }
    apk = mg_sprintf("%s/app/webview/webview.apk", g_dvm_android);
    if (!mg_path_stat(apk, &st, &err)) {
        say("(Chromium's end out of memory is not tried: no %s)", apk);
        free(apk);
        return;
    }
    say("Chromium's end out of memory: the WebView's TerminateBecauseOutOfMemory(123456789), in a child process");
    CHECK(pipe(fds) == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        oom_child(apk);
    }
    close(fds[1]);
    CHECK(pid > 0);
    until = mg_time_monotonic_ns() + 300000000000ull;
    while (pid > 0) {
        struct pollfd pfd;
        ssize_t n;
        pfd.fd = fds[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (mg_time_monotonic_ns() > until) {
            say("  the child did not end in 300 s");
            kill(pid, SIGKILL);
            break;
        }
        if (poll(&pfd, 1, 1000) <= 0) continue;
        /* (What does not fit is read and dropped: the report comes first, the trace after it.) */
        n = read(fds[0], got < sizeof(out) - 1 ? out + got : drop, got < sizeof(out) - 1 ? sizeof(out) - 1 - got : sizeof(drop));
        if (n <= 0) break;
        if (got < sizeof(out) - 1) got += (size_t)n;
    }
    out[got] = 0;
    close(fds[0]);
    if (pid > 0) waitpid(pid, &status, 0);
    CHECK(pid > 0 && WIFSIGNALED(status));
    line = strstr(out, "oom: ");
    if (line) say("  %.*s", (int)strcspn(line, "\n"), line);
    line = strstr(out, "fault: ");
    if (line) say("  %.*s", (int)strcspn(line, "\n"), line);
    line = strstr(out, "Chromium ran out of memory");
    CHECK(line && !strncmp(line, "Chromium ran out of memory asking for 123456789 bytes (117 MB)", 61));
    say("  the report: %.*s", line ? (int)strcspn(line, "\n") : 4, line ? line : "none");
    free(apk);
}
#endif

void mg_tests_set_dvm(const char *fixtures, const char *apk, int trace)
{
    g_dvm_fixtures = fixtures;
    g_dvm_apk = apk;
    g_dvm_trace = trace;
}

/*
 * The Probe's TPM step (host/mg_tpm_probe.c) on this machine, as megler_probe runs it: on Windows it says what TPM Base
 * Services and the Platform Crypto Provider answer, makes its keys and deletes them, and its last line says every key it
 * made is gone -- a probe that left a key in the TPM's store of a phone would leave it there for good; elsewhere one line
 * says it is Windows' alone. No line carries a run of 64 hex digits or more: no key, hash or id is written. On a PC with
 * a TPM it takes some seconds; the test program asks for it (mg_tests_set_tpm), the phone's Self-test leaves the TPM to
 * the Probe.
 */
static int g_tpm_wanted;

void mg_tests_set_tpm(int on) { g_tpm_wanted = on; }

typedef struct tpm_seen {
    int lines, long_hex, done, made, gone, left, windows_alone;
} tpm_seen;

static MG_HOSTCB void tpm_line_seen(const char *text, void *user)
{
    tpm_seen *t = (tpm_seen *)user;
    const char *p, *at;
    int run = 0;
    t->lines++;
    say("  %s", text);
    for (p = text; *p; p++) {
        run = ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) ? run + 1 : 0;
        if (run == 64) t->long_hex++;
    }
    if (!strcmp(text, "tpm: the TPM's probe is Windows' alone")) t->windows_alone = 1;
    if (!strncmp(text, "tpm: done in ", 13) && (at = strstr(text, " ms: ")) != NULL) {
        t->done = 1;
        t->made = atoi(at + 5);
        at = strstr(at, " made, ");
        t->gone = at ? atoi(at + 7) : -1;
        t->left = strstr(text, "LEFT BEHIND") != NULL;
    }
}

static void test_tpm_probe(const char *scratch)
{
    tpm_seen seen;
    if (!g_tpm_wanted) return;
    say("the Probe's TPM step: what Windows says of the TPM, keys made, attested and deleted, nobody asked");
    memset(&seen, 0, sizeof(seen));
    mg_host_tpm_probe(scratch, tpm_line_seen, &seen);
#if MG_HOST_WINDOWS
    CHECK(seen.lines >= 3);
    CHECK(seen.done);
    CHECK_INT(seen.gone, seen.made);
    CHECK(!seen.left);
#else
    CHECK_INT(seen.lines, 1);
    CHECK(seen.windows_alone);
#endif
    CHECK_INT(seen.long_hex, 0);
}

/* A path beside a folder: its last part replaced (not ".." on the end, which not every way of opening a file here resolves). */
static char *beside_folder(const char *dir, const char *name)
{
    char *parent = mg_strdup(dir), *out;
    size_t n = strlen(parent);
    while (n && (parent[n - 1] == '/' || parent[n - 1] == '\\')) parent[--n] = 0;
    while (n && parent[n - 1] != '/' && parent[n - 1] != '\\') n--;
    parent[n] = 0;
    out = mg_sprintf("%s%s", n ? parent : "./", name);
    free(parent);
    return out;
}

static void test_dvm(const char *libdir, const char *scratch, bool guest_code)
{
    mg_dvm_test_config config;
    char *beside = !g_dvm_fixtures && libdir ? mg_sprintf("%s/dvm", libdir) : NULL;
    /* The Android root: in the app's package it is the folder `android` beside the one the guest libraries are in. */
    char *android = !g_dvm_android && libdir ? beside_folder(libdir, "android/framework/core-oj.dex") : NULL;
    char *java_scratch = mg_sprintf("%s/java", scratch);
    mg_stat st;
    int checks = 0;
    if (!g_dvm_fixtures && !beside) {
        say("(no folder of DEX fixtures was named: the Dalvik runtime's tests are skipped)");
        return;
    }
    memset(&config, 0, sizeof(config));
    config.fixtures = g_dvm_fixtures ? g_dvm_fixtures : beside;
    config.apk = g_dvm_apk;
    config.guest_dir = guest_code ? libdir : NULL;
    config.trace = g_dvm_trace;
    config.scratch = java_scratch;
    /* Android's libcore, where it has been put beside the guest libraries (the app's package) or named. */
    if (g_dvm_android && g_dvm_android[0]) config.android_root = g_dvm_android;
    else if (android && mg_path_stat(android, &st, NULL)) {
        android[strlen(android) - strlen("/framework/core-oj.dex")] = 0;
        config.android_root = android;
    }
    g_failed += mg_dvm_tests_run(&config, g_sink, g_sink_user, &checks);
    g_checks += checks;
    /* megler.Gfx's native methods make their arrays and strings with the runtime, which is running from here on. */
    checks = 0;
    mg_gfx_natives_tests_set_scratch(scratch);
    g_failed += mg_gfx_natives_tests_run(g_sink, g_sink_user, &checks);
    g_checks += checks;
    /* And OpenGL ES's natives, likewise, with the stand-in that draws in ANGLE's place (and the guest libraries, for the tests that draw from guest code). */
    checks = 0;
    mg_gl_tests_set_guest_dir(guest_code ? libdir : NULL);
    g_failed += mg_gl_natives_tests_run(g_sink, g_sink_user, &checks);
    g_checks += checks;
    free(android);
    free(java_scratch);
    free(beside);
}

/*
 * SQLite as the core has it (sqlite/mg_sqlite.c): its files through the host
 * layer, its locks kept in the process and on the file for other processes,
 * its mutexes the host's. On every host,
 * since the file layer under it is each host's own. Where the core was built
 * without SQLite this says so and checks only that it knows.
 */
#if defined(MG_HAVE_SQLITE) && MG_HAVE_SQLITE
static int sq_int(sqlite3 *db, const char *sql)
{
    sqlite3_stmt *st = NULL;
    int v = -999;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return v;
}

/* A thread that counts the test's table through a connection of its own, and says when it has. */
typedef struct sq_reader {
    const char *path;
    volatile i32 done;
    int count;
} sq_reader;

static MG_HOSTCB void sq_reader_main(void *arg)
{
    sq_reader *r = (sq_reader *)arg;
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(r->path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) r->count = sq_int(db, "SELECT count(*) FROM t");
    sqlite3_close(db);
    r->done = 1;
}

int mg_tests_sqlite_hold(const char *db, const char *flag)
{
    sqlite3 *h = NULL;
    mg_stat st;
    int tries, rc;
    if (!mg_sqlite_start() || sqlite3_open_v2(db, &h, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) return 1;
    rc = sqlite3_exec(h, "BEGIN IMMEDIATE; INSERT INTO t(name) VALUES('held');", NULL, NULL, NULL);
    if (rc == SQLITE_OK && !mg_file_write_all(flag, "held", 4)) rc = SQLITE_IOERR;
    for (tries = 0; rc == SQLITE_OK && tries < 6000 && mg_path_stat(flag, &st, NULL); tries++) mg_sleep_ns(10000000ull);
    if (rc == SQLITE_OK) rc = sqlite3_exec(h, "ROLLBACK", NULL, NULL, NULL);
    if (rc == SQLITE_OK && sq_int(h, "SELECT count(*) FROM t WHERE name = 'held'") != 0) rc = SQLITE_CORRUPT;
    sqlite3_close(h);
    return rc == SQLITE_OK ? 0 : 1;
}

static void test_sqlite(const char *scratch)
{
    char *path = mg_sprintf("%s/sqlite-test.db", scratch), *journal = mg_sprintf("%s/sqlite-test.db-journal", scratch);
    sqlite3 *a = NULL, *b = NULL, *m = NULL;
    sqlite3_stmt *st = NULL;
    mg_stat fs;
    say("SQLite %s, compiled into the core, on the host layer's files", sqlite3_libversion());
    CHECK(mg_sqlite_available() && mg_sqlite_start() && mg_sqlite_start());
    CHECK(sqlite3_vfs_find(NULL) && !strcmp(sqlite3_vfs_find(NULL)->zName, "megler") && sqlite3_threadsafe() == 1);
    mg_path_remove(path, NULL);
    mg_path_remove(journal, NULL);
    /* A database that is not there is not made unless asked. */
    CHECK(sqlite3_open_v2(path, &a, SQLITE_OPEN_READWRITE, NULL) == SQLITE_CANTOPEN);
    sqlite3_close(a);
    a = NULL;
    CHECK_INT(sqlite3_open_v2(path, &a, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_exec(a, "CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, v REAL); INSERT INTO t(name, v) VALUES('one', 1.5), ('two', 2.5), ('three', 3.5);", NULL, NULL, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_changes(a), 3);
    CHECK(sqlite3_last_insert_rowid(a) == 3);
    /* It is a file of the host's, with SQLite's header, and no journal is left beside it. */
    CHECK(mg_path_stat(path, &fs, NULL) && fs.size >= 1024 && !mg_path_stat(journal, &fs, NULL));
    {
        size_t n = 0;
        u8 *head = mg_file_read_all(path, &n);
        CHECK(head && n >= 16 && !memcmp(head, "SQLite format 3", 16));
        free(head);
    }
    /* A statement with an argument, stepped. */
    CHECK_INT(sqlite3_prepare_v2(a, "SELECT name, v FROM t WHERE v > ?1 ORDER BY id", -1, &st, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_bind_double(st, 1, 2.0), SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW && !strcmp((const char *)sqlite3_column_text(st, 0), "two") && sqlite3_column_double(st, 1) == 2.5);
    CHECK(sqlite3_step(st) == SQLITE_ROW && !strcmp((const char *)sqlite3_column_text(st, 0), "three") && sqlite3_step(st) == SQLITE_DONE);
    sqlite3_finalize(st);
    /* A transaction rolled back: its journal is there while it is open and gone after, and so is what it did. */
    CHECK_INT(sqlite3_exec(a, "BEGIN; DELETE FROM t WHERE id > 1;", NULL, NULL, NULL), SQLITE_OK);
    CHECK(sq_int(a, "SELECT count(*) FROM t") == 1 && mg_path_stat(journal, &fs, NULL));
    CHECK_INT(sqlite3_exec(a, "ROLLBACK", NULL, NULL, NULL), SQLITE_OK);
    CHECK(sq_int(a, "SELECT count(*) FROM t") == 3 && !mg_path_stat(journal, &fs, NULL));
    /* A second connection to the same file: it reads beside a writer that has not written yet, cannot write while that one means to, and can after. */
    CHECK_INT(sqlite3_open_v2(path, &b, SQLITE_OPEN_READWRITE, NULL), SQLITE_OK);
    sqlite3_busy_timeout(b, 0);
    CHECK_INT(sqlite3_exec(a, "BEGIN IMMEDIATE", NULL, NULL, NULL), SQLITE_OK);
    CHECK_INT(sq_int(b, "SELECT count(*) FROM t"), 3);
    CHECK_INT(sqlite3_exec(b, "INSERT INTO t(name) VALUES('refused')", NULL, NULL, NULL), SQLITE_BUSY);
    CHECK_INT(sqlite3_exec(a, "INSERT INTO t(name, v) VALUES('four', 4.5); COMMIT", NULL, NULL, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_exec(b, "INSERT INTO t(name) VALUES('five')", NULL, NULL, NULL), SQLITE_OK);
    CHECK_INT(sq_int(a, "SELECT count(*) FROM t"), 5);
    /* A reader in the middle of its rows keeps a writer from committing, and lets it once it is done. */
    CHECK_INT(sqlite3_prepare_v2(b, "SELECT id FROM t", -1, &st, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_step(st), SQLITE_ROW);
    sqlite3_busy_timeout(a, 0);
    CHECK_INT(sqlite3_exec(a, "UPDATE t SET v = 0 WHERE id = 1", NULL, NULL, NULL), SQLITE_BUSY);
    sqlite3_finalize(st);
    CHECK_INT(sqlite3_exec(a, "UPDATE t SET v = 0 WHERE id = 1", NULL, NULL, NULL), SQLITE_OK);
    /* No write-ahead log (it needs memory shared between connections): asked for, the journal stays what it was. */
    CHECK_INT(sqlite3_prepare_v2(a, "PRAGMA journal_mode=WAL", -1, &st, NULL), SQLITE_OK);
    CHECK(sqlite3_step(st) == SQLITE_ROW && !strcmp((const char *)sqlite3_column_text(st, 0), "delete"));
    sqlite3_finalize(st);
    CHECK(sqlite3_close(a) == SQLITE_OK && sqlite3_close(b) == SQLITE_OK);
    /* Closed and opened again: what was committed is there. */
    a = NULL;
    CHECK_INT(sqlite3_open_v2(path, &a, SQLITE_OPEN_READONLY, NULL), SQLITE_OK);
    CHECK(sq_int(a, "SELECT count(*) FROM t") == 5 && sq_int(a, "SELECT v FROM t WHERE id = 1") == 0);
    CHECK_INT(sqlite3_exec(a, "DELETE FROM t", NULL, NULL, NULL), SQLITE_READONLY);
    sqlite3_close(a);
    {
        /* A file named in the app's SQL by the app's path (Gmail's EmailProvider attaches its bodies' database so): the
           host's file under that path is the one opened and made. */
        char *attached = mg_sprintf("%s/sqlite-attached.db", scratch);
        mg_path_remove(attached, NULL);
        mg_fs_mount("/data/data/megler.sqlite.test", scratch);
        a = NULL;
        /* (An attached file is opened as the database it is attached to was: one that may be made, as Android opens its.) */
        CHECK_INT(sqlite3_open_v2(path, &a, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL), SQLITE_OK);
        CHECK_INT(sqlite3_exec(a, "ATTACH '/data/data/megler.sqlite.test/sqlite-attached.db' AS att; CREATE TABLE att.u(x); INSERT INTO att.u VALUES(7);",
                               NULL, NULL, NULL), SQLITE_OK);
        CHECK_INT(sq_int(a, "SELECT x FROM att.u"), 7);
        sqlite3_close(a);
        CHECK(mg_path_stat(attached, &fs, NULL) && fs.size >= 1024);
        mg_path_remove(attached, NULL);
        free(attached);
    }
    /*
     * Another process's connection, as a handle of its own holding SQLite's locks where SQLite takes them (a handle's
     * locks bind every other, as Windows' handles' and Linux's open files' do): its writer (RESERVED's byte) keeps this
     * connection from beginning to write and lets it read; its writer waiting (PENDING's byte) keeps a new reader out;
     * its reader (the readers' range, shared) keeps this one from committing. And this connection's own locks, as the
     * other handle sees them: a writer's RESERVED byte, then nothing once it is done. Google Play services' databases are
     * every app's, open in several processes at once.
     */
    {
        enum { PENDING = 0x40000000, RESERVED = PENDING + 1, SHARED_FIRST = PENDING + 2, SHARED_SIZE = 510 };
        int err = 0;
        mg_file *other = mg_file_open(path, MG_O_READ | MG_O_WRITE, &err);
        say("SQLite: the locks of another process's connection, and this one's as another sees them");
        CHECK(other != NULL);
        a = NULL;
        CHECK_INT(sqlite3_open_v2(path, &a, SQLITE_OPEN_READWRITE, NULL), SQLITE_OK);
        sqlite3_busy_timeout(a, 0);
        if (other) {
            CHECK(mg_file_lock(other, RESERVED, 1, true, &err));
            CHECK_INT(sqlite3_exec(a, "BEGIN IMMEDIATE", NULL, NULL, NULL), SQLITE_BUSY);
            CHECK_INT(sq_int(a, "SELECT count(*) FROM t"), 5);
            mg_file_unlock(other, RESERVED, 1);
            CHECK_INT(sqlite3_exec(a, "BEGIN IMMEDIATE; INSERT INTO t(name) VALUES('six'); COMMIT", NULL, NULL, NULL), SQLITE_OK);
            CHECK(mg_file_lock(other, PENDING, 1, true, &err));
            CHECK_INT(sq_int(a, "SELECT count(*) FROM t"), -999);
            mg_file_unlock(other, PENDING, 1);
            CHECK_INT(sq_int(a, "SELECT count(*) FROM t"), 6);
            CHECK(mg_file_lock(other, SHARED_FIRST, SHARED_SIZE, false, &err));
            CHECK_INT(sqlite3_exec(a, "INSERT INTO t(name) VALUES('seven')", NULL, NULL, NULL), SQLITE_BUSY);
            mg_file_unlock(other, SHARED_FIRST, SHARED_SIZE);
            CHECK_INT(sqlite3_exec(a, "INSERT INTO t(name) VALUES('seven')", NULL, NULL, NULL), SQLITE_OK);
            CHECK_INT(sqlite3_exec(a, "BEGIN IMMEDIATE", NULL, NULL, NULL), SQLITE_OK);
            CHECK(mg_file_locked_elsewhere(other, RESERVED, 1) && !mg_file_lock(other, RESERVED, 1, true, &err) && err == MG_E_BUSY);
            /* (As the app is suspended the shell waits for such a write to end, and gives up after the time it gives.) */
            CHECK(mg_sqlite_locks_held() == 1 && !megler_settle_databases(20));
            CHECK_INT(sqlite3_exec(a, "COMMIT", NULL, NULL, NULL), SQLITE_OK);
            CHECK(mg_sqlite_locks_held() == 0 && megler_settle_databases(20));
            CHECK(!mg_file_locked_elsewhere(other, RESERVED, 1) && !mg_file_locked_elsewhere(other, PENDING, 1) &&
                  !mg_file_locked_elsewhere(other, SHARED_FIRST, SHARED_SIZE));
            /*
             * And from then until the app is back (megler_resume_databases) nothing new begins: Windows freezes a suspended
             * app as it is, and waiting for the locks to be let go is of no use while its other threads take new ones.
             * YouTube, frozen with a lock 16 s after its start, kept every other app out of Google Play services'
             * databases for three hours (a user's Lumia 950, 696). A thread that would begin to read waits, holding
             * nothing, and reads once the app is back.
             */
            {
                sq_reader r;
                mg_thread *t;
                u64 began = mg_time_monotonic_ns();
                int tries;
                say("SQLite: the app suspended: no read begins, a writer waiting for readers lets them in, what is under way ends");
                memset(&r, 0, sizeof(r));
                r.path = path;
                r.count = -1;
                CHECK(megler_settle_databases(0));
                t = mg_thread_start(sq_reader_main, &r, 256u * 1024u, "sqlite-reader");
                CHECK(t != NULL);
                for (tries = 0; t && tries < 500 && mg_sqlite_waiting() < 1 && !r.done; tries++) mg_sleep_ns(10000000ull);
                CHECK(mg_sqlite_waiting() == 1 && mg_sqlite_locks_held() == 0 && !r.done);
                mg_sleep_ns(100000000ull);
                CHECK(mg_sqlite_waiting() == 1 && !r.done && !mg_file_locked_elsewhere(other, SHARED_FIRST, SHARED_SIZE));
                megler_resume_databases();
                if (t) mg_thread_join(t);
                CHECK(r.done && r.count == 7 && mg_sqlite_waiting() == 0 && mg_sqlite_locks_held() == 0);
                /* (Let go by megler_resume_databases, and not by the ten seconds after which the waiting ends by itself.) */
                CHECK(mg_time_monotonic_ns() - began < 8000000000ull);
            }
            /*
             * A writer that waits for a reader of another process to leave holds PENDING's byte while it waits, which keeps
             * new readers out: frozen with it, it would keep every reader of every app out. It gives the byte up as the app
             * is suspended, and each time it asks again and is turned away. RESERVED, which SQLite counts on, it keeps, and
             * it commits once the reader has left, suspended or not.
             */
            CHECK(mg_file_lock(other, SHARED_FIRST, SHARED_SIZE, false, &err));
            CHECK_INT(sqlite3_exec(a, "BEGIN IMMEDIATE; UPDATE t SET v = 9 WHERE id = 1", NULL, NULL, NULL), SQLITE_OK);
            CHECK_INT(sqlite3_exec(a, "COMMIT", NULL, NULL, NULL), SQLITE_BUSY);
            CHECK(mg_file_locked_elsewhere(other, PENDING, 1) && mg_file_locked_elsewhere(other, RESERVED, 1));
            CHECK(mg_sqlite_locks_held() == 1 && !megler_settle_databases(20));
            CHECK(!mg_file_locked_elsewhere(other, PENDING, 1) && mg_file_locked_elsewhere(other, RESERVED, 1));
            CHECK_INT(sqlite3_exec(a, "COMMIT", NULL, NULL, NULL), SQLITE_BUSY);
            CHECK(!mg_file_locked_elsewhere(other, PENDING, 1) && mg_file_locked_elsewhere(other, RESERVED, 1));
            mg_file_unlock(other, SHARED_FIRST, SHARED_SIZE);
            CHECK_INT(sqlite3_exec(a, "COMMIT", NULL, NULL, NULL), SQLITE_OK);
            CHECK(mg_sqlite_locks_held() == 0 && megler_settle_databases(20));
            CHECK(!mg_file_locked_elsewhere(other, RESERVED, 1) && !mg_file_locked_elsewhere(other, PENDING, 1) &&
                  !mg_file_locked_elsewhere(other, SHARED_FIRST, SHARED_SIZE));
            megler_resume_databases();
            /*
             * And a thread that holds a lock is not kept from taking another: in a transaction of one database it reads a
             * second, and waiting there it would keep the first's lock for as long as the app is suspended.
             */
            {
                char *second = mg_sprintf("%s/sqlite-second.db", scratch);
                u64 began;
                mg_path_remove(second, NULL);
                b = NULL;
                CHECK_INT(sqlite3_open_v2(second, &b, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL), SQLITE_OK);
                CHECK_INT(sqlite3_exec(b, "CREATE TABLE u(x); INSERT INTO u VALUES(7);", NULL, NULL, NULL), SQLITE_OK);
                CHECK_INT(sqlite3_exec(a, "BEGIN IMMEDIATE", NULL, NULL, NULL), SQLITE_OK);
                began = mg_time_monotonic_ns();
                CHECK(!megler_settle_databases(0));
                CHECK_INT(sq_int(b, "SELECT x FROM u"), 7);
                CHECK(mg_sqlite_waiting() == 0 && mg_time_monotonic_ns() - began < 8000000000ull);
                CHECK_INT(sqlite3_exec(a, "COMMIT", NULL, NULL, NULL), SQLITE_OK);
                CHECK(mg_sqlite_locks_held() == 0 && megler_settle_databases(0));
                /* The app is back: a thread that holds nothing reads at once, and what was written while it was suspended is there. */
                megler_resume_databases();
                CHECK_INT(sq_int(a, "SELECT v FROM t WHERE id = 1"), 9);
                sqlite3_close(b);
                b = NULL;
                mg_path_remove(second, NULL);
                free(second);
            }
            mg_file_close(other);
        }
        /* (Whatever went wrong above, the tests after this one read databases.) */
        megler_resume_databases();
        sqlite3_close(a);
    }
#ifdef _WIN32
    /*
     * And another process, for real: this program started again (--sqlite-hold), a write of its under way in the
     * database, its journal there. This process reads beside it, taking the journal for that writer's and not for one
     * left behind (which it would roll back under the writer), cannot begin to write, and can once the other has rolled
     * its write back, which went as it should.
     */
    {
        char *flag = mg_sprintf("%s/sqlite-held.flag", scratch), *exe = NULL, *qexe, *qdb, *qflag;
        intptr_t child;
        int tries, status = -1;
        say("SQLite: a write of another process's");
        mg_path_remove(flag, NULL);
        /* (The other process is told what it is, and starts none of its own whatever it runs.) */
        if (!getenv("MG_TESTS_SQLITE_CHILD")) _get_pgmptr(&exe);
        _putenv("MG_TESTS_SQLITE_CHILD=1");
        qexe = mg_sprintf("\"%s\"", exe ? exe : "");
        qdb = mg_sprintf("\"%s\"", path);
        qflag = mg_sprintf("\"%s\"", flag);
        child = exe ? _spawnl(_P_NOWAIT, exe, qexe, "--sqlite-hold", qdb, qflag, NULL) : -1;
        CHECK(child != -1);
        for (tries = 0; tries < 3000 && child != -1 && !mg_path_stat(flag, &fs, NULL); tries++) mg_sleep_ns(10000000ull);
        CHECK(mg_path_stat(flag, &fs, NULL) && mg_path_stat(journal, &fs, NULL));
        a = NULL;
        CHECK_INT(sqlite3_open_v2(path, &a, SQLITE_OPEN_READWRITE, NULL), SQLITE_OK);
        sqlite3_busy_timeout(a, 0);
        CHECK_INT(sq_int(a, "SELECT count(*) FROM t"), 7);
        CHECK_INT(sqlite3_exec(a, "BEGIN IMMEDIATE", NULL, NULL, NULL), SQLITE_BUSY);
        CHECK(mg_path_stat(journal, &fs, NULL));
        mg_path_remove(flag, NULL);
        if (child != -1) _cwait(&status, child, 0);
        _putenv("MG_TESTS_SQLITE_CHILD=");
        say("  the other process ended with %d", status);
        CHECK(status == 0);
        CHECK_INT(sqlite3_exec(a, "BEGIN IMMEDIATE; INSERT INTO t(name) VALUES('eight'); COMMIT", NULL, NULL, NULL), SQLITE_OK);
        CHECK_INT(sq_int(a, "SELECT count(*) FROM t"), 8);
        sqlite3_close(a);
        free(qflag);
        free(qdb);
        free(qexe);
        free(flag);
    }
#endif
    /* A database in memory, with a full-text table, as Android's build has them; and the clock. */
    CHECK_INT(sqlite3_open_v2(":memory:", &m, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL), SQLITE_OK);
    CHECK_INT(sqlite3_exec(m, "CREATE VIRTUAL TABLE f USING fts4(body); INSERT INTO f VALUES('a quick brown fox'), ('a lazy dog'), ('quick, quick');", NULL, NULL, NULL), SQLITE_OK);
    CHECK_INT(sq_int(m, "SELECT count(*) FROM f WHERE body MATCH 'quick'"), 2);
    CHECK(sq_int(m, "SELECT CAST(strftime('%Y', 'now') AS INTEGER)") >= 2024);
    CHECK(sq_int(m, "SELECT abs(random()) >= 0") == 1);
    sqlite3_close(m);
    free(path);
    free(journal);
}
#else
int mg_tests_sqlite_hold(const char *db, const char *flag)
{
    (void)db;
    (void)flag;
    return 1;
}

static void test_sqlite(const char *scratch)
{
    (void)scratch;
    say("(this build has no SQLite in it: build/sqlite/sqlite3.c was not there)");
    CHECK(!mg_sqlite_available() && !mg_sqlite_start());
}
#endif

/*
 * SQLite as an app carries it: the amalgamation built as guest code with its own unix VFS (guest/t_sqlite.c,
 * libt_sqlite.so), which is how Signal's SQLCipher and Telegram's SQLite reach their databases -- through the layer's
 * open, pread and pwrite, fsync, ftruncate, fcntl's locks, the mapped -shm file of a write-ahead log, unlink. A bank
 * whose money only moves and whose log says what was moved, written by threads with a connection each, in both journal
 * modes; and, as a run of its own where a process can be forked (mg_tests --guest-sqlite), the process ended at a random
 * moment of the writing, over and over, with the database checked by a new process each time.
 * Left out with a line where the library was not built: it takes the NDK (tools/build-guest.sh).
 */
#if MG_GUEST_CODE
#define SQL_OPEN(l, path) FN(l, void *(*)(const char *), "t_sql_open")(path)
#define SQL_CLOSE(l, db) FN(l, int (*)(void *), "t_sql_close")(db)
#define SQL_EXEC(l, db, sql) FN(l, int (*)(void *, const char *), "t_sql_exec")(db, sql)
#define SQL_INT(l, db, sql) FN(l, int (*)(void *, const char *), "t_sql_int")(db, sql)
#define SQL_OK(l, db) FN(l, int (*)(void *), "t_sql_ok")(db)
#define SQL_SAID(l) FN(l, const char *(*)(void), "t_sql_said")()
#define SQL_SETUP(l, path, wal) FN(l, int (*)(const char *, int), "t_sql_setup")(path, wal)
#define SQL_START(l, path, threads, rounds, seed) FN(l, void *(*)(const char *, int, int, unsigned), "t_sql_work_start")(path, threads, rounds, seed)
#define SQL_WAIT(l, job, moved) FN(l, int (*)(void *, int *), "t_sql_work_wait")(job, moved)
#define SQL_CHECK(l, path) FN(l, int (*)(const char *), "t_sql_check")(path)

/* The library, loaded as the linker scope `scope`'s own (0: the app's). */
static mg_lib *sql_library(const char *libdir, int scope)
{
    char *path = mg_sprintf("%s/libt_sqlite.so", libdir);
    int previous = mg_ld_set_scope(scope);
    mg_stat st;
    mg_lib *lib = mg_path_stat(path, &st, NULL) ? mg_ld_load_file(path) : NULL;
    if (lib && !mg_ld_init(lib)) lib = NULL;
    mg_ld_set_scope(previous);
    if (!lib) say("(SQLite as guest code is not tried: %s is not there -- tools/build-guest.sh makes it with the NDK)", path);
    free(path);
    return lib;
}

/* A database's files, gone from the folder the tests keep them in. */
static void sql_remove(const char *dir, const char *name)
{
    static const char *const ends[] = { "", "-wal", "-shm", "-journal" };
    size_t i;
    for (i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        char *path = mg_sprintf("%s/%s%s", dir, name, ends[i]);
        mg_path_remove(path, NULL);
        free(path);
    }
}

/* The folder of the databases, which the guest has under two names, as an app has its data folder. */
static char *sql_folder(const char *scratch)
{
    char *dir = mg_sprintf("%s/guest-sqlite", scratch);
    mg_path_mkdirs(dir);
    mg_fs_mount("/sql", dir);
    mg_fs_mount("/sql-too", dir);
    return dir;
}

/* Two connections that take turns: what one commits the other counts at once. How many times it did not. */
static int sql_turns(mg_lib *la, void *a, mg_lib *lb, void *b, int turns)
{
    int i, wrong = 0, before = SQL_INT(la, a, "SELECT count(*) FROM seen");
    for (i = 0; i < turns; i++) {
        bool odd = (i & 1) != 0;
        int wrote = odd ? SQL_EXEC(lb, b, "INSERT INTO seen(n) VALUES(1)") : SQL_EXEC(la, a, "INSERT INTO seen(n) VALUES(1)");
        int counted = odd ? SQL_INT(la, a, "SELECT count(*) FROM seen") : SQL_INT(lb, b, "SELECT count(*) FROM seen");
        if (wrote != 0 || counted != before + i + 1) {
            if (!wrong++) say("  turn %d: the write gave %d, the other connection counts %d rows where %d are (%s)", i, wrote, counted, before + i + 1, SQL_SAID(odd ? la : lb));
        }
    }
    return wrong;
}

/*
 * One database open through two paths, `pa` in the library `la` and `pb` in `lb`: `turns` turns, then two threads of
 * each at once with `rounds` transfers to make, then the whole of it checked.
 */
static void sql_two(const char *what, mg_lib *la, const char *pa, mg_lib *lb, const char *pb, int turns, int rounds)
{
    void *a = SQL_OPEN(la, pa), *b = SQL_OPEN(lb, pb), *ja, *jb;
    int errors, moved_a = 0, moved_b = 0, bad;
    CHECK(a != NULL && b != NULL);
    if (a && b) {
        CHECK_INT(SQL_EXEC(la, a, "CREATE TABLE IF NOT EXISTS seen(n INTEGER)"), 0);
        CHECK_INT(sql_turns(la, a, lb, b, turns), 0);
    }
    if (a) CHECK_INT(SQL_CLOSE(la, a), 0);
    if (b) CHECK_INT(SQL_CLOSE(lb, b), 0);
    ja = SQL_START(la, pa, 2, rounds, 31);
    jb = SQL_START(lb, pb, 2, rounds, 32);
    errors = SQL_WAIT(la, ja, &moved_a);
    if (errors) say("  %s: %s", pa, SQL_SAID(la));
    CHECK_INT(errors, 0);
    errors = SQL_WAIT(lb, jb, &moved_b);
    if (errors) say("  %s: %s", pb, SQL_SAID(lb));
    CHECK_INT(errors, 0);
    bad = SQL_CHECK(la, pa);
    say("  %s: %d and %d transfers at once, then %s", what, moved_a, moved_b, SQL_SAID(la));
    CHECK_INT(bad, 0);
}

/* What the file layer says of a database's files (mg_libc_io.c's db_file and the lines by it), kept while it is listened to. */
static char g_sql_lines[1500];
static mg_log_sink g_sql_before;
static void *g_sql_before_user;

static void sql_sink(int level, const char *line, void *user)
{
    size_t have = strlen(g_sql_lines);
    (void)user;
    if (strstr(line, "files: ") && have + strlen(line) + 2 < sizeof(g_sql_lines)) snprintf(g_sql_lines + have, sizeof(g_sql_lines) - have, "%s\n", line);
    if (g_sql_before) g_sql_before(level, line, g_sql_before_user);
}

static void sql_listen(bool on)
{
    if (on) {
        g_sql_lines[0] = 0;
        mg_log_get_sink(&g_sql_before, &g_sql_before_user);
        mg_log_set_sink(sql_sink, NULL);
    } else {
        size_t n = strlen(g_sql_lines);
        mg_log_set_sink(g_sql_before, g_sql_before_user);
        if (n && g_sql_lines[n - 1] == '\n') g_sql_lines[n - 1] = 0;
    }
}

/*
 * What SQLite takes from the file layer beyond reads and writes: a file's inode number, by which it knows an open file.
 * One database under the two names of one folder (/data/data/<package> and /data/user/0/<package> on Android) is one
 * file to it, with one set of locks and one index of the write-ahead log. A database deleted and made again at its path
 * while a connection to the old one stays open (Telegram, whose close had failed on an unfinalized statement before it
 * made its database anew) is another file: SQLite keeps what it knows of an open file (the locks, the write-ahead log's
 * index and its mapping) by the numbers, and takes all of it for the new file when they are the old one's.
 */
static void test_guest_sqlite_names(mg_lib *lib, const char *dir)
{
    typedef int (*unlink_fn)(const char *);
    unlink_fn unlink_ = (unlink_fn)mg_bionic_find("unlink");
    void *old, *made;
    int i, rc = 0, step = FN(lib, int (*)(const char *, const char *), "t_sql_file_ids")("/sql", "/sql-too");
    if (step) say("  a file's inode number: %s", SQL_SAID(lib));
    CHECK_INT(step, 0);
    sql_two("a write-ahead log under the folder's two names", lib, "/sql/bank-wal.db", lib, "/sql-too/bank-wal.db", 40, 60);
    sql_two("a rollback journal under the folder's two names", lib, "/sql/bank-journal.db", lib, "/sql-too/bank-journal.db", 10, 15);
    sql_remove(dir, "again.db");
    old = SQL_OPEN(lib, "/sql/again.db");
    CHECK(old != NULL && unlink_ != NULL);
    if (!old || !unlink_) return;
    CHECK_INT(SQL_EXEC(lib, old, "PRAGMA journal_mode = WAL"), 0);
    CHECK_INT(SQL_EXEC(lib, old, "CREATE TABLE t(n INTEGER, pad BLOB)"), 0);
    for (i = 0; i < 30 && !rc; i++) rc = SQL_EXEC(lib, old, "INSERT INTO t(n, pad) VALUES(1, zeroblob(3000))");
    CHECK_INT(rc, 0);
    CHECK_INT(SQL_INT(lib, old, "SELECT count(*) FROM t"), 30);
    sql_listen(true);
    CHECK_INT(unlink_("/sql/again.db"), 0);
    unlink_("/sql/again.db-wal");
    unlink_("/sql/again.db-shm");
    sql_listen(false);
    /* Which the log says of the database, for it is seldom meant; not of its write-ahead log and the index of that, which
       SQLite itself unlinks open at every last close. */
    CHECK_INT(count_in(g_sql_lines, "files: the database /sql/again.db was unlinked while 1 descriptor(s) of it are open"), 1);
    CHECK(!strstr(g_sql_lines, "again.db-"));
    made = SQL_OPEN(lib, "/sql/again.db");
    CHECK(made != NULL);
    if (made) {
        CHECK_INT(SQL_EXEC(lib, made, "PRAGMA journal_mode = WAL"), 0);
        CHECK_INT(SQL_EXEC(lib, made, "CREATE TABLE u(m INTEGER, pad BLOB)"), 0);
        for (i = 0, rc = 0; i < 50 && !rc; i++) rc = SQL_EXEC(lib, made, "INSERT INTO u(m, pad) VALUES(2, zeroblob(2000))");
        if (rc) say("  the database made again: %s", SQL_SAID(lib));
        CHECK_INT(rc, 0);
        CHECK_INT(SQL_INT(lib, made, "SELECT count(*) FROM u"), 50);
        rc = SQL_OK(lib, made);
        if (rc) say("  the database made again: %s", SQL_SAID(lib));
        CHECK_INT(rc, 0);
        /* The old connection still has the file it opened, as on Linux, and nothing of the new one. */
        CHECK_INT(SQL_INT(lib, old, "SELECT count(*) FROM t"), 30);
        CHECK(SQL_INT(lib, old, "SELECT count(*) FROM u") < -1000);
        CHECK_INT(SQL_CLOSE(lib, made), 0);
    }
    CHECK_INT(SQL_CLOSE(lib, old), 0);
    /* And what is at the path after both are closed is the new one, whole. */
    made = SQL_OPEN(lib, "/sql/again.db");
    CHECK(made != NULL);
    if (made) {
        CHECK_INT(SQL_INT(lib, made, "SELECT count(*) FROM u"), 50);
        rc = SQL_OK(lib, made);
        if (rc) say("  the database made again, opened anew: %s", SQL_SAID(lib));
        CHECK_INT(rc, 0);
        CHECK_INT(SQL_CLOSE(lib, made), 0);
    }
    say("  a database deleted and made again under an open connection is a new file");
}

/*
 * Two SQLites on one database, which the log says: each takes fcntl's locks, and all of them are granted in the one
 * process an app is here, so nothing keeps the two apart. An app's library loaded once more, in a linker scope of its
 * own, for a process of the app's or for hosted Google Play services is that (Telegram's :widgets process has a copy of
 * libtmessages.49.so, with its SQLite). In strict turns with a rollback journal, as here, the two still agree, each
 * reading the file anew when the other has written; at once they do not (the step "two" of mg_tests
 * --guest-sqlite-step).
 */
static void test_guest_sqlite_said(mg_lib *lib, const char *libdir, const char *dir)
{
    mg_lib *other = sql_library(libdir, 9);
    void *a, *b = NULL;
    CHECK(other != NULL && other != lib);
    if (!other) return;
    sql_remove(dir, "said.db");
    sql_listen(true);
    a = SQL_OPEN(lib, "/sql/said.db");
    CHECK(a != NULL);
    if (a) {
        CHECK_INT(SQL_EXEC(lib, a, "CREATE TABLE seen(n INTEGER)"), 0);
        /* (One library's locks on it, however many: nothing to say.) */
        CHECK(!strstr(g_sql_lines, "is locked by two libraries"));
        /* The other copy has it by the folder's other name: one file by its inode number. */
        b = SQL_OPEN(other, "/sql-too/said.db");
        CHECK(b != NULL);
    }
    if (a && b) CHECK_INT(sql_turns(lib, a, other, b, 6), 0);
    sql_listen(false);
    say("  two copies of the library on one database: %s", g_sql_lines[0] ? g_sql_lines : "(no line)");
    CHECK_INT(count_in(g_sql_lines, "/sql-too/said.db is locked by two libraries at once, "), 1);
    CHECK(strstr(g_sql_lines, "(linker scope 0) and ") != NULL && strstr(g_sql_lines, "(scope 9)") != NULL);
    if (b) CHECK_INT(SQL_CLOSE(other, b), 0);
    if (a) CHECK_INT(SQL_CLOSE(lib, a), 0);
    /*
     * And of a database whose name is no database's -- Viber's viber_messages, viber_data, viber_prefs, one of which its SQLite
     * found malformed at every start (0.1.0.758) -- known by the locks SQLite takes at its lock bytes, 1 GB into the file: the
     * same line, where nothing was said of it before.
     */
    sql_remove(dir, "said_messages");
    sql_listen(true);
    a = SQL_OPEN(lib, "/sql/said_messages");
    b = a ? SQL_OPEN(other, "/sql-too/said_messages") : NULL;
    CHECK(a != NULL && b != NULL);
    if (a) CHECK_INT(SQL_EXEC(lib, a, "CREATE TABLE seen(n INTEGER)"), 0);
    if (a && b) CHECK_INT(sql_turns(lib, a, other, b, 2), 0);
    sql_listen(false);
    CHECK_INT(count_in(g_sql_lines, "/sql-too/said_messages is locked by two libraries at once, "), 1);
    if (b) CHECK_INT(SQL_CLOSE(other, b), 0);
    if (a) CHECK_INT(SQL_CLOSE(lib, a), 0);
}

static void test_guest_sqlite(const char *libdir, const char *scratch)
{
    mg_lib *lib = sql_library(libdir, 0);
    char *dir;
    int wal;
    if (!lib) return;
    say("SQLite %s as guest code, its unix VFS on the layer's files", FN(lib, const char *(*)(void), "t_sql_version")());
    dir = sql_folder(scratch);
    for (wal = 1; wal >= 0; wal--) {
        /* (Fewer with a rollback journal, each of which is flushed several times: a phone's storage takes its time.) */
        int rounds = wal ? 100 : 25, errors, moved = 0, bad;
        const char *path = wal ? "/sql/bank-wal.db" : "/sql/bank-journal.db";
        u64 began = mg_time_monotonic_ns();
        sql_remove(dir, wal ? "bank-wal.db" : "bank-journal.db");
        CHECK_INT(SQL_SETUP(lib, path, wal), 0);
        errors = SQL_WAIT(lib, SQL_START(lib, path, 4, rounds, 7u + (unsigned)wal), &moved);
        if (errors) say("  %s", SQL_SAID(lib));
        CHECK_INT(errors, 0);
        CHECK_INT(moved, 4 * rounds);
        bad = SQL_CHECK(lib, path);
        say("  %s: %d transfers by 4 threads in %u ms, then %s", wal ? "a write-ahead log" : "a rollback journal", moved,
            (unsigned)((mg_time_monotonic_ns() - began) / 1000000u), SQL_SAID(lib));
        CHECK_INT(bad, 0);
    }
    test_guest_sqlite_names(lib, dir);
    test_guest_sqlite_said(lib, libdir, dir);
    free(dir);
}

/*
 * One step of the run that ends its process (mg_tests --guest-sqlite-step, after megler_init): "setup" makes the bank of
 * one journal mode, "work" writes to it with four threads until the process is ended (`started`, when there is one, is
 * told once they run), "check" says whether the database is whole; "all" is the tests above by themselves. Not 0 when
 * the step failed.
 * "two": one database and two copies of SQLite, as two processes of an app have them here; see there.
 */
int mg_tests_guest_sqlite_step(const char *libdir, const char *scratch, const char *step, int wal, unsigned seed, void (*started)(void *), void *user)
{
    const char *path = wal ? "/sql/kill-wal.db" : "/sql/kill-journal.db";
    mg_lib *lib;
    char *dir;
    int result = 1;
    g_sink = NULL;
    if (!mg_core_init()) return 1;
    mg_path_mkdirs(scratch);
    if (!strcmp(step, "all")) {
        g_checks = g_failed = 0;
        test_guest_sqlite(libdir, scratch);
        say("%d checks, %d failed", g_checks, g_failed);
        return g_failed || !g_checks;
    }
    lib = sql_library(libdir, 0);
    if (!lib) return 1;
    dir = sql_folder(scratch);
    if (!strcmp(step, "setup")) {
        sql_remove(dir, wal ? "kill-wal.db" : "kill-journal.db");
        result = SQL_SETUP(lib, path, wal);
        if (result) say("  setting up: %s", SQL_SAID(lib));
    } else if (!strcmp(step, "work")) {
        /* Four threads that write until the process is ended: coming back from the wait is a failure of theirs. */
        void *job = SQL_START(lib, path, 4, 100000000, seed);
        if (started) started(user);
        else say("  writing");
        SQL_WAIT(lib, job, NULL);
        say("  the writers stopped by themselves: %s", SQL_SAID(lib));
    } else if (!strcmp(step, "check")) {
        result = SQL_CHECK(lib, path);
        say("  %s%s", result ? "DAMAGED: " : "", SQL_SAID(lib));
    } else if (!strcmp(step, "two")) {
        /*
         * Two copies of the library, each in a linker scope of its own, on one database: what two processes of an app are
         * here (an android:process of its own, hosted Google Play services), which are one Windows process with a copy of
         * the app's libraries each. Not part of the tests' run, for it does not hold: SQLite's locks are fcntl's, which
         * are granted to all in one process, and each copy has a mapping of its own of the write-ahead log's index.
         */
        mg_lib *other = sql_library(libdir, 9);
        path = wal ? "/sql/two-wal.db" : "/sql/two-journal.db";
        g_checks = g_failed = 0;
        sql_remove(dir, wal ? "two-wal.db" : "two-journal.db");
        sql_listen(true);
        if (other && SQL_SETUP(lib, path, wal) == 0)
            sql_two(wal ? "a write-ahead log and two copies of SQLite" : "a rollback journal and two copies of SQLite", lib, path, other, path, 40, 60);
        sql_listen(false);
        /* (What the log says of it, which is all a phone's log has of this.) */
        say("  %s", g_sql_lines[0] ? g_sql_lines : "(the file layer said nothing)");
        CHECK(strstr(g_sql_lines, "is locked by two libraries at once") != NULL);
        say("%d checks, %d failed", g_checks, g_failed);
        result = g_failed || !g_checks;
    }
    free(dir);
    return result;
}

#if !defined(_WIN32) && !defined(MG_CORE_ELF)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static void sql_started(void *user)
{
    char c = 1;
    if (write(*(int *)user, &c, 1) != 1) {}
}

/* One step in a process of its own, begun as a run of the tests begins; its exit status, or -1 for one ended by a signal. */
static pid_t sql_fork(const char *libdir, const char *scratch, const char *step, int wal, unsigned seed, int *ready)
{
    pid_t pid;
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        megler_config config;
        int result;
        memset(&config, 0, sizeof(config));
        config.data_dir = scratch;
        config.package_dir = scratch;
        megler_init(&config);
        result = mg_tests_guest_sqlite_step(libdir, scratch, step, wal, seed, ready ? sql_started : NULL, ready);
        fflush(stdout);
        _exit(result ? 1 : 0);
    }
    return pid;
}

static int sql_wait(pid_t pid)
{
    int status = 0;
    if (pid <= 0 || waitpid(pid, &status, 0) != pid) return -2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int mg_tests_guest_sqlite(const char *libdir, const char *scratch, int kills, unsigned seed)
{
    int wal, failed = 0;
    mg_path_mkdirs(scratch);
    if (!seed) seed = (unsigned)(mg_time_realtime_ns() / 1000000u) | 1u;
    printf("SQLite as guest code, its process ended %d times in each journal mode at moments chosen from the seed %u\n", kills, seed);
    for (wal = 1; wal >= 0; wal--) {
        const char *mode = wal ? "a write-ahead log" : "a rollback journal";
        int k, damaged = 0, stopped = 0;
        if (sql_wait(sql_fork(libdir, scratch, "setup", wal, 0, NULL)) != 0) {
            printf("FAIL: %s: the database could not be set up\n", mode);
            failed++;
            continue;
        }
        for (k = 0; k < kills; k++) {
            int ready[2];
            pid_t pid;
            char c;
            seed = seed * 1664525u + 1013904223u;
            if (pipe(ready) != 0) return failed + 1;
            pid = sql_fork(libdir, scratch, "work", wal, seed, &ready[1]);
            close(ready[1]);
            /* (Until its threads are started, or it is gone.) */
            if (read(ready[0], &c, 1) != 1) {}
            close(ready[0]);
            usleep(((seed >> 10) % 1200u) * 1000u);
            kill(pid, SIGKILL);
            if (sql_wait(pid) != -1) stopped++;
            if (sql_wait(sql_fork(libdir, scratch, "check", wal, 0, NULL)) != 0) damaged++;
        }
        printf("%s%s: %d times ended while 4 threads wrote: %d times the database was damaged after, %d times the writers had stopped before\n",
               damaged || stopped ? "FAIL: " : "", mode, kills, damaged, stopped);
        failed += damaged + stopped;
    }
    /* And the tests that need no second process, by themselves. */
    if (sql_wait(sql_fork(libdir, scratch, "all", 0, 0, NULL)) != 0) failed++;
    printf("SQLite as guest code: %s\n", failed ? "FAILED" : "all as it should be");
    return failed;
}
#else
/* (No process is forked here: the tests in one process only. The steps of the other run are for a script to start and end.) */
int mg_tests_guest_sqlite(const char *libdir, const char *scratch, int kills, unsigned seed)
{
    megler_config config;
    (void)kills;
    (void)seed;
    memset(&config, 0, sizeof(config));
    config.data_dir = scratch;
    config.package_dir = scratch;
    megler_init(&config);
    return mg_tests_guest_sqlite_step(libdir, scratch, "all", 0, 0, NULL, NULL);
}
#endif
#else
int mg_tests_guest_sqlite_step(const char *libdir, const char *scratch, const char *step, int wal, unsigned seed, void (*started)(void *), void *user)
{
    (void)libdir;
    (void)scratch;
    (void)step;
    (void)wal;
    (void)seed;
    (void)started;
    (void)user;
    printf("(this build runs no guest code)\n");
    return 1;
}

int mg_tests_guest_sqlite(const char *libdir, const char *scratch, int kills, unsigned seed)
{
    (void)kills;
    (void)seed;
    return mg_tests_guest_sqlite_step(libdir, scratch, "all", 0, 0, NULL, NULL);
}
#endif

/* The strings of a table's resources, as a count and a hash of them in their order. */
typedef struct arsc_strings {
    u32 n;
    u32 hash;
} arsc_strings;

static void arsc_string_seen(const u8 *s, size_t len, void *user)
{
    arsc_strings *a = (arsc_strings *)user;
    size_t i;
    a->n++;
    for (i = 0; i < len; i++) a->hash = (a->hash ^ s[i]) * 16777619u;
    a->hash = (a->hash ^ 0xFF) * 16777619u;
}

/*
 * The kernel's user helpers done in their place (arm/mg_kuser.h): __kuser_get_tls gives the thread pointer, the barrier
 * returns, each to the caller's lr; __kuser_cmpxchg and __kuser_cmpxchg64 swap when the value is the old one (r0 0, C set)
 * and leave it otherwise (r0 not 0, C clear) -- on a host whose addresses fit in a register; and a load of the version at
 * 0xffff0ffc, in each form old code reads it, gives 5 and goes on past the load, its base written back where it says so.
 * An address that is no helper, and a load of another address, are not taken. SWP and SWPB, which a processor of today
 * refuses (mg_kuser_swp): not taken with pc among the registers, as another instruction or of a word that is not aligned;
 * left undone, and gone past, where the condition fails; done -- a word, and a byte whose neighbours stay -- on a host whose
 * addresses fit in a register.
 */
static void test_kuser(void)
{
    u32 r[16], cpsr = 0;
    mg_addr resume = 0, next = 0;
    u32 aligned;                       /* the instruction's bytes on a word, as code is */
    u8 *code = (u8 *)&aligned;
    say("the kernel's user helpers");
    memset(r, 0, sizeof(r));
    r[14] = 0x12345679u;
    CHECK(mg_kuser_call(0xffff0fe0u, r, &cpsr, 0xabcd0000u, &resume) && r[0] == 0xabcd0000u && resume == 0x12345679u);
    CHECK(mg_kuser_call(0xffff0fa0u, r, &cpsr, 0, &resume) && resume == 0x12345679u);
    CHECK(!mg_kuser_call(0xffff0f00u, r, &cpsr, 0, &resume));
    if (sizeof(void *) == 4) {
        static volatile i32 word = 7;
        static volatile i64 wide = 70;
        static i64 old64, new64;
        r[0] = 7; r[1] = 9; r[2] = (u32)(mg_addr)&word;
        CHECK(mg_kuser_call(0xffff0fc0u, r, &cpsr, 0, &resume) && r[0] == 0 && word == 9 && (cpsr & 0x20000000u));
        r[0] = 7; r[1] = 11; r[2] = (u32)(mg_addr)&word;
        CHECK(mg_kuser_call(0xffff0fc0u, r, &cpsr, 0, &resume) && r[0] != 0 && word == 9 && !(cpsr & 0x20000000u));
        old64 = 70; new64 = 90;
        r[0] = (u32)(mg_addr)&old64; r[1] = (u32)(mg_addr)&new64; r[2] = (u32)(mg_addr)&wide;
        CHECK(mg_kuser_call(0xffff0f60u, r, &cpsr, 0, &resume) && r[0] == 0 && wide == 90 && (cpsr & 0x20000000u));
    }
    /* ldr r0, [r1, #28] (Thumb, 16 bits), r1 = 0xffff0fe0 */
    memset(r, 0, sizeof(r));
    r[1] = 0xffff0fe0u;
    code[0] = 0xc8; code[1] = 0x69;
    CHECK(mg_kuser_read(0xffff0ffcu, code, true, r, &next) && r[0] == MG_KUSER_VERSION && next == ((mg_addr)code + 2) + 1);
    /* ldr.w r2, [r3, #0xffc] (Thumb, 32 bits), r3 = 0xffff0000 */
    memset(r, 0, sizeof(r));
    r[3] = 0xffff0000u;
    code[0] = 0xd3; code[1] = 0xf8; code[2] = 0xfc; code[3] = 0x2f;
    CHECK(mg_kuser_read(0xffff0ffcu, code, true, r, &next) && r[2] == MG_KUSER_VERSION && next == ((mg_addr)code + 4) + 1);
    /* ldr r4, [r5, #-4]! (Thumb, 32 bits, written back), r5 = 0xffff1000 */
    memset(r, 0, sizeof(r));
    r[5] = 0xffff1000u;
    code[0] = 0x55; code[1] = 0xf8; code[2] = 0x04; code[3] = 0x4d;
    CHECK(mg_kuser_read(0xffff0ffcu, code, true, r, &next) && r[4] == MG_KUSER_VERSION && r[5] == 0xffff0ffcu);
    /* ldr r0, [r0, #-3] where r0 = 0xffff0fff: ARM, LDR (immediate), offset, not written back */
    memset(r, 0, sizeof(r));
    r[0] = 0xffff0fffu;
    code[0] = 0x03; code[1] = 0x00; code[2] = 0x10; code[3] = 0xe5;
    CHECK(mg_kuser_read(0xffff0ffcu, code, false, r, &next) && r[0] == MG_KUSER_VERSION && next == (mg_addr)code + 4);
    /* the same load of another address is not taken */
    memset(r, 0, sizeof(r));
    r[1] = 0xffff0f00u;
    code[0] = 0xc8; code[1] = 0x69;
    CHECK(!mg_kuser_read(0xffff0ffcu, code, true, r, &next));
    /* swp r0, r1, [pc]; mul r2, r1, r0; the same bits where no condition is; swp r0, r1, [r2] of an address that is no word's */
    memset(r, 0, sizeof(r));
    code[0] = 0x91; code[1] = 0x00; code[2] = 0x0f; code[3] = 0xe1;
    CHECK(!mg_kuser_swp(code, r, 0));
    code[2] = 0x02; code[3] = 0xe0;
    CHECK(!mg_kuser_swp(code, r, 0));
    code[3] = 0xf1;
    CHECK(!mg_kuser_swp(code, r, 0));
    r[2] = 0x1002u;
    code[3] = 0xe1;
    CHECK(!mg_kuser_swp(code, r, 0));
    /* swpne r0, r1, [r2] with Z set: nothing read or written (r2 is 0), the registers as they were */
    r[0] = 77; r[2] = 0;
    code[3] = 0x11;
    CHECK(mg_kuser_swp(code, r, 0x40000000u) && r[0] == 77);
    if (sizeof(void *) == 4) {
        static volatile u32 cell = 0x11223344u;
        static volatile u8 cells[4] = { 1, 2, 3, 4 };
        r[1] = 5; r[2] = (u32)(mg_addr)&cell;
        code[3] = 0xe1;
        CHECK(mg_kuser_swp(code, r, 0) && r[0] == 0x11223344u && cell == 5);
        /* swpne with Z clear */
        r[1] = 6;
        code[3] = 0x11;
        CHECK(mg_kuser_swp(code, r, 0) && r[0] == 5 && cell == 6);
        /* swpge: not with N alone, done with N and V */
        r[0] = 77; r[1] = 9;
        code[3] = 0xa1;
        CHECK(mg_kuser_swp(code, r, 0x80000000u) && r[0] == 77 && cell == 6);
        CHECK(mg_kuser_swp(code, r, 0x90000000u) && r[0] == 6 && cell == 9);
        /* swpb r3, r4, [r5] */
        r[4] = 0x1ffu; r[5] = (u32)(mg_addr)&cells[1];
        code[0] = 0x94; code[1] = 0x30; code[2] = 0x45; code[3] = 0xe1;
        CHECK(mg_kuser_swp(code, r, 0) && r[3] == 2 && cells[0] == 1 && cells[1] == 0xff && cells[2] == 3 && cells[3] == 4);
    }
    /*
     * Loads and stores of several words at an address not aligned to four, done as Linux's kernel does them where Windows
     * refuses them (mg_kuser_align; monobank, issue #107): Thumb's LDRD, STRD with its base written back, PUSH and POP with
     * pc (where the thread goes on), LDMIA.W written back; ARM's LDRD with a negative offset, STMDB written back, and one
     * whose condition fails (gone past, nothing done); an IT block's state moved on; LDREX, ARM's LDM of the user registers
     * and VLDR not taken.
     */
    {
        static const u8 ldrex[4] = { 0x51, 0xe8, 0x00, 0x0f }, ldm_user[4] = { 0x03, 0x00, 0xd1, 0xe8 }, vldr[4] = { 0x00, 0x0b, 0x91, 0xed };
        u32 c = 0;
        memset(r, 0, sizeof(r));
        CHECK(!mg_kuser_align(ldrex, true, r, &c, &next) && !mg_kuser_align(ldm_user, false, r, &c, &next) && !mg_kuser_align(vldr, false, r, &c, &next));
        if (sizeof(void *) == 4) {
            static u8 mem[64];
            static u8 insn[8];
            u32 k, want;
#define AT(n) ((u32)(mg_addr)(mem + (n)))
#define WORD(n) (mem[n] | ((u32)mem[(n) + 1] << 8) | ((u32)mem[(n) + 2] << 16) | ((u32)mem[(n) + 3] << 24))
#define INSN(a, b, c_, d) (insn[0] = (a), insn[1] = (b), insn[2] = (c_), insn[3] = (d), insn)
            for (k = 0; k < sizeof(mem); k++) mem[k] = (u8)(k + 1);
            /* ldrd r2, r3, [r0, #4] with r0 = mem + 1 */
            memset(r, 0, sizeof(r));
            r[0] = AT(1);
            c = 0;
            CHECK(mg_kuser_align(INSN(0xd0, 0xe9, 0x01, 0x23), true, r, &c, &next) && r[2] == WORD(5) && r[3] == WORD(9) && r[0] == AT(1) &&
                  next == (((mg_addr)insn + 4) | 1u));
            /* strd r2, r3, [r0, #8]! */
            r[2] = 0xa1a2a3a4u; r[3] = 0xb1b2b3b4u;
            CHECK(mg_kuser_align(INSN(0xe0, 0xe9, 0x02, 0x23), true, r, &c, &next) && r[0] == AT(9) && WORD(9) == 0xa1a2a3a4u && WORD(13) == 0xb1b2b3b4u);
            /* push {r4, lr}, then pop {r4, pc}, with sp = mem + 34 */
            r[13] = AT(34); r[4] = 0x44u; r[14] = 0x12345679u;
            CHECK(mg_kuser_align(INSN(0x10, 0xb5, 0, 0), true, r, &c, &next) && r[13] == AT(26) && WORD(26) == 0x44u && WORD(30) == 0x12345679u);
            r[4] = 0;
            CHECK(mg_kuser_align(INSN(0x10, 0xbd, 0, 0), true, r, &c, &next) && r[13] == AT(34) && r[4] == 0x44u && next == 0x12345679u);
            /* ldmia.w r1!, {r2, r3, r4} with r1 = mem + 2, inside an IT block of two (ITT): its state moved on */
            r[1] = AT(2);
            c = 0x400u;
            CHECK(mg_kuser_align(INSN(0xb1, 0xe8, 0x1c, 0x00), true, r, &c, &next) && r[1] == AT(14) && r[2] == WORD(2) && r[3] == WORD(6) &&
                  r[4] == WORD(10) && c == 0x800u);
            c = 0x800u;
            CHECK(mg_kuser_align(INSN(0xb1, 0xe8, 0x1c, 0x00), true, r, &c, &next) && c == 0);
            /* ARM: ldrd r2, r3, [r1, #-4] with r1 = mem + 23 */
            r[1] = AT(23);
            want = WORD(19);
            CHECK(mg_kuser_align(INSN(0xd4, 0x20, 0x41, 0xe1), false, r, &c, &next) && r[2] == want && r[3] == WORD(23) && r[1] == AT(23) &&
                  next == (mg_addr)insn + 4);
            /* stmdb r1!, {r4, r5, r6} */
            r[4] = 4; r[5] = 5; r[6] = 6;
            CHECK(mg_kuser_align(INSN(0x70, 0x00, 0x21, 0xe9), false, r, &c, &next) && r[1] == AT(11) && WORD(11) == 4 && WORD(15) == 5 && WORD(19) == 6);
            /* stmdbne with Z set: gone past, nothing written */
            r[4] = 99;
            c = 0x40000000u;
            CHECK(mg_kuser_align(INSN(0x70, 0x00, 0x21, 0x19), false, r, &c, &next) && r[1] == AT(11) && WORD(11) == 4 &&
                  next == (mg_addr)insn + 4);
#undef AT
#undef WORD
#undef INSN
        }
    }
}

/*
 * A resource table cut down to the phone's language and English (mg_arsc_keep_languages), on microG's GmsCore's (80
 * languages): much smaller; the resources it keeps have the same strings in the same order as in the whole table; nothing
 * more goes the second time; a table that is not one is left alone.
 */
static void test_arsc(const char *libdir)
{
    static const char *const langs[] = { "ru", "en" };
    /* Beside the guest libraries' folder (build/guest/...), from the repository's folder, or where the ARM run's files are. */
    char *places[3], *apk = NULL, err[160];
    int k;
    mg_zip z;
    const mg_zip_entry *e;
    u8 *table = NULL, *cut = NULL, *again;
    size_t size = 0, cut_size = 0, again_size = 0;
    arsc_strings whole = { 0, 2166136261u }, kept = { 0, 2166136261u }, all_left = { 0, 2166136261u };
    say("a resource table cut down to two languages");
    places[0] = libdir ? mg_sprintf("%s/../../microg/GmsCore.apk", libdir) : mg_sprintf("build/microg/GmsCore.apk");
    places[1] = mg_sprintf("build/microg/GmsCore.apk");
    places[2] = mg_sprintf("GmsCore.apk");
    for (k = 0; k < 3; k++) {
        if (!apk && mg_zip_open(&z, places[k], err, sizeof(err))) apk = places[k];
        else free(places[k]);
    }
    if (!apk) {
        say("  (no build/microg/GmsCore.apk: tools/microg-fetch.sh gets it; these checks are left out)");
        return;
    }
    e = mg_zip_find(&z, "resources.arsc");
    table = e ? mg_zip_read(&z, e, 64u << 20, &size) : NULL;
    mg_zip_close(&z);
    CHECK(table != NULL);
    if (table) cut = mg_arsc_keep_languages(table, size, langs, 2, &cut_size);
    CHECK(cut && cut_size < size / 2);
    if (cut) {
        say("  %u KB, %u KB with ru and en", (unsigned)(size >> 10), (unsigned)(cut_size >> 10));
        CHECK(mg_arsc_each_string(table, size, langs, 2, arsc_string_seen, &whole));
        CHECK(mg_arsc_each_string(cut, cut_size, langs, 2, arsc_string_seen, &kept));
        CHECK(mg_arsc_each_string(cut, cut_size, NULL, -1, arsc_string_seen, &all_left));
        CHECK(whole.n > 100 && kept.n == whole.n && kept.hash == whole.hash && all_left.n == whole.n && all_left.hash == whole.hash);
        again = mg_arsc_keep_languages(cut, cut_size, langs, 2, &again_size);
        CHECK(again == NULL);
        free(again);
        /* Cut short, it is not a table, and is left alone. */
        CHECK(mg_arsc_keep_languages(table, size / 3, langs, 2, &again_size) == NULL);
    }
    free(cut);
    free(table);
    free(apk);
}

/*
 * The channel between two processes (run/mg_ipc.c): both of its ends in this process first -- the server's ends of the
 * slots served by threads of its own -- then the server in another process, which is ended as it serves: a call's turns,
 * messages of every size (the long ones in pieces), a call back on the slot a call waits on, the server's own calls to the
 * client, many threads at once, and each side's end seen by the other.
 */
typedef struct {
    mg_ipc *c;
    int slot;
    volatile i32 served;
} ipc_server_t;

/* A slot served: each message answered with its bytes reversed; "N..." first calls back ("CB") on the same slot and takes
   the client's answer; "end" ends the loop. */
static void MG_HOSTCB ipc_serve(void *arg)
{
    ipc_server_t *v = (ipc_server_t *)arg;
    for (;;) {
        size_t n = 0, i;
        u8 *m = mg_ipc_receive(v->c, v->slot, &n), *r;
        if (!m) return;
        if (n == 3 && !memcmp(m, "end", 3)) {
            mg_ipc_send(v->c, v->slot, "ended", 5);
            free(m);
            return;
        }
        if (n >= 1 && m[0] == 'N') {
            size_t an = 0;
            u8 *answer;
            mg_ipc_send(v->c, v->slot, "CB", 2);
            answer = mg_ipc_receive(v->c, v->slot, &an);
            if (!answer || an != 5 || memcmp(answer, "CB-OK", 5)) {
                free(answer);
                free(m);
                return;
            }
            free(answer);
        }
        r = (u8 *)malloc(n ? n : 1);
        for (i = 0; i < n; i++) r[i] = m[n - 1 - i];
        mg_ipc_send(v->c, v->slot, r, n);
        free(r);
        free(m);
        mg_atomic_add(&v->served, 1);
    }
}

/* A call on a slot of the caller's: `n` bytes out, the reversed bytes back. */
static bool ipc_call(mg_ipc *c, int slot, const u8 *data, size_t n)
{
    size_t got = 0, i;
    u8 *r;
    bool ok;
    if (!mg_ipc_send(c, slot, data, n) || !(r = mg_ipc_receive(c, slot, &got))) return false;
    ok = got == n;
    for (i = 0; ok && i < n; i++) ok = r[i] == data[n - 1 - i];
    free(r);
    return ok;
}

typedef struct {
    mg_ipc *c;
    int calls, failed;
} ipc_caller_t;

static void MG_HOSTCB ipc_calls(void *arg)
{
    ipc_caller_t *k = (ipc_caller_t *)arg;
    u8 b[100];
    int i, slot;
    for (i = 0; i < k->calls; i++) {
        /* (never 'N' first: the server takes that for a call back) */
        memset(b, i & 255, sizeof(b));
        b[0] = 'c';
        b[1] = (u8)i;
        slot = mg_ipc_slot_take(k->c);
        if (slot < 0 || !ipc_call(k->c, slot, b, sizeof(b))) k->failed++;
        if (slot >= 0) mg_ipc_slot_give(k->c, slot);
    }
}

static void MG_HOSTCB ipc_watching(void *arg) { mg_ipc_watch((mg_ipc *)arg); }

#if !defined(_WIN32) && !defined(MG_CORE_ELF)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef _WIN32
/* (Declared by hand: this file has no windows.h.) */
__declspec(dllimport) int __stdcall TerminateProcess(void *process, unsigned exit_code);
#endif

/* The server's end in a process of its own (mg_tests --ipc-serve <file>): every client slot served until it is ended. */
int mg_tests_ipc_serve(const char *path)
{
    ipc_server_t v[MG_IPC_UP];
    mg_thread *t[MG_IPC_UP];
    int err = 0, s;
    mg_ipc *c = mg_ipc_attach(path, 10050, &err);
    if (!c) return 2;
    for (s = 0; s < MG_IPC_UP; s++) {
        v[s].c = c;
        v[s].slot = s;
        v[s].served = 0;
        t[s] = mg_thread_start(ipc_serve, &v[s], 0, "ipc-serve");
    }
    for (s = 0; s < MG_IPC_UP; s++) mg_thread_join(t[s]);
    mg_ipc_close(c);
    return 0;
}

static void test_ipc(const char *scratch)
{
    char *path = mg_sprintf("%s/ipc-test.chan", scratch), *path2 = mg_sprintf("%s/ipc-other.chan", scratch);
    int err = 0, s, i;
    mg_ipc *client = mg_ipc_create(path, 10100, &err), *server;
    say("a channel between two processes: a shared file and its locks");
    if (!client && err == MG_E_INVAL) {
        say("  (this host has no locks of a handle of its own: no channel)");
        CHECK(true);
        free(path);
        free(path2);
        return;
    }
    CHECK(client != NULL);
    if (!client) return;
    /* Not ready until a server attaches; a second client of the same file is refused while this one lives. */
    CHECK(!mg_ipc_ready(client, 50));
    {
        int e2 = 0;
        mg_ipc *again = mg_ipc_create(path, 10101, &e2);
        CHECK(again == NULL);
        if (again) mg_ipc_close(again);
    }
    server = mg_ipc_attach(path, 10050, &err);
    CHECK(server != NULL && mg_ipc_ready(client, 1000));
    if (!server) {
        mg_ipc_close(client);
        return;
    }
    CHECK(mg_ipc_peer_uid(server) == 10100 && mg_ipc_peer_uid(client) == 10050 && mg_ipc_peer_pid(client) == mg_process_self_id());
    CHECK(mg_ipc_is_server(server) && !mg_ipc_is_server(client));
    {
        ipc_server_t v[MG_IPC_UP];
        mg_thread *t[MG_IPC_UP], *down, *watch;
        ipc_server_t back;
        u8 *big = (u8 *)malloc(300000);
        u64 t0;
        for (s = 0; s < MG_IPC_UP; s++) {
            v[s].c = server;
            v[s].slot = s;
            v[s].served = 0;
            t[s] = mg_thread_start(ipc_serve, &v[s], 0, "ipc-serve");
        }
        s = mg_ipc_slot_take(client);
        CHECK(s >= 0 && s < MG_IPC_UP);
        CHECK(ipc_call(client, s, (const u8 *)"hello", 5));
        /* Nothing at all, and a message of many pieces each way (300 KB). */
        CHECK(ipc_call(client, s, (const u8 *)"", 0));
        for (i = 0; i < 300000; i++) big[i] = (u8)(i * 7 + (i >> 9));
        CHECK(ipc_call(client, s, big, 300000));
        /* A call back on the slot the call waits on: answered there, then the call's own answer. */
        {
            size_t n = 0;
            u8 *m;
            CHECK(mg_ipc_send(client, s, "Nested", 6));
            m = mg_ipc_receive(client, s, &n);
            CHECK(m && n == 2 && !memcmp(m, "CB", 2));
            free(m);
            CHECK(mg_ipc_send(client, s, "CB-OK", 5));
            m = mg_ipc_receive(client, s, &n);
            CHECK(m && n == 6 && !memcmp(m, "detseN", 6));
            free(m);
        }
        /* Round trips of 64 bytes, timed. */
        memset(big, 1, 64);
        t0 = mg_time_monotonic_ns();
        for (i = 0; i < 2000; i++)
            if (!ipc_call(client, s, big, 64)) break;
        CHECK(i == 2000);
        say("  2000 calls of 64 bytes each way: %.1f us each", (double)(mg_time_monotonic_ns() - t0) / 2000.0 / 1000.0);
        mg_ipc_slot_give(client, s);
        /* Ten threads at once, more of them than the slots, 300 calls each. */
        {
            ipc_caller_t k[10];
            mg_thread *kt[10];
            int failed = 0;
            for (i = 0; i < 10; i++) {
                k[i].c = client;
                k[i].calls = 300;
                k[i].failed = 0;
                kt[i] = mg_thread_start(ipc_calls, &k[i], 0, "ipc-call");
            }
            for (i = 0; i < 10; i++) {
                mg_thread_join(kt[i]);
                failed += k[i].failed;
            }
            CHECK_INT(failed, 0);
            say("  ten threads, 300 calls each, on the 8 slots: done");
        }
        /* The server's own call: on one of its slots, which a thread of the client's serves. */
        back.c = client;
        back.slot = mg_ipc_slot_take(server);
        back.served = 0;
        CHECK(back.slot >= MG_IPC_UP && back.slot < MG_IPC_SLOTS);
        down = mg_thread_start(ipc_serve, &back, 0, "ipc-serve-down");
        CHECK(ipc_call(server, back.slot, (const u8 *)"callback", 8));
        say("  the server's own call: answered");
        /* The server's end: the client's watch returns, its thread on the server's slot wakes with nothing, a call fails. */
        watch = mg_thread_start(ipc_watching, client, 0, "ipc-watch");
        mg_sleep_ns(50000000ull);
        mg_ipc_close(server);
        mg_thread_join(watch);
        CHECK(mg_ipc_dead(client));
        say("  the server's end: seen by the client's watch");
        mg_thread_join(down);
        CHECK(mg_ipc_slot_take(client) == -1);
        CHECK(!ipc_call(client, 0, (const u8 *)"late", 4));
        /* The client's end in turn, as its watch makes it: the server's threads, waiting on the client's bytes, end. */
        mg_ipc_close(client);
        for (s = 0; s < MG_IPC_UP; s++) mg_thread_join(t[s]);
        free(big);
    }
    /* The server in another process, ended as it serves: the client learns it from the locks the system let go of. */
    {
        mg_ipc *c2 = mg_ipc_create(path2, 10100, &err);
        bool started = false;
        u64 t0;
        mg_thread *watch = NULL;
#ifdef _WIN32
        char *exe = NULL, *qexe = NULL, *qpath = NULL;
        intptr_t child = -1;
        if (!getenv("MG_TESTS_SQLITE_CHILD")) _get_pgmptr(&exe);
        if (exe) {
            qexe = mg_sprintf("\"%s\"", exe);
            qpath = mg_sprintf("\"%s\"", path2);
            _putenv("MG_TESTS_SQLITE_CHILD=1");
            child = _spawnl(_P_NOWAIT, exe, qexe, "--ipc-serve", qpath, NULL);
            _putenv("MG_TESTS_SQLITE_CHILD=");
            started = child != -1;
        }
#elif !defined(MG_CORE_ELF)
        pid_t child;
        fflush(stdout);
        child = fork();
        if (child == 0) _exit(mg_tests_ipc_serve(path2));
        started = child > 0;
#endif
        CHECK(c2 != NULL);
        if (c2 && started) {
            CHECK(mg_ipc_ready(c2, 20000));
            CHECK(mg_ipc_peer_pid(c2) != mg_process_self_id());
            s = mg_ipc_slot_take(c2);
            CHECK(ipc_call(c2, s, (const u8 *)"across", 6));
            t0 = mg_time_monotonic_ns();
            for (i = 0; i < 1000; i++)
                if (!ipc_call(c2, s, (const u8 *)"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", 64)) break;
            CHECK(i == 1000);
            say("  another process: 1000 calls of 64 bytes each way, %.1f us each", (double)(mg_time_monotonic_ns() - t0) / 1000.0 / 1000.0);
            watch = mg_thread_start(ipc_watching, c2, 0, "ipc-watch");
            mg_sleep_ns(50000000ull);
            t0 = mg_time_monotonic_ns();
#ifdef _WIN32
            TerminateProcess((void *)child, 9);
#elif !defined(MG_CORE_ELF)
            kill(child, SIGKILL);
#endif
            mg_thread_join(watch);
            say("  the other process ended: seen in %.1f ms", (double)(mg_time_monotonic_ns() - t0) / 1e6);
            CHECK(mg_ipc_dead(c2) && !ipc_call(c2, s, (const u8 *)"late", 4));
            mg_ipc_slot_give(c2, s);
        } else if (!started) {
            say("  (no other process could be started here)");
        }
#ifdef _WIN32
        if (child != -1) {
            int status;
            _cwait(&status, child, 0);
        }
        free(qexe);
        free(qpath);
#elif !defined(MG_CORE_ELF)
        if (started) waitpid(child, NULL, 0);
#endif
        if (c2) mg_ipc_close(c2);
    }
    free(path);
    free(path2);
}

/*
 * The groups of mg_tests_run, each named as its function is without test_ (or as its file's run is: storage, net, adbd,
 * sensor, bluetooth, wifi, gfx):
 *   MG_TESTS_ONLY=name,name...  only those groups (tools/build-tests.sh --groups): what a change touched, quickly. A group
 *                               that sets up what a later one needs is not run for it: name both.
 *   MG_TESTS_TIMES=1            each group's time said after it.
 */
static u64 g_group_start;

static bool group_listed(const char *list, const char *name)
{
    size_t n = strlen(name);
    const char *at = list;
    while ((at = strstr(at, name)) != NULL) {
        if ((at == list || at[-1] == ',') && (!at[n] || at[n] == ',')) return true;
        at += n;
    }
    return false;
}

static bool group_begin(const char *name)
{
    const char *only = getenv("MG_TESTS_ONLY");
    if (only && only[0] && !group_listed(only, name)) return false;
    g_group_start = mg_time_monotonic_ns();
    return true;
}

static void group_end(const char *name)
{
    const char *times = getenv("MG_TESTS_TIMES");
    if (times && times[0] == '1')
        say("(group %s: %u ms, %d checks so far)", name, (unsigned)((mg_time_monotonic_ns() - g_group_start) / 1000000u), g_checks);
}

#define GROUP(name, call)                do {                                     if (group_begin(name)) {                 call;                                group_end(name);                 }                                } while (0)

int mg_tests_run(const char *libdir, const char *scratch, mg_test_sink sink, void *user)
{
    bool can_run;
    g_checks = g_failed = 0;
    g_sink = sink;
    g_sink_user = user;
    can_run = mg_core_init();
    mg_path_mkdirs(scratch);
    if (getenv("MG_TESTS_ONLY") && getenv("MG_TESTS_ONLY")[0]) say("(only the groups %s: MG_TESTS_ONLY)", getenv("MG_TESTS_ONLY"));
    GROUP("host", test_host(scratch));
    GROUP("lock_holders", test_lock_holders());
    GROUP("thread_list", test_thread_list());
    GROUP("wait_said", test_wait_said());
    GROUP("getcpu_yield", test_getcpu_yield());
    GROUP("thread_held_up", test_thread_held_up());
    GROUP("starved_watch", test_starved_watch());
    GROUP("lock_holder_lifted", test_lock_holder_lifted());
    GROUP("log_sink_past_lock", test_log_sink_past_lock());
    GROUP("unlink_open", test_unlink_open(scratch));
    GROUP("mesa_cache_bound", test_mesa_cache_bound(scratch));
    GROUP("gpu_names", test_gpu_names());
    GROUP("agsl", test_agsl());
    GROUP("fd_links", test_fd_links(scratch));
    GROUP("fs_ownership", test_fs_ownership(scratch));
#if defined(MG_DL_TESTS)
    GROUP("dl_open_why", test_dl_open_why());
#endif
    GROUP("tpm_probe", test_tpm_probe(scratch));
    GROUP("storage", g_failed += mg_storage_tests_run(scratch, g_sink, g_sink_user, &g_checks));
    GROUP("net", g_failed += mg_net_tests_run(g_sink, g_sink_user, &g_checks));
    GROUP("adbd", g_failed += mg_adbd_tests_run(scratch, g_sink, g_sink_user, &g_checks));
    GROUP("sensor", g_failed += mg_sensor_tests_run(g_sink, g_sink_user, &g_checks));
    GROUP("bluetooth", g_failed += mg_bluetooth_tests_run(g_sink, g_sink_user, &g_checks));
    GROUP("wifi", g_failed += mg_wifi_tests_run(g_sink, g_sink_user, &g_checks));
    GROUP("zip", test_zip(scratch));
    GROUP("place_libs", test_place_libs(scratch));
    GROUP("sqlite", test_sqlite(scratch));
    GROUP("ipc", test_ipc(scratch));
    GROUP("textures", test_textures());
    GROUP("media", test_media(scratch));
    GROUP("codecs", test_codecs());
    GROUP("compat_profiles", test_compat_profiles());
    GROUP("camera", test_camera());
    GROUP("camera_ndk", test_camera_ndk());
    GROUP("battery", test_battery());
    GROUP("network", test_network());
#if defined(MG_WP81) && MG_ARCH_ARM32
    GROUP("wp81_code", test_wp81_code());
#endif
    GROUP("libc_odds", test_libc_odds());
    GROUP("guest_strings", test_guest_strings());
    GROUP("malloc_threads", test_malloc_threads());
    GROUP("malloc_made", test_malloc_made());
    GROUP("malloc_map_from", test_malloc_map_from());
    GROUP("threads_by_name", test_threads_by_name());
    GROUP("thread_record", test_thread_record());
    GROUP("appx_manifest", test_appx_manifest());
    GROUP("appx_pri", test_appx_pri());
    GROUP("arsc", test_arsc(libdir));
    GROUP("kuser", test_kuser());
    GROUP("palette", test_palette());
    GROUP("syscall_fds", test_syscall_fds(scratch));
    GROUP("mmap_commit", test_mmap_commit());
    GROUP("mmap_pieces", test_mmap_pieces());
    GROUP("mmap_heap_pieces", test_mmap_heap_pieces());
    GROUP("mmap_census_names", test_mmap_census_names());
    GROUP("mmap_lasting", test_mmap_lasting());
    GROUP("mmap_two_ends", test_mmap_two_ends());
    GROUP("mmap_hint_near", test_mmap_hint_near());
    GROUP("trim_level", test_trim_level());
    GROUP("stack_said", test_stack_said());
    GROUP("mmap_file", test_mmap_file(scratch));
    GROUP("mmap_cow", test_mmap_cow(scratch));
    GROUP("mmap_shared_view", test_mmap_shared_view(scratch));
    GROUP("time_clocks", test_time_monotonic_and_clocks());
    GROUP("mmap_zero_lazy", test_mmap_zero_lazy(scratch));
    GROUP("aot_census", test_aot_census());
    GROUP("aot_plan", test_aot_plan());
    GROUP("aot_cutoffs", test_aot_cutoffs(scratch));
    GROUP("host_fonts", test_host_fonts(scratch));
    GROUP("host_font_names", test_host_font_names(scratch));
    GROUP("mmap_file_written", test_mmap_file_written(scratch));
    GROUP("mmap_write_back_unlocked", test_mmap_write_back_unlocked(scratch));
    GROUP("mmap_lock_order", test_mmap_lock_order(scratch));
    GROUP("libc_gaps", test_libc_gaps(scratch));
    GROUP("libm_rounding", test_libm_rounding());
    GROUP("inotify", test_inotify(scratch));
    GROUP("mmap_madvise", test_mmap_madvise(scratch));
#if MG_HOST_WINDOWS
    GROUP("fault_races_apart", test_fault_races_apart());
#endif
    GROUP("pread_threads", test_pread_threads(scratch));
    GROUP("write_watch", test_write_watch(scratch); test_write_watch_stopped());
    GROUP("rename_in_use", test_rename_in_use(scratch));
    GROUP("rename_over_view", test_rename_over_view(scratch));
    GROUP("rename_dir_in_use", test_rename_dir_in_use(scratch));
    GROUP("chromium_oom_report", test_chromium_oom_report());
    GROUP("shm_views", test_shm_views());
    GROUP("shm_lazy", test_shm_lazy());
    GROUP("free_stretches", test_free_stretches());
    GROUP("address_reserve", test_address_reserve());
    GROUP("big_blocks", test_big_blocks());
    GROUP("bitmap_region", test_bitmap_region());
    GROUP("stack_region", g_failed += mg_stack_tests_run(g_sink, g_sink_user, &g_checks));
    GROUP("alloc_fit", test_alloc_fit());
    GROUP("input", test_input());
    GROUP("looper_wake", test_looper_wake());
#ifdef MG_WP81
    GROUP("looper_lifetime", test_looper_lifetime());
#endif
    GROUP("choreographer", test_choreographer());
    GROUP("thermal", test_thermal());
    GROUP("audio_callback_stack", test_audio_callback_stack());
    GROUP("audio_queue_max", test_audio_queue_max());
    GROUP("audio_limit", test_audio_limit());
    GROUP("audio_heard", test_audio_heard());
    GROUP("audio_continuity", test_audio_continuity());
    GROUP("xaac_short_of_memory", test_xaac_short_of_memory());
    GROUP("xaac_flush_short_of_memory", test_xaac_flush_short_of_memory());
    GROUP("xaac_room", test_xaac_room());
    if (group_begin("gfx")) {
        /* The stand-in for the shell's drawing under a Java app: it is what the Java driver's tests see pictures through. */
        int checks = 0;
        mg_gfx_tests_set_scratch(scratch);
        g_failed += mg_gfx_tests_run(g_sink, g_sink_user, &checks);
        g_checks += checks;
        group_end("gfx");
    }
#if MG_GUEST_CODE
    GROUP("proxies", test_proxies());
    if (can_run) {
#if MG_ARCH_ARM32
#if !MG_HOST_WINDOWS
        /* (First, while this process has few threads of its own: the test forks.) */
        GROUP("chromium_oom_end", test_chromium_oom_end());
#endif
        GROUP("mechanisms", test_mechanisms());
        GROUP("suspend_arm", test_suspend_arm());
#endif
        if (libdir) {
            GROUP("guest", test_guest(libdir, scratch));
            GROUP("guest_sqlite", test_guest_sqlite(libdir, scratch));
            GROUP("app", test_app(libdir));
            GROUP("dvm", test_dvm(libdir, scratch, true));
#if MG_ARCH_ARM32
            GROUP("guest_arm", test_guest_arm(scratch));
#else
            GROUP("guest_packed", test_guest_packed(scratch));
#endif
        } else {
            GROUP("dvm", test_dvm(NULL, scratch, false));
        }
    } else {
        g_failed++;
        say("FAIL: executable memory was refused; guest code cannot run");
        GROUP("dvm", test_dvm(libdir, scratch, false));
    }
#else
    (void)can_run;
    say("(this build runs no guest code -- MSVC's x64 build, Windows' convention: the guest-code tests are skipped)");
    GROUP("dvm", test_dvm(libdir, scratch, false));
#endif
    /* What the libraries still loaded (Android's libcore's among them, with --dvm-android) have filled of their code (ld/mg_ld_text.c). */
    {
        char texts[600];
        u64 bytes = 0, filled = 0, shared = 0;
        mg_ld_text_totals(&bytes, &filled, &shared);
        if (mg_ld_text_describe(texts, sizeof(texts)))
            say("libraries' code at the end: %u KB filled of %u KB; %s", (unsigned)(filled >> 10), (unsigned)(bytes >> 10), texts);
    }
    say("%d checks, %d failed", g_checks, g_failed);
    return g_failed;
}
