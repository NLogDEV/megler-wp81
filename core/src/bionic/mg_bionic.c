/* The symbol registry, errno, guest threads' state and system properties. */
#include "mg_bionic.h"

#include "../mg_core.h"

#include "../ld/mg_ld_internal.h"
#include "../dvm/mg_dvm_internal.h"
#include "../ndk/mg_egl.h"
#include "../run/mg_run.h"

/* --------------------------------------------------------------- registry */

#define REG_SLOTS 8192                  /* a power of two, several times the number of symbols */
static mg_sym g_reg[REG_SLOTS];
static u32 g_reg_count;
static bool g_inited;

static u32 name_hash(const char *s)
{
    u32 h = 2166136261u;
    for (; *s; s++) h = (h ^ (u8)*s) * 16777619u;
    return h;
}

/* Apps install inline hooks on these libc entry points. Give each name its
 * own guest mapping rather than exposing writable pages of the host image.
 * The NOP prefix can be copied into a hook's trampoline without relocation;
 * the tail jump preserves arguments, flags, lr and the caller's stack.
 * Separate pages also keep a protection change to one entry off the others.
 * The mmap layer supplies the existing write/execute fault transitions.
 */
static void make_hookable_exports(void)
{
#if MG_HOST_ARM32
    static const char *const names[] = { "abort", "signal", "bsd_signal", "sysv_signal", "sigaction" };
    size_t n;
    for (n = 0; n < MG_COUNT(names); ++n) {
        u32 slot = name_hash(names[n]) & (REG_SLOTS - 1);
        u8 *code;
        unsigned off;
        while (g_reg[slot].name && strcmp(g_reg[slot].name, names[n])) slot = (slot + 1) & (REG_SLOTS - 1);
        if (!g_reg[slot].name) mg_fatal("bionic: missing hookable export %s", names[n]);
        code = mg_g_mmap2(NULL, MG_PAGE, 3, 0x22, -1, 0); /* private anonymous RW */
        if (code == (void *)(mg_addr)-1) mg_fatal("bionic: cannot map entry for %s", names[n]);
        for (off = 0; off < 32; off += 2) mg_wr16(code + off, 0xBF00); /* nop */
        mg_wr16(code + 32, 0xF8DF); /* ldr.w pc, [pc, #0] */
        mg_wr16(code + 34, 0xF000);
        mg_wr32(code + 36, (u32)(mg_addr)g_reg[slot].addr);
        if (!mg_mem_protect(code, MG_PAGE, MG_PROT_RX)) mg_fatal("bionic: cannot seal entry for %s", names[n]);
        mg_icache_flush(code, MG_PAGE);
        g_reg[slot].addr = (void *)((mg_addr)code | 1u);
    }
#endif
}

void mg_bionic_register(const mg_sym *table)
{
    for (; table->name; table++) {
        u32 i = name_hash(table->name) & (REG_SLOTS - 1);
        while (g_reg[i].name && strcmp(g_reg[i].name, table->name)) i = (i + 1) & (REG_SLOTS - 1);
        if (!g_reg[i].name) {
            if (++g_reg_count > REG_SLOTS * 3 / 4) mg_fatal("bionic: symbol registry is full");
            g_reg[i].name = table->name;
        }
        /* A later table overrides an earlier one: a driver may replace a system function. A host function goes in as the
           address guest code may call (mg_host_entry: on iOS, one that keeps the guest's r9). */
        g_reg[i].addr = mg_host_entry(table->addr);
    }
}

void *mg_bionic_find(const char *name)
{
    u32 i = name_hash(name) & (REG_SLOTS - 1);
    while (g_reg[i].name) {
        if (!strcmp(g_reg[i].name, name)) return g_reg[i].addr;
        i = (i + 1) & (REG_SLOTS - 1);
    }
    return NULL;
}

void mg_bionic_each(void (*cb)(const char *name, void *addr, void *user), void *user)
{
    u32 i;
    for (i = 0; i < REG_SLOTS; i++)
        if (g_reg[i].name && g_reg[i].addr) cb(g_reg[i].name, g_reg[i].addr, user);
}

static bool g_art_runtime;
void mg_bionic_set_art_runtime(bool art) { g_art_runtime = art; }
bool mg_bionic_art_runtime(void) { return g_art_runtime; }

bool mg_bionic_is_system_lib(const char *soname)
{
    static const char *const libs[] = {
        "libc.so", "libm.so", "libdl.so", "liblog.so", "libandroid.so", "libEGL.so", "libGLESv1_CM.so", "libGLESv2.so", "libGLESv3.so",
        "libOpenSLES.so", "libz.so", "libjnigraphics.so", "libstdc++.so", "libOpenMAXAL.so", "libmediandk.so", "libaaudio.so",
        "libnativewindow.so", "libcamera2ndk.so", "libvulkan.so", "libamidi.so", "libbinder_ndk.so", "libsync.so", "libneuralnetworks.so",
        /* The WebView's platform support, whose natives drivers/mg_java_webview.c answers: the WebView loads it by name. */
        "libwebviewchromium_plat_support.so",
        /* Part of Android's runtime, which libcore's libopenjdk.so imports from: answered by dvm/mg_dvm_jvm.c. */
        "libopenjdkjvm.so",
    };
    size_t i;
    /* Under ART, its own libopenjdkjvm.so is loaded (mg_bionic_set_art_runtime). */
    if (g_art_runtime && !strcmp(soname, "libopenjdkjvm.so")) return false;
    for (i = 0; i < MG_COUNT(libs); i++)
        if (!strcmp(soname, libs[i])) return true;
    return false;
}

/* ------------------------------------------------------------------ errno */

int *mg_errno_ptr(void) { return &mg_gthread_self()->gerrno; }
void mg_set_errno(int guest_errno) { mg_gthread_self()->gerrno = guest_errno; }

int mg_errno_of(int host_err)
{
    switch (host_err) {
    case MG_E_OK: return 0;
    case MG_E_NOENT: return GE_NOENT;
    case MG_E_ACCESS: return GE_ACCES;
    case MG_E_EXIST: return GE_EXIST;
    case MG_E_NOTDIR: return GE_NOTDIR;
    case MG_E_ISDIR: return GE_ISDIR;
    case MG_E_NOSPC: return GE_NOSPC;
    case MG_E_INVAL: return GE_INVAL;
    case MG_E_NOTEMPTY: return GE_NOTEMPTY;
    case MG_E_BUSY: return GE_BUSY;
    case MG_E_XDEV: return GE_XDEV;
    default: return GE_IO;
    }
}

/* ----------------------------------------------------------- guest threads */

static mg_lock g_thread_lock = MG_LOCK_NAMED("the guest threads' lock");
static u8 g_tid_used[4096];             /* a bit per thread id; ids are reused, as the kernel's are */
static mg_gthread *g_tid_thread[32761];  /* the live thread of each id in use */
static i32 g_tid_next = 1;
/* Who holds g_thread_lock, since when and where (the hang report): taken and let go only through these two. */
static mg_holder g_thread_hold = MG_HOLDER_INIT;

static void thread_lock(const char *site)
{
    mg_lock_acquire(&g_thread_lock);
    mg_holder_take(&g_thread_hold, site);
}

static void thread_unlock(void)
{
    mg_holder_let_go(&g_thread_hold);
    mg_lock_release(&g_thread_lock);
}

i32 mg_gthread_take_tid(mg_gthread *thread)
{
    i32 n;
    /* (A wait for the lock is noted, with where its holder took it: a thread's start waits here.) */
    if (!mg_lock_try(&g_thread_lock)) {
        const char *held_for = g_thread_hold.what;
        const u64 from = mg_time_monotonic_ns();
        mg_lock_acquire(&g_thread_lock);
        thread->tid_waited_ns = mg_time_monotonic_ns() - from;
        thread->tid_waited_for = held_for;
    }
    mg_holder_take(&g_thread_hold, "mg_gthread_take_tid");
    for (n = 0; n < 32760; n++) {
        i32 t = g_tid_next;
        g_tid_next = g_tid_next >= 32760 ? 1 : g_tid_next + 1;
        if (!(g_tid_used[t >> 3] & (1 << (t & 7)))) {
            g_tid_used[t >> 3] |= (u8)(1 << (t & 7));
            g_tid_thread[t] = thread;
            thread_unlock();
            return t;
        }
    }
    thread_unlock();
    mg_fatal("bionic: out of thread ids");
}

/*
 * The threads' stacks by how deep each has been used (mg_mem_touched_from: the pages touched of a stack committed whole and
 * touched only as it grows), the deepest first, said in `out`. ART gives each of its threads a stack of its own size and 1
 * MB more for native code (Thread::FixStackSize): Facebook's 243 threads held 213 MB of addresses under ART on 0.1.0.938,
 * 110 MB under Megler's own runtime; what they use says how much of that they need.
 */
typedef struct { char name[32]; i32 tid; void *lo, *hi; } stack_seen;
typedef struct { stack_seen *v; int n, cap; } stacks_seen;

static void stack_note(mg_gthread *t, void *user)
{
    stacks_seen *s = (stacks_seen *)user;
    if (!t->stack_lo || !t->stack_hi || s->n == s->cap) return;
    memcpy(s->v[s->n].name, t->name, sizeof(s->v[s->n].name));
    s->v[s->n].name[sizeof(s->v[s->n].name) - 1] = 0;
    s->v[s->n].tid = t->tid;
    s->v[s->n].lo = t->stack_lo;
    s->v[s->n].hi = t->stack_hi;
    s->n++;
}

void mg_stacks_census(char *out, size_t cap)
{
    enum { MOST = 1024, SAY = 6 };
    stacks_seen s;
    u32 *used;
    u64 reserved = 0;
    u32 buckets[6] = { 0 }, deepest_kb = 0;
    int i, j, said, unknown = 0;
    size_t at = 0;
    static const u32 limits_kb[] = { 32, 64, 128, 256, 512 };
    out[0] = 0;
    s.cap = MOST;
    s.n = 0;
    s.v = (stack_seen *)malloc(sizeof(*s.v) * MOST);
    used = (u32 *)malloc(sizeof(*used) * MOST);
    if (!s.v || !used) { free(s.v); free(used); return; }
    mg_gthreads_each(stack_note, &s);
    for (i = 0; i < s.n; i++) {
        const i64 u = mg_mem_touched_from(s.v[i].lo, s.v[i].hi);
        reserved += (u64)((u8 *)s.v[i].hi - (u8 *)s.v[i].lo);
        if (u < 0) { unknown++; used[i] = 0; continue; }
        used[i] = (u32)((u64)u >> 10);
        if (used[i] > deepest_kb) deepest_kb = used[i];
        for (j = 0; j < 5 && used[i] > limits_kb[j]; j++) {}
        buckets[j]++;
    }
    at += (size_t)snprintf(out + at, cap > at ? cap - at : 0, "%d threads' stacks, %u MB of addresses; by the most each has used: 32 KB or less %u, "
                           "64 %u, 128 %u, 256 %u, 512 %u, more %u%s; the deepest", s.n, (unsigned)(reserved >> 20), buckets[0], buckets[1], buckets[2],
                           buckets[3], buckets[4], buckets[5], unknown ? " (some the host could not say)" : "");
    for (said = 0; said < SAY && said < s.n && at < cap; said++) {
        int best = said;
        stack_seen t;
        u32 tu;
        for (j = said + 1; j < s.n; j++) if (used[j] > used[best]) best = j;
        t = s.v[said]; s.v[said] = s.v[best]; s.v[best] = t;
        tu = used[said]; used[said] = used[best]; used[best] = tu;
        at += (size_t)snprintf(out + at, cap > at ? cap - at : 0, "%s %s (%d) %u KB of %u", said ? "," : "", s.v[said].name[0] ? s.v[said].name : "?",
                               (int)s.v[said].tid, (unsigned)used[said], (unsigned)(((u8 *)s.v[said].hi - (u8 *)s.v[said].lo) >> 10));
    }
    /* (And the main thread's and the render thread's, wherever they stand.) */
    for (i = 0; i < s.n && at < cap; i++)
        if (i >= SAY && (s.v[i].tid == 1 || !strcmp(s.v[i].name, "RenderThread")))
            at += (size_t)snprintf(out + at, cap > at ? cap - at : 0, "; %s (%d) %u KB of %u", s.v[i].name[0] ? s.v[i].name : "?", (int)s.v[i].tid,
                                   (unsigned)used[i], (unsigned)(((u8 *)s.v[i].hi - (u8 *)s.v[i].lo) >> 10));
    /* (And the stacks of native code's threads made smaller than they asked for: mg_pthread.c, stack_capped.) */
    if (at + 3 < cap) {
        char capped[300];
        if (mg_pthread_stack_cap_said(capped, sizeof(capped))) at += (size_t)snprintf(out + at, cap - at, "; %s", capped);
    }
    (void)deepest_kb;
    free(s.v);
    free(used);
}

void mg_gthreads_each(void (*fn)(mg_gthread *t, void *user), void *user)
{
    int i;
    thread_lock("mg_gthreads_each");
    for (i = 1; i < (int)MG_COUNT(g_tid_thread); i++)
        if (g_tid_thread[i]) fn(g_tid_thread[i], user);
    thread_unlock();
}

/*
 * (Sent under the threads' lock, so that the thread cannot end and its record go meanwhile; mg_signal_send takes no lock of
 * the threads'. The caller's own thread is never sent to here: its handler would run under the lock.)
 */
int mg_gthread_signal_tid(i32 tid, int sig)
{
    mg_gthread *t, *self = mg_gthread_self();   /* (first: a thread's first call makes its record, under the lock) */
    int r;
    if (tid <= 0 || tid >= (i32)MG_COUNT(g_tid_thread)) return 3;      /* ESRCH */
    thread_lock("mg_gthread_signal_tid");
    t = g_tid_thread[tid];
    r = !t ? 3 : t == self ? GE_INVAL : mg_signal_send(t, sig);
    thread_unlock();
    return r;
}

void mg_gthread_release_tid(i32 tid)
{
    thread_lock("mg_gthread_release_tid");
    g_tid_used[tid >> 3] &= (u8)~(1 << (tid & 7));
    g_tid_thread[tid] = NULL;
    thread_unlock();
}

/* Threads that would not take the hardware breakpoints when they were asked: asked again every 20 ms for two seconds. */
typedef struct bp_retry {
    mg_thread **host;
    i32 *tids;
    int n;
} bp_retry;

static MG_HOSTCB void bp_retry_main(void *arg)
{
    bp_retry *r = (bp_retry *)arg;
    int i, k, left = r->n;
    for (k = 0; k < 100 && left; k++) {
        mg_sleep_ns(20000000ull);
        for (i = 0; i < r->n; i++) {
            if (!r->host[i] || !mg_breakpoints_arm(r->host[i])) continue;
            mg_info("ld: guest thread %d took the hardware breakpoints, asked again %d times", (int)r->tids[i], k + 1);
            r->host[i] = NULL;
            left--;
        }
    }
    for (i = 0; i < r->n; i++)
        if (r->host[i]) mg_warn("ld: guest thread %d never took the hardware breakpoints: %s", (int)r->tids[i], mg_breakpoints_why());
    free(r->host);
    free(r->tids);
    free(r);
}

void mg_gthreads_arm_breakpoints(void)
{
    mg_thread **host = (mg_thread **)mg_alloc(sizeof(mg_thread *) * MG_COUNT(g_tid_thread));
    i32 *tids = (i32 *)mg_alloc(sizeof(i32) * MG_COUNT(g_tid_thread));
    mg_thread *self = mg_thread_current();
    int i, k, n = 0, armed = 0, missed = 0;
    char said[200];
    size_t used = 0;
    /* (A host thread's record lives as long as the process: taken under the lock, used after it.) */
    thread_lock("mg_gthreads_arm_breakpoints");
    for (i = 1; i < (int)MG_COUNT(g_tid_thread); i++) {
        mg_gthread *g = g_tid_thread[i];
        if (g && g->sig_thread && g->sig_thread != self) {
            tids[n] = g->tid;
            host[n++] = g->sig_thread;
        }
    }
    thread_unlock();
    mg_gthread_take_breakpoints(mg_gthread_self());
    said[0] = 0;
    for (i = 0; i < n; i++) {
        /* A thread not stopped the first time is asked again (one that has ended answers no each time). Each that still
           has not got them takes them itself, at its next call of native code from Java (mg_gthread_take_breakpoints). */
        bool ok = false;
        for (k = 0; k < 3 && !ok; k++) {
            if (k) mg_thread_yield();
            ok = mg_breakpoints_arm(host[i]);
        }
        if (ok) {
            armed++;
        } else {
            missed++;
            mg_warn("ld: guest thread %d did not take the hardware breakpoints: %s", (int)tids[i], mg_breakpoints_why());
            if (used + 16 < sizeof(said)) used += (size_t)snprintf(said + used, sizeof(said) - used, "%s%d", used ? ", " : "", (int)tids[i]);
            /* Kept, for the thread that asks them again a while (bp_retry_main). */
            host[missed - 1] = host[i];
            tids[missed - 1] = tids[i];
        }
    }
    if (missed) {
        bp_retry *r = (bp_retry *)mg_alloc(sizeof(*r));
        r->host = host;
        r->tids = tids;
        r->n = missed;
        mg_thread *th = mg_thread_start(bp_retry_main, r, 64u << 10, "breakpoints");
        if (th) {
            mg_thread_detach(th);
            host = NULL;
            tids = NULL;
        } else {
            free(r);
        }
    }
    free(host);
    free(tids);
    mg_info("ld: %d hardware breakpoints given to this thread and %d other guest threads", mg_breakpoint_count(), armed);
    if (missed)
        mg_warn("ld: %d guest threads did not take the hardware breakpoints, stopped (threads %s): each takes them itself at its "
                "next call of native code from Java", missed, said);
}

/*
 * An Android nice value as the host's priority. Android's audio threads (THREAD_PRIORITY_AUDIO, -16 and below) are the
 * most urgent here too; the display's (-4 and below) above normal; other urgent ones normal; 0 an app's own, normal (below
 * normal only with the flag app-threads-below-normal: mg_app_threads_give_way); the background's (10 and up) lowest. Before
 * this, nothing an app asked was done: every thread of an app ran below the shell's, its audio ones too, and TikTok Lite's
 * player, short of time, left 15 % of the mixer's blocks silent.
 */
static int priority_of_nice(int nice)
{
    if (nice <= -16) return 2;
    if (nice <= -4) return 1;
    if (nice < 0) return 0;
    if (nice < 10) return mg_app_threads_give_way() ? -1 : 0;
    return -2;
}

/*
 * The app's UI thread (mg_gthread_set_ui): at nice 0 to 9 it runs at normal, not below. Facebook lifts its main thread to
 * nice -10 and puts it back to 0 again and again; each time, below normal, it lost its core at once to every thread above
 * that -- Windows takes the core from a thread that lowers itself whenever a ready one is above it, and runs it again only
 * when none is -- and waited for a core in Process.setThreadPriority itself: 2 to 17% of its samples in native methods were
 * there (the HP Elite x3, 0.1.0.881). Linux lowers the weight of a thread whose nice value goes up, and it keeps running
 * until its share is used; Android runs the app in front's UI thread at nice -10 besides (TOP_APP_PRIORITY_BOOST). The app's
 * other threads at nice 0 stay below normal, under it, as nice 0 threads of other apps are under an app in front's on
 * Android.
 */
static mg_thread *volatile g_ui_host;

/*
 * On QNX, whose priorities are strict and whose threads of one priority take turns of 4 ms, the UI thread at nice 0 to 9 is
 * above normal, as the app in front's is on Android: the app's other threads at normal stay out of its way
 * (mg_thread_set_priority in mg_host_posix.c).
 */
void mg_gthread_set_ui(mg_gthread *t)
{
    g_ui_host = t ? t->sig_thread : NULL;
#if defined(__QNXNTO__)
    if (t && t == mg_gthread_self()) mg_thread_set_priority(NULL, mg_gthread_level_of_nice(g_ui_host, t->nice));
#endif
}

int mg_gthread_level_of_nice(const mg_thread *host, int nice)
{
    const int level = priority_of_nice(nice);
#if defined(__QNXNTO__)
    if (host && host == g_ui_host && nice < 10 && level < 1) return 1;
#endif
    return host && host == g_ui_host && nice < 10 && level < 0 ? 0 : level;
}

void mg_gthread_set_nice(mg_gthread *t, int nice)
{
    mg_thread *host = t->sig_thread;
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;
    t->nice = nice;
    if (t == mg_gthread_self()) mg_thread_set_priority(NULL, mg_gthread_level_of_nice(host, nice));
    else if (host) mg_thread_set_priority(host, mg_gthread_level_of_nice(host, nice));
}

/*
 * Another thread's nice value, the thread known by its host thread (a Java thread's, mg_dvm_host_of_peer): what Android's
 * Process.setThreadPriority(tid, priority) and getThreadPriority(tid) do for any thread of the app's. Under the threads' lock,
 * which keeps the record while it is set; a host thread that is no guest thread's is left as it is (false, or `none`).
 */
bool mg_gthread_set_nice_of_host(mg_thread *h, int nice)
{
    int i;
    bool found = false;
    if (!h) return false;
    thread_lock("mg_gthread_set_nice_of_host");
    for (i = 1; i < (int)MG_COUNT(g_tid_thread) && !found; i++) {
        if (!g_tid_thread[i] || g_tid_thread[i]->sig_thread != h) continue;
        mg_gthread_set_nice(g_tid_thread[i], nice);
        found = true;
    }
    thread_unlock();
    return found;
}

int mg_gthread_nice_of_host(mg_thread *h, int none)
{
    int i, nice = none;
    if (!h) return none;
    thread_lock("mg_gthread_nice_of_host");
    for (i = 1; i < (int)MG_COUNT(g_tid_thread); i++)
        if (g_tid_thread[i] && g_tid_thread[i]->sig_thread == h) {
            nice = g_tid_thread[i]->nice;
            break;
        }
    thread_unlock();
    return nice;
}

void mg_gthread_feeds_audio(void)
{
    /* (As Android's own players run their feeding thread: ExoPlayer's at THREAD_PRIORITY_AUDIO.) */
    mg_gthread *t = mg_gthread_self();
    if (t->nice > -16) {
        mg_info("audio: guest thread %d feeds a track: it runs at an audio thread's priority from now on", (int)t->tid);
        mg_gthread_set_nice(t, -16);
    }
}

bool mg_gthread_name_of_host(const mg_thread *h, char *out, size_t cap, i32 *tid)
{
    int i;
    bool found = false;
    if (!cap) return false;
    out[0] = 0;
    if (tid) *tid = 0;
    if (!h) return false;
    thread_lock("mg_gthread_name_of_host");
    for (i = 1; i < (int)MG_COUNT(g_tid_thread) && !found; i++)
        if (g_tid_thread[i] && g_tid_thread[i]->sig_thread == h) {
            mg_strlcpy(out, g_tid_thread[i]->name, cap);
            if (tid) *tid = i;
            found = true;
        }
    thread_unlock();
    return found;
}

mg_thread *mg_gthread_host_of_tid(i32 tid)
{
    /* (A host thread's record lives as long as the process; the guest thread's goes at its join, hence the lock.) */
    mg_thread *h = NULL;
    thread_lock("mg_gthread_host_of_tid");
    if (tid > 0 && tid < (i32)MG_COUNT(g_tid_thread) && g_tid_thread[tid]) h = g_tid_thread[tid]->sig_thread;
    thread_unlock();
    return h;
}

/*
 * The flag trace-cpu (mg_run.c starts it with the app): every five seconds, how much of the processor the app had -- the
 * process, in the phone's cores -- and the eight of its threads that had the most, each by its id and name as a share of
 * one core. Whether an app that is slow is held by one thread (near a whole core, while the process has a quarter of a
 * four-core phone) or by all of them. A thread is counted here once it has run guest code (a Java thread that never
 * called native code is in the process's figure only). And the memory then: what the app has in use against its limit,
 * what its textures held come to (ndk/mg_gltex.c), its address space (free, the largest free stretch, committed), and the
 * graphics memory ANGLE's device has used against its budget, and how much of it the app's OpenGL objects are, as ANGLE
 * counts them (its buffers, textures and renderbuffers) -- an app that ends out of memory is followed there. At most
 * 2000 lines a run.
 */
#define CPU_TOP 8

static volatile i32 g_stacks_round;

typedef struct cpu_use {
    i32 tid;
    u64 ns;
    char name[32];
} cpu_use;

/* Each live guest thread's processor time now, by id; `before` and `host` keep the last round's, `top` the most since. */
static int cpu_round(u64 *before, mg_thread **host, cpu_use *top, int *threads)
{
    int i, k, n = 0;
    *threads = 0;
    thread_lock("cpu_round");
    for (i = 1; i < (int)MG_COUNT(g_tid_thread); i++) {
        mg_gthread *g = g_tid_thread[i];
        mg_thread *h = g ? g->sig_thread : NULL;
        u64 ns, d;
        if (!h) continue;
        ++*threads;
        ns = mg_thread_cpu_ns(h);
        /* (An id used again by another thread: that thread's time from its start, which is within the round.) */
        d = host[i] == h && ns >= before[i] ? ns - before[i] : ns;
        before[i] = ns;
        host[i] = h;
        if (!top) continue;
        for (k = n; k > 0 && top[k - 1].ns < d; k--)
            if (k < CPU_TOP) top[k] = top[k - 1];
        if (k < CPU_TOP) {
            top[k].tid = i;
            top[k].ns = d;
            mg_strlcpy(top[k].name, g->name, sizeof(top[k].name));
            if (n < CPU_TOP) n++;
        }
    }
    thread_unlock();
    return n;
}

static MG_HOSTCB void cpu_observer(void *unused)
{
    u64 *before = (u64 *)mg_alloc(sizeof(u64) * MG_COUNT(g_tid_thread));
    mg_thread **host = (mg_thread **)mg_alloc(sizeof(mg_thread *) * MG_COUNT(g_tid_thread));
    u64 last = mg_time_monotonic_ns(), last_process = mg_process_cpu_ns();
    int lines = 0, cores = mg_cpu_count(), threads;
    (void)unused;
    cpu_round(before, host, NULL, &threads);
    while (lines++ < 2000) {
        cpu_use top[CPU_TOP];
        char text[900];
        size_t at;
        u64 now, process, span;
        int n, i;
        mg_sleep_ns(5000000000ull);
        n = cpu_round(before, host, top, &threads);
        now = mg_time_monotonic_ns();
        process = mg_process_cpu_ns();
        span = now - last > 0 ? now - last : 1;
        at = (size_t)snprintf(text, sizeof(text), "cpu: %.1f s: the process had %.2f of the phone's %d cores (%.0f %%); of its %d threads that ran guest code, the most:",
                              (double)span / 1e9, (double)(process - last_process) / (double)span, cores,
                              100.0 * (double)(process - last_process) / (double)span / (cores > 0 ? cores : 1), threads);
        /* (A thread with less than a hundredth of a core is not named.) */
        for (i = 0; i < n && at + 64 < sizeof(text) && (i == 0 || top[i].ns * 100 >= span); i++)
            at += (size_t)snprintf(text + at, sizeof(text) - at, "%s %d \"%s\" %.2f", i ? "," : "", (int)top[i].tid, top[i].name, (double)top[i].ns / (double)span);
        {
            u32 free_mb = 0, largest = 0, reserved = 0, committed = 0, gpu_used = 0, gpu_budget = 0, objects = 0;
            at += (size_t)snprintf(text + at, sizeof(text) - at, "; memory: %u MB in use of %u, textures held %u MB", (unsigned)(mg_mem_usage() >> 20),
                                   (unsigned)(mg_mem_limit() >> 20), (unsigned)(mg_gltex_held_bytes() >> 20));
            if (mg_host_address_space(&free_mb, &largest, &reserved, &committed) && at < sizeof(text))
                at += (size_t)snprintf(text + at, sizeof(text) - at, ", addresses %u MB free (the largest stretch %u), %u committed", (unsigned)free_mb,
                                       (unsigned)largest, (unsigned)committed);
            if (mg_egl_gpu_memory(&gpu_used, &gpu_budget) && at < sizeof(text))
                at += (size_t)snprintf(text + at, sizeof(text) - at, ", graphics memory %u of %u MB", (unsigned)gpu_used, (unsigned)gpu_budget);
            /* (Of it, the app's OpenGL objects as ANGLE counts them: the rest is the shell's drawing, the surfaces, the driver's.) */
            if (mg_egl_objects_memory(&objects) && at < sizeof(text))
                snprintf(text + at, sizeof(text) - at, " (the app's OpenGL objects %u)", (unsigned)objects);
        }
        mg_info("%s", text);
        last = now;
        last_process = process;
    }
    free(before);
    free(host);
}

/*
 * The flag trace-native-stacks: every ten seconds, where each of the app's threads that run guest code is -- its pc, its
 * lr and what its stack holds that looks like a way back into a library -- the way a crash report says where the thread
 * that faulted was. Not an unwinding, but it names the function a thread is in and who called it: where a game that
 * stands still waits, and on what. Each thread is stopped only while its registers and the top 8 KB of its stack are
 * copied; what the words are is worked out after it goes on. The round holds the runtime's lock, as the collector and
 * trace-stacks do while they stop threads. Only on Windows (the phone), where a thread is stopped by SuspendThread
 * whatever it is doing: elsewhere mg_thread_suspend sends a signal and waits for its handler, and a guest thread may hold
 * that signal back -- the collector stops Java threads only, which never do; the data app's run under qemu stood still
 * on one. There a round says only that it does not look. At most 60 threads a round, 1500 lines a run.
 */
#define STACK_WORDS 2048

typedef struct native_stack {
    i32 tid;
    char name[32];
    mg_addr pc, lr;
    mg_addr words[STACK_WORDS];
    int nwords;
} native_stack;

/* "lib+0x1234" for an address of a library of the app's or a module of the host's; false for neither. */
static bool code_at(mg_addr a, char *out, size_t size)
{
    const char *lib = NULL;
    const void *sym = NULL, *base = NULL;
    char module[96];
    mg_addr mbase = 0;
    a = MG_CODE_ADDR(a);
    if (a < 0x10000) return false;
    if (mg_ld_is_guest_code(a)) {
        mg_ld_symbol_at((const void *)a, &lib, &sym, &base);
        if (!lib || !base) return false;
        snprintf(out, size, "%s+0x%x", lib, (unsigned)(a - (mg_addr)base));
        return true;
    }
    if (mg_host_module_at(a, module, sizeof(module), &mbase) && a != mbase) {
        snprintf(out, size, "%s+0x%x", module, (unsigned)(a - mbase));
        return true;
    }
    return false;
}

/* One round: at most `most` threads (stacks has room for them), said while *lines is under `limit`. */
static void stacks_round(native_stack *stacks, int most, int *lines, int limit)
{
    int n = 0, i, k;
#if !MG_HOST_WINDOWS
    (void)most;
    (void)limit;
    if (!*lines) mg_info("stacks: native threads are not looked at on this host (a thread is stopped by a signal here, which it may hold back)");
    ++*lines;
    return;
#endif
    mg_dvm_lock();
    thread_lock("stacks_round");
    for (i = 1; i < (int)MG_COUNT(g_tid_thread) && n < most; i++) {
        mg_gthread *g = g_tid_thread[i];
        mg_thread *h = g ? g->sig_thread : NULL;
        mg_thread_regs regs;
        native_stack *s = &stacks[n];
        if (!h || h == mg_thread_current() || !mg_thread_suspend(h, &regs)) continue;
        s->tid = i;
        mg_strlcpy(s->name, g->name, sizeof(s->name));
        s->pc = regs.pc;
        s->lr = MG_ARCH_ARM32 && regs.n > 13 ? regs.r[13] : 0;
        s->nwords = 0;
        if (g->stack_lo && g->stack_hi && regs.sp >= (mg_addr)g->stack_lo && regs.sp < (mg_addr)g->stack_hi) {
            mg_addr top = (mg_addr)g->stack_hi, at = regs.sp & ~(mg_addr)(sizeof(mg_addr) - 1);
            s->nwords = (int)((top - at) / sizeof(mg_addr) < STACK_WORDS ? (top - at) / sizeof(mg_addr) : STACK_WORDS);
            memcpy(s->words, (const void *)at, (size_t)s->nwords * sizeof(mg_addr));
        }
        mg_thread_resume(h);
        n++;
    }
    thread_unlock();
    mg_dvm_unlock();
    for (i = 0; i < n && *lines < limit; i++) {
        native_stack *s = &stacks[i];
        char text[900], where[128];
        size_t at;
        int found = 0;
        mg_addr last = 0;
        at = (size_t)snprintf(text, sizeof(text), "stacks: native thread %d \"%s\": pc ", (int)s->tid, s->name);
        at += (size_t)snprintf(text + at, sizeof(text) - at, "%s", code_at(s->pc, where, sizeof(where)) ? where : "?");
        at += (size_t)snprintf(text + at, sizeof(text) - at, ", lr %s; on the stack:", code_at(s->lr, where, sizeof(where)) ? where : "?");
        for (k = 0; k < s->nwords && found < 14 && at + 64 < sizeof(text); k++) {
            mg_addr w = MG_CODE_ADDR(s->words[k]);
            if (w == last || !code_at(w, where, sizeof(where))) continue;
            at += (size_t)snprintf(text + at, sizeof(text) - at, "%s %s", found ? "," : "", where);
            last = w;
            found++;
        }
        mg_info("%s", text);
        ++*lines;
    }
}

static MG_HOSTCB void stacks_observer(void *unused)
{
    native_stack *stacks = (native_stack *)mg_alloc(sizeof(native_stack) * 60);
    int lines = 0;
    (void)unused;
    while (lines < 1500) {
        mg_sleep_ns(10000000000ull);
        if (lines < 1500 && mg_atomic_add(&g_stacks_round, 1) >= 0) mg_info("stacks: native round, every thread that runs guest code (the flag trace-native-stacks)");
        stacks_round(stacks, 60, &lines, 1500);
    }
    free(stacks);
}

/*
 * Where every thread is now, once (mg_core.c, megler_say_stacks: the shell's flag ui-stacks-<n>, set while the app runs):
 * every Java thread's stack (mg_dvm_stacks_say), then a native round of every thread that runs guest code. Where an app that
 * stands still waits, asked for when it does: trace-stacks and trace-native-stacks are read at the start and have said
 * their lines in the first minutes -- TikTok Lite stood still at a swipe after eight (0.1.0.916), nothing of its threads
 * said by then. On a thread of its own, the caller (the shell's UI thread) not held while threads are stopped and said.
 */
static MG_HOSTCB void stacks_now(void *unused)
{
    enum { MOST = 256 };
    native_stack *stacks;
    int lines = 0;
    (void)unused;
    mg_dvm_stacks_say();
    stacks = (native_stack *)malloc(sizeof(native_stack) * MOST);
    if (!stacks) {
        mg_warn("stacks: no memory for the native threads' round");
        return;
    }
    mg_info("stacks: native round now, every thread that runs guest code (asked for while the app runs)");
    stacks_round(stacks, MOST, &lines, MOST);
    free(stacks);
}

void mg_bionic_stacks_now(void)
{
    mg_thread *t = mg_thread_start(stacks_now, NULL, 64u * 1024u, "stacks-now");
    if (t) mg_thread_detach(t);
    else mg_warn("stacks: the thread that says them could not start");
}

void mg_bionic_native_stacks_start(void)
{
    static volatile i32 started;
    mg_thread *t;
    if (mg_atomic_xchg(&started, 1)) return;
#if !MG_HOST_WINDOWS
    /* (Said at once, not at the first round ten seconds on: a run may be over before it.) */
    mg_info("stacks: native threads are not looked at on this host (a thread is stopped by a signal here, which it may hold back)");
    return;
#endif
    t = mg_thread_start(stacks_observer, NULL, 64u * 1024u, "native-stacks-observer");
    if (t) mg_thread_detach(t);
}

/*
 * The flag trace-profile: where the app's busiest threads spend their time, sampled -- what a game that is slow with
 * the graphics processor idle is doing instead. Every second the three guest threads that had the most of the processor
 * (a tenth of a core at least) are chosen, and each is stopped about sixty times a second for as long as its pc and the
 * top 8 KB of its stack take to copy (no lock is taken while it is stopped). A sample whose pc is in the system's own
 * code (ntdll, KERNELBASE, kernel32, and win32u, whose system calls are the graphics driver's into the kernel) is a wait --
 * a thread stopped in a system call is in the kernel, blocked nearly always -- and
 * is put to the first return address on its stack that is neither the system's nor the layer's (Megler.exe, whose locks
 * and condition variables the app's waits go through): what it waits for, in ANGLE, the driver or the app. And every
 * sample is put to the innermost frame of ANGLE's (libGLESv2.dll) it is under -- its pc, or the first return address
 * into ANGLE on its stack: the ANGLE function a stretch of time in Direct3D, the driver or the kernel below it is
 * spent for (a race of Asphalt 9's had two thirds of its render thread in the driver's calls into the kernel, which
 * alone says nothing of why). Every ten seconds the log says, for each thread sampled then, its share of a core and its
 * samples by module, running and waiting; and since the start the six addresses it ran at, waited from and was under
 * ANGLE at most. LocalState\profile.txt has every
 * address of every thread with its count, rewritten every ten seconds: tools/profile-names.py names them by function
 * with the build's maps (ANGLE's, the layer's, an app library's exported symbols). Only on Windows, as
 * trace-native-stacks. At most 1000 lines a run.
 */
#define PROF_THREADS 3
#define PROF_SLOTS 8192u
#define PROF_WORDS 2048
#define PROF_MODULES 96
#define PROF_TOP 6
#define PROF_CHAINS 4096u
#define PROF_CALLERS 3
/*
 * The flag trace-profile-stacks, beside trace-profile: each sample's pc and its callers as far as Windows unwinds them from
 * the copy of the thread's stack (mg_host_unwind: the frames of modules with unwinding tables -- ANGLE, Direct3D, the
 * driver, Windows' own -- up to the first without, the core's or an app's library), PROF_DEPTH at most, into
 * LocalState\profile-stacks.txt, a line each ("<thread id> <module> 0x<offset> <module> 0x<offset> ...", innermost first),
 * rewritten every ten seconds: what each of ANGLE's functions costs with everything below it (tools/profile-names.py
 * --stacks). At most PROF_STACK_WORDS words of them, then no more.
 */
#define PROF_DEPTH 32
#define PROF_STACK_WORDS (2u << 20)
static int g_pstack_on = -1;
static mg_addr *g_pstack;              /* each sample: its thread's id, how many addresses, the addresses */
static u32 g_pstack_used;

enum { PROF_OTHER, PROF_SYSTEM, PROF_LAYER };

typedef struct prof_module {
    char name[48];
    mg_addr base;
    int kind;
    bool gl;                           /* ANGLE's libGLESv2.dll: what a sample is "under" */
    bool mesa;                         /* Mesa's libgallium_wgl.dll: a sample in it has its callers unwound (chain) */
    int ncode;                         /* its executable sections (a DLL's, from its PE header); -1: an app's library, asked of the loader */
    mg_addr code_lo[4], code_hi[4];
} prof_module;

typedef struct prof_slot {
    i32 tid;                           /* 0: free */
    mg_thread *host;
    char name[32];
    u64 chosen_at;                     /* when it was last among the busiest */
    u32 samples, waits, unknown;       /* since it was first chosen; unknown: waits whose caller was not found */
    u32 w_samples, w_waits, w_unknown, w_run_unknown;   /* this window's */
    u64 w_cpu_ns;
    u32 w_run_mod[PROF_MODULES], w_wait_mod[PROF_MODULES];
    mg_addr run_addr[PROF_SLOTS], wait_addr[PROF_SLOTS], under_addr[PROF_SLOTS];
    u32 run_count[PROF_SLOTS], wait_count[PROF_SLOTS], under_count[PROF_SLOTS];
    /* Samples that ran in Mesa, by their pc and its PROF_CALLERS callers (mg_host_unwind), 0 where there were fewer. */
    mg_addr chain_addr[PROF_CHAINS][1 + PROF_CALLERS];
    u32 chain_count[PROF_CHAINS];
    u32 chains, chains_unwound;        /* samples in Mesa, and those of them with a caller found */
} prof_slot;

static prof_module *g_pmod;
static int g_npmod;
static u16 *g_ppage;                   /* each 64 KB of the address space: its module's index + 1; 0xFFFF none; 0 not looked at */
static volatile i32 g_prof_lines;

static bool prof_line_left(void) { return mg_atomic_add(&g_prof_lines, 1) <= 1000; }

static int prof_kind(const char *name)
{
    static const char *const system[] = { "ntdll.dll", "kernelbase.dll", "kernel32.dll", "win32u.dll" };
    char low[48];
    size_t i;
    for (i = 0; name[i] && i + 1 < sizeof(low); i++) low[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
    low[i] = 0;
    for (i = 0; i < MG_COUNT(system); i++)
        if (!strcmp(low, system[i])) return PROF_SYSTEM;
    return !strcmp(low, "megler.exe") ? PROF_LAYER : PROF_OTHER;
}

/* A DLL's executable sections, from the PE header Windows mapped at its base. (A word on a stack that points into a module
   is a return address only if it points into its code: one into its data -- a lock, a table -- is a pointer, and was taken
   for a frame of ANGLE's in half of a race's samples.) */
static void prof_code_ranges(prof_module *m)
{
    const u8 *b = (const u8 *)m->base;
    u32 pe = 0, i, nsec, opt;
    u16 v16;
    m->ncode = 0;
    if (!b || b[0] != 'M' || b[1] != 'Z') return;
    memcpy(&pe, b + 0x3C, 4);
    if (pe > 4096 || memcmp(b + pe, "PE\0\0", 4) != 0) return;
    memcpy(&v16, b + pe + 6, 2);
    nsec = v16;
    memcpy(&v16, b + pe + 20, 2);
    opt = v16;
    for (i = 0; i < nsec && m->ncode < 4; i++) {
        const u8 *sh = b + pe + 24 + opt + i * 40;
        u32 vsize, va, flags;
        memcpy(&vsize, sh + 8, 4);
        memcpy(&va, sh + 12, 4);
        memcpy(&flags, sh + 36, 4);
        if (flags & 0x20000000u) {     /* IMAGE_SCN_MEM_EXECUTE */
            m->code_lo[m->ncode] = m->base + va;
            m->code_hi[m->ncode] = m->base + va + vsize;
            m->ncode++;
        }
    }
}

/* Whether `a`, in module `m`, is in its code: what a return address is. */
static bool prof_is_code(int m, mg_addr a)
{
    int i;
    if (g_pmod[m].ncode < 0) return mg_ld_is_guest_code(a);
    if (!g_pmod[m].ncode) return true;
    for (i = 0; i < g_pmod[m].ncode; i++)
        if (a >= g_pmod[m].code_lo[i] && a < g_pmod[m].code_hi[i]) return true;
    return false;
}

static bool prof_kind_gl(const char *name)
{
    char low[48];
    size_t i;
    for (i = 0; name[i] && i + 1 < sizeof(low); i++) low[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
    low[i] = 0;
    /* ANGLE's, or Mesa's (MEGLER_GLES=mesa: the driver is libgallium_wgl.dll, libGLESv2.dll only its entry points). */
    return !strcmp(low, "libglesv2.dll") || !strcmp(low, "libgallium_wgl.dll");
}

/* The module an address is in, by its 64 KB (no two modules share one: Windows maps them at that granularity, as the
   layer's loader does an app's libraries); -1 for none. Only the profiler's thread calls it. */
static int prof_module_of(mg_addr a, mg_addr *off)
{
    bool cached = (a >> 16) < 65536u;
    u32 page = (u32)(a >> 16);
    int m = -1;
    if (cached && g_ppage[page]) {
        if (g_ppage[page] == 0xFFFF) return -1;
        m = g_ppage[page] - 1;
    } else {
        const char *lib = NULL;
        const void *sym = NULL, *base = NULL;
        char name[96];
        mg_addr mbase = 0;
        bool found = false, guest = false;
        int i;
        if (mg_ld_is_guest_code(a)) {
            mg_ld_symbol_at((const void *)a, &lib, &sym, &base);
            if (lib && base) {
                mg_strlcpy(name, lib, sizeof(name));
                mbase = (mg_addr)base;
                found = guest = true;
            }
        } else if (mg_host_module_at(a, name, sizeof(name), &mbase)) {
            found = true;
        }
        if (found) {
            for (i = 0; i < g_npmod; i++)
                if (g_pmod[i].base == mbase && !strcmp(g_pmod[i].name, name)) break;
            if (i == g_npmod && g_npmod < PROF_MODULES) {
                mg_strlcpy(g_pmod[i].name, name, sizeof(g_pmod[i].name));
                g_pmod[i].base = mbase;
                g_pmod[i].kind = prof_kind(g_pmod[i].name);
                g_pmod[i].gl = prof_kind_gl(g_pmod[i].name);
                {
                    char low[48];
                    size_t c;
                    for (c = 0; g_pmod[i].name[c] && c + 1 < sizeof(low); c++)
                        low[c] = (char)(g_pmod[i].name[c] >= 'A' && g_pmod[i].name[c] <= 'Z' ? g_pmod[i].name[c] + 32 : g_pmod[i].name[c]);
                    low[c] = 0;
                    g_pmod[i].mesa = !strcmp(low, "libgallium_wgl.dll");
                }
                if (guest) g_pmod[i].ncode = -1;
                else prof_code_ranges(&g_pmod[i]);
                g_npmod++;
            }
            if (i < g_npmod) m = i;
        }
        if (cached) g_ppage[page] = m >= 0 ? (u16)(m + 1) : 0xFFFF;
    }
    if (m >= 0 && off) *off = a - g_pmod[m].base;
    return m;
}

static void prof_add(mg_addr *addr, u32 *count, mg_addr a)
{
    u32 h = (u32)(a >> 1) * 2654435761u, i;
    for (i = 0; i < 64; i++) {
        u32 at = (h + i) & (PROF_SLOTS - 1);
        if (addr[at] == a) {
            count[at]++;
            return;
        }
        if (!addr[at]) {
            addr[at] = a;
            count[at] = 1;
            return;
        }
    }
    /* (Nothing free near it: the sample is in the totals only.) */
}

/* A sample in Mesa: its pc and callers counted together. */
static void prof_add_chain(prof_slot *s, const mg_addr *chain)
{
    u32 h = 0, i;
    int k;
    for (k = 0; k <= PROF_CALLERS; k++) h = (h ^ (u32)(chain[k] >> 1)) * 2654435761u;
    for (i = 0; i < 64; i++) {
        u32 at = (h + i) & (PROF_CHAINS - 1);
        if (!s->chain_addr[at][0]) {
            memcpy(s->chain_addr[at], chain, sizeof(s->chain_addr[at]));
            s->chain_count[at] = 1;
            return;
        }
        if (!memcmp(s->chain_addr[at], chain, sizeof(s->chain_addr[at]))) {
            s->chain_count[at]++;
            return;
        }
    }
}

static void prof_sample(prof_slot *s, mg_addr *words)
{
    mg_gthread *g;
    mg_thread_regs regs;
    mg_addr pc, stack_at = 0, lo = 0, hi = 0;
    int n = 0, k, m;
    bool held;
    /*
     * The thread is found under the threads' lock and held there (mg_thread_hold: it cannot end, its stack stays), then
     * stopped and read with the lock let go: a stop lasts until the thread gets a core, tens to hundreds of milliseconds for
     * one below normal on a busy phone, and every thread that started meanwhile waited that long for the lock for its id
     * (mg_gthread_take_tid).
     */
    thread_lock("prof_sample");
    g = s->tid > 0 && s->tid < (i32)MG_COUNT(g_tid_thread) ? g_tid_thread[s->tid] : NULL;
    held = g && g->sig_thread == s->host && mg_thread_hold(s->host);
    if (held) {
        lo = (mg_addr)g->stack_lo;
        hi = (mg_addr)g->stack_hi;
    }
    thread_unlock();
    if (!held) return;
    if (!mg_thread_suspend(s->host, &regs)) {
        mg_thread_let_go(s->host);
        return;
    }
    if (lo && hi && regs.sp >= lo && regs.sp < hi) {
        mg_addr at = regs.sp & ~(mg_addr)(sizeof(mg_addr) - 1);
        n = (int)((hi - at) / sizeof(mg_addr) < PROF_WORDS ? (hi - at) / sizeof(mg_addr) : PROF_WORDS);
        memcpy(words, (const void *)at, (size_t)n * sizeof(mg_addr));
        stack_at = at;
    }
    mg_thread_resume(s->host);
    mg_thread_let_go(s->host);
    pc = MG_CODE_ADDR(regs.pc);
    s->samples++;
    s->w_samples++;
    if (g_pstack_on < 0) g_pstack_on = mg_flag("trace-profile-stacks") ? 1 : 0;
    if (g_pstack_on && !g_pstack) g_pstack = (mg_addr *)mg_alloc(PROF_STACK_WORDS * sizeof(mg_addr));
    if (g_pstack_on && g_pstack && n > 0 && g_pstack_used + 3 + PROF_DEPTH <= PROF_STACK_WORDS) {
        mg_addr *e = g_pstack + g_pstack_used;
        int found = mg_host_unwind(&regs, words, stack_at, (size_t)n * sizeof(mg_addr), e + 3, PROF_DEPTH);
        e[0] = (mg_addr)s->tid;
        e[1] = (mg_addr)(found + 1);
        e[2] = pc;
        for (k = 0; k < found; k++) e[3 + k] = MG_CODE_ADDR(e[3 + k]);
        g_pstack_used += 3 + (u32)found;
    }
    m = pc >= 0x10000 ? prof_module_of(pc, NULL) : -1;
    if (m >= 0 && g_pmod[m].mesa && n > 0) {
        /* Who called what ran in Mesa (its memcmp and memcpy are called from everywhere): unwound on the copy, the thread running again. */
        mg_addr chain[1 + PROF_CALLERS];
        int found;
        memset(chain, 0, sizeof(chain));
        chain[0] = pc;
        found = mg_host_unwind(&regs, words, stack_at, (size_t)n * sizeof(mg_addr), chain + 1, PROF_CALLERS);
        for (k = 1; k <= found; k++) chain[k] = MG_CODE_ADDR(chain[k]);
        s->chains++;
        if (found) s->chains_unwound++;
        prof_add_chain(s, chain);
    }
    if (m >= 0 && g_pmod[m].gl) {
        prof_add(s->under_addr, s->under_count, pc);
    } else {
        for (k = 0; k < n; k++) {
            mg_addr w = MG_CODE_ADDR(words[k]);
            int wm;
            if (w < 0x10000) continue;
            wm = prof_module_of(w, NULL);
            if (wm >= 0 && g_pmod[wm].gl && prof_is_code(wm, w)) {
                prof_add(s->under_addr, s->under_count, w);
                break;
            }
        }
    }
    if (m >= 0 && g_pmod[m].kind == PROF_SYSTEM) {
        int from = -1;
        mg_addr w = 0;
        for (k = 0; k < n && from < 0; k++) {
            int wm;
            w = MG_CODE_ADDR(words[k]);
            if (w < 0x10000) continue;
            wm = prof_module_of(w, NULL);
            if (wm >= 0 && g_pmod[wm].kind == PROF_OTHER && prof_is_code(wm, w)) from = wm;
        }
        s->waits++;
        s->w_waits++;
        if (from >= 0) {
            prof_add(s->wait_addr, s->wait_count, w);
            s->w_wait_mod[from]++;
        } else {
            s->unknown++;
            s->w_unknown++;
        }
    } else {
        prof_add(s->run_addr, s->run_count, pc);
        if (m >= 0) s->w_run_mod[m]++;
        else s->w_run_unknown++;
    }
}

/* "module 12%" for each module with 2 % of the samples or more, the most first. */
static size_t prof_modules_text(char *out, size_t size, const u32 *by_mod, u32 total)
{
    bool said[PROF_MODULES];
    size_t at = 0;
    int i, found = 0;
    memset(said, 0, sizeof(said));
    out[0] = 0;
    for (;;) {
        int best = -1;
        for (i = 0; i < g_npmod; i++)
            if (!said[i] && by_mod[i] && (best < 0 || by_mod[i] > by_mod[best])) best = i;
        if (best < 0 || by_mod[best] * 50 < total || at + 64 >= size) break;
        said[best] = true;
        at += (size_t)snprintf(out + at, size - at, "%s%s %u%%", found++ ? ", " : "", g_pmod[best].name, (unsigned)(by_mod[best] * 100 / total));
    }
    return at;
}

/* The `PROF_TOP` addresses with the most samples, as "module+0x1234 3.1%". */
static size_t prof_top_text(char *out, size_t size, const mg_addr *addr, const u32 *count, u32 total)
{
    u32 took[PROF_TOP];
    size_t at = 0;
    int t, found = 0;
    u32 i;
    out[0] = 0;
    for (t = 0; t < PROF_TOP; t++) {
        u32 best = PROF_SLOTS;
        int k;
        mg_addr off = 0;
        int m;
        for (i = 0; i < PROF_SLOTS; i++) {
            bool before = false;
            if (!addr[i]) continue;
            for (k = 0; k < t; k++)
                if (took[k] == i) before = true;
            if (!before && (best == PROF_SLOTS || count[i] > count[best])) best = i;
        }
        if (best == PROF_SLOTS || at + 80 >= size) break;
        took[t] = best;
        m = prof_module_of(addr[best], &off);
        at += (size_t)snprintf(out + at, size - at, "%s%s+0x%x %.1f%%", found++ ? ", " : "", m >= 0 ? g_pmod[m].name : "?", (unsigned)off,
                               total ? 100.0 * count[best] / total : 0.0);
    }
    return at;
}

static size_t prof_dump_hist(char *out, size_t size, const char *what, const mg_addr *addr, const u32 *count)
{
    size_t at = 0;
    u32 i;
    for (i = 0; i < PROF_SLOTS && at + 96 < size; i++) {
        mg_addr off = 0;
        int m;
        if (!addr[i]) continue;
        m = prof_module_of(addr[i], &off);
        at += (size_t)snprintf(out + at, size - at, "%s %s 0x%x %u\n", what, m >= 0 ? g_pmod[m].name : "?", (unsigned)(m >= 0 ? off : addr[i]),
                               (unsigned)count[i]);
    }
    return at;
}

const char *megler_data_dir(void);

static void prof_report(prof_slot *slots, double seconds, double since)
{
    char mods[600], waits[600], under[600];
    size_t cap = 4096, at = 0;
    char *file;
    int i;
    u32 k;
    for (i = 0; i < PROF_THREADS; i++) {
        prof_slot *s = &slots[i];
        size_t n;
        if (!s->tid || !s->w_samples) continue;
        n = prof_modules_text(mods, sizeof(mods), s->w_run_mod, s->w_samples);
        if (s->w_run_unknown * 50 >= s->w_samples)
            snprintf(mods + n, sizeof(mods) - n, "%soutside any module %u%%", n ? ", " : "", (unsigned)(s->w_run_unknown * 100 / s->w_samples));
        n = prof_modules_text(waits, sizeof(waits), s->w_wait_mod, s->w_samples);
        if (s->w_unknown * 50 >= s->w_samples)
            snprintf(waits + n, sizeof(waits) - n, "%sa caller not found %u%%", n ? ", " : "", (unsigned)(s->w_unknown * 100 / s->w_samples));
        if (prof_line_left())
            mg_info("profile: thread %d \"%s\", %.2f of a core: %u samples in %.1f s; running %u%% (%s), waiting %u%% (for %s)", (int)s->tid, s->name,
                    (double)s->w_cpu_ns / (seconds * 1e9), (unsigned)s->w_samples, seconds, (unsigned)((s->w_samples - s->w_waits) * 100 / s->w_samples),
                    mods[0] ? mods : "-", (unsigned)(s->w_waits * 100 / s->w_samples), waits[0] ? waits : "-");
        prof_top_text(mods, sizeof(mods), s->run_addr, s->run_count, s->samples);
        prof_top_text(waits, sizeof(waits), s->wait_addr, s->wait_count, s->samples);
        prof_top_text(under, sizeof(under), s->under_addr, s->under_count, s->samples);
        if (prof_line_left())
            mg_info("profile: thread %d since it was first sampled: ran most at %s; waited most for %s; under ANGLE most at %s", (int)s->tid,
                    mods[0] ? mods : "-", waits[0] ? waits : "-", under[0] ? under : "-");
        s->w_samples = s->w_waits = s->w_unknown = s->w_run_unknown = 0;
        s->w_cpu_ns = 0;
        memset(s->w_run_mod, 0, sizeof(s->w_run_mod));
        memset(s->w_wait_mod, 0, sizeof(s->w_wait_mod));
    }
    /* The whole of it, for tools/profile-names.py. */
    for (i = 0; i < PROF_THREADS; i++)
        for (k = 0; k < PROF_SLOTS; k++) cap += (slots[i].run_addr[k] ? 96 : 0) + (slots[i].wait_addr[k] ? 96 : 0) + (slots[i].under_addr[k] ? 96 : 0);
    for (i = 0; i < PROF_THREADS; i++)
        for (k = 0; k < PROF_CHAINS; k++) cap += slots[i].chain_addr[k][0] ? 64 + 64 * PROF_CALLERS : 0;
    file = (char *)mg_alloc(cap);
    at += (size_t)snprintf(file + at, cap - at, "# Megler trace-profile, %.0f s after it began: samples by address (module, offset in it, count); "
                                                "run: where a thread was, wait: what a thread in the system's code waited for, "
                                                "under: the innermost frame of ANGLE's a sample was under\n", since);
    for (i = 0; i < PROF_THREADS; i++) {
        prof_slot *s = &slots[i];
        if (!s->tid) continue;
        at += (size_t)snprintf(file + at, cap - at, "thread %d \"%s\" samples %u waits %u unknown %u\n", (int)s->tid, s->name, (unsigned)s->samples,
                               (unsigned)s->waits, (unsigned)s->unknown);
        at += prof_dump_hist(file + at, cap - at, "run", s->run_addr, s->run_count);
        at += prof_dump_hist(file + at, cap - at, "wait", s->wait_addr, s->wait_count);
        at += prof_dump_hist(file + at, cap - at, "under", s->under_addr, s->under_count);
        /* chain <count> <module> 0x<pc> <- <module> 0x<caller> <- ...: samples in Mesa with their callers (unwound) */
        at += (size_t)snprintf(file + at, cap - at, "chains %u of them with a caller found %u\n", (unsigned)s->chains, (unsigned)s->chains_unwound);
        for (k = 0; k < PROF_CHAINS && at + 64 + 64 * PROF_CALLERS < cap; k++) {
            int c;
            if (!s->chain_addr[k][0]) continue;
            at += (size_t)snprintf(file + at, cap - at, "chain %u", (unsigned)s->chain_count[k]);
            for (c = 0; c <= PROF_CALLERS && s->chain_addr[k][c]; c++) {
                mg_addr off = 0;
                int cm = prof_module_of(s->chain_addr[k][c], &off);
                at += (size_t)snprintf(file + at, cap - at, "%s%s 0x%x", c ? " <- " : " ", cm >= 0 ? g_pmod[cm].name : "?",
                                       (unsigned)(cm >= 0 ? off : s->chain_addr[k][c]));
            }
            at += (size_t)snprintf(file + at, cap - at, "\n");
        }
    }
    {
        char path[700];
        snprintf(path, sizeof(path), "%s/profile.txt", megler_data_dir());
        if (!mg_file_write_all(path, file, at) && prof_line_left()) mg_info("profile: %s could not be written", path);
    }
    free(file);
    /* trace-profile-stacks: every sample's stack so far. */
    if (g_pstack && g_pstack_used) {
        size_t cap2 = (size_t)g_pstack_used * 40 + 4096, at2 = 0;
        char *file2 = (char *)mg_alloc(cap2), path[700];
        u32 w = 0, c;
        at2 += (size_t)snprintf(file2 + at2, cap2 - at2, "# Megler trace-profile-stacks, %.0f s after it began: a sample a line, its thread's id, then "
                                                         "its pc and the callers unwound (module, offset in it), innermost first\n", since);
        while (w < g_pstack_used && at2 + 64 * (PROF_DEPTH + 2) < cap2) {
            const u32 cnt = (u32)g_pstack[w + 1];
            at2 += (size_t)snprintf(file2 + at2, cap2 - at2, "%u", (unsigned)g_pstack[w]);
            for (c = 0; c < cnt; c++) {
                mg_addr off = 0;
                const int cm = prof_module_of(g_pstack[w + 2 + c], &off);
                at2 += (size_t)snprintf(file2 + at2, cap2 - at2, " %s 0x%llx", cm >= 0 ? g_pmod[cm].name : "?",
                                        (unsigned long long)(cm >= 0 ? off : g_pstack[w + 2 + c]));
            }
            at2 += (size_t)snprintf(file2 + at2, cap2 - at2, "\n");
            w += 2 + cnt;
        }
        snprintf(path, sizeof(path), "%s/profile-stacks.txt", megler_data_dir());
        if (!mg_file_write_all(path, file2, at2) && prof_line_left()) mg_info("profile: %s could not be written", path);
        free(file2);
    }
    /* Addresses that were in no module are looked at again: a library may have been loaded there since. */
    for (k = 0; k < 65536u; k++)
        if (g_ppage[k] == 0xFFFF) g_ppage[k] = 0;
}

/* Every second: the busiest guest threads, each given a slot (kept while it stays among them; the one chosen longest ago
   gives its slot up). */
static void prof_choose(prof_slot *slots, u64 *before, mg_thread **host, u64 span, u64 now)
{
    struct { i32 tid; u64 ns; mg_thread *h; char name[32]; } top[PROF_THREADS];
    int n = 0, i, k;
    memset(top, 0, sizeof(top));
    thread_lock("prof_choose");
    for (i = 1; i < (int)MG_COUNT(g_tid_thread); i++) {
        mg_gthread *g = g_tid_thread[i];
        mg_thread *h = g ? g->sig_thread : NULL;
        u64 ns, d;
        if (!h || h == mg_thread_current()) continue;
        ns = mg_thread_cpu_ns(h);
        d = host[i] == h && ns >= before[i] ? ns - before[i] : 0;
        before[i] = ns;
        host[i] = h;
        for (k = 0; k < PROF_THREADS; k++)
            if (slots[k].tid == i && slots[k].host == h) slots[k].w_cpu_ns += d;
        if (d * 10 < span) continue;
        for (k = n; k > 0 && top[k - 1].ns < d; k--)
            if (k < PROF_THREADS) top[k] = top[k - 1];
        if (k < PROF_THREADS) {
            top[k].tid = i;
            top[k].ns = d;
            top[k].h = h;
            mg_strlcpy(top[k].name, g->name, sizeof(top[k].name));
            if (n < PROF_THREADS) n++;
        }
    }
    thread_unlock();
    for (i = 0; i < n; i++) {
        int at = -1, oldest = -1;
        for (k = 0; k < PROF_THREADS; k++) {
            if (slots[k].tid == top[i].tid && slots[k].host == top[i].h) at = k;
            if (oldest < 0 || slots[k].chosen_at < slots[oldest].chosen_at) oldest = k;
        }
        if (at < 0) {
            for (k = 0; k < PROF_THREADS && at < 0; k++)
                if (!slots[k].tid) at = k;
            if (at < 0) at = oldest;
            memset(&slots[at], 0, sizeof(slots[at]));
            slots[at].tid = top[i].tid;
            slots[at].host = top[i].h;
            mg_strlcpy(slots[at].name, top[i].name, sizeof(slots[at].name));
            slots[at].w_cpu_ns = top[i].ns;
        }
        slots[at].chosen_at = now;
    }
}

static MG_HOSTCB void prof_observer(void *unused)
{
    prof_slot *slots = (prof_slot *)mg_alloc(sizeof(prof_slot) * PROF_THREADS);
    u64 *before = (u64 *)mg_alloc(sizeof(u64) * MG_COUNT(g_tid_thread));
    mg_thread **host = (mg_thread **)mg_alloc(sizeof(mg_thread *) * MG_COUNT(g_tid_thread));
    mg_addr *words = (mg_addr *)mg_alloc(PROF_WORDS * sizeof(mg_addr));
    u64 began = mg_time_monotonic_ns(), chose = began, reported = began;
    int i;
    (void)unused;
    g_pmod = (prof_module *)mg_alloc(sizeof(prof_module) * PROF_MODULES);
    g_ppage = (u16 *)mg_alloc(sizeof(u16) * 65536u);
    prof_choose(slots, before, host, ~0ull, began);
    for (;;) {
        u64 now;
        mg_sleep_ns(10000000ull);
        now = mg_time_monotonic_ns();
        if (now - chose >= 1000000000ull) {
            /* (Only the threads still chosen within the last ten seconds are sampled.) */
            prof_choose(slots, before, host, now - chose, now);
            chose = now;
        }
        for (i = 0; i < PROF_THREADS; i++)
            if (slots[i].tid && now - slots[i].chosen_at < 10000000000ull) prof_sample(&slots[i], words);
        if (now - reported >= 10000000000ull) {
            prof_report(slots, (double)(now - reported) / 1e9, (double)(now - began) / 1e9);
            reported = now;
        }
    }
}

/*
 * Fast cores (on by itself where some cores are faster than others, mg_host_has_fast_cores; the flag no-fast-cores keeps
 * it off, the flag fast-cores starts it anyway): every two seconds the app's busiest threads are put on the fastest cores (mg_thread_prefer_fast_cores)
 * at normal priority -- an app's threads run below normal otherwise (mg_thread_runs_app_code) -- and a busy thread that runs
 * a service's code (a library of another scope than the app's: Google Play services' DroidGuard, which took a fifth of a
 * core while Asphalt 9 loaded) is let run at the lowest priority instead. A thread no longer busy goes back to any core at
 * below normal. Only on Windows, where a running thread's pc is had by stopping it a moment (mg_thread_suspend).
 *
 * What the app asked for its threads (their nice values, mg_gthread_set_nice) stands: a thread is put at normal only when
 * it asked for no more, and goes back to what it asked; one it put in the background (nice 10 and up) is not put on the fast
 * cores above the others. The observer set its two threads to normal and the rest back to below normal whatever they had
 * asked: Facebook's UI thread, at nice -10 (above normal), came back below normal each time it was no longer among the two
 * busiest, and a busy thread the app had put in the background could be put above it (the HP Elite x3, 873). And every
 * thread id is looked at: Facebook's threads come and go, their ids passed 128 within a minute, and none past it was.
 */
#define PLACE_MAX ((int)MG_COUNT(g_tid_thread))
static struct {
    mg_thread *h;
    u64 cpu;
    int state;                         /* 0 as made, 1 on the fast cores, 2 a service's, let run lowest */
} g_place[PLACE_MAX];

/* The host priority thread i asked for by its nice value (priority_of_nice), under g_thread_lock. */
static int place_asked(int i)
{
    const mg_gthread *g = g_tid_thread[i];
    return g ? mg_gthread_level_of_nice(g->sig_thread, (int)g->nice) : priority_of_nice(0);
}

/* A thread place_observer looks at after the threads' lock is let go: held there (mg_thread_hold), with what it asked. */
typedef struct place_look {
    int i;                             /* its id */
    int asked;                         /* place_asked */
    bool background;                   /* nice 10 and up: left where the app put it */
    char name[32];
} place_look;
#define PLACE_LOOKS 64

/*
 * Whether a library is a service's (a scope of its own) and not the app's work: Google Play services' modules -- DroidGuard,
 * a fifth of a core while Asphalt 9 loaded -- are. The WebView's Chromium is loaded in the WebView's own scope too, but it
 * is the app's pages it draws: its renderer and GPU threads were put at the lowest priority as "a service's" (Via's renderer
 * at 23 to 38% of a core, Spotify's Wrapped popup, 0.1.0.889, the HP Elite x3), and drew behind every other thread of the app.
 */
static bool service_code(const mg_lib *lib)
{
    const char *name = mg_ld_lib_name(lib);
    if (mg_ld_lib_scope(lib) == 0) return false;
    return !(strstr(name, "webviewchromium") || strstr(name, "monochrome") || strstr(name, "libchrome"));
}

static MG_HOSTCB void place_observer(void *unused)
{
    static u64 used[MG_COUNT(g_tid_thread)];
    static place_look look[PLACE_LOOKS];
    int said = 0;
    (void)unused;
    /* (Above the threads it stops a moment to read their pc, as the processor's profile is: mg_cpu.c, sampler.) */
    mg_thread_set_priority(NULL, 3);
    for (;;) {
        int i, k, n = 0, first = -1, second = -1, fast = 0, slow = 0;
        mg_sleep_ns(2000000000ull);
        memset(used, 0, sizeof(used));
        if (mg_run_over()) return;
        /*
         * The threads' times and what they asked are read under the threads' lock; each thread busy now or placed before is
         * held there (mg_thread_hold: it cannot end), and stopped, placed or put back with the lock let go. A stop lasts until
         * the thread gets a core -- tens of milliseconds for one below normal on a busy phone, more for one the app's threads
         * keep from it -- and the lock was held over every stop: each thread that started meanwhile waited for it, for its
         * id (mg_gthread_take_tid), and Facebook's main thread with it in HandlerThread.getLooper (the HP Elite x3, 878).
         */
        thread_lock("place_observer");
        for (i = 1; i < (int)MG_COUNT(g_tid_thread) && i < PLACE_MAX; i++) {
            mg_gthread *g = g_tid_thread[i];
            mg_thread *h = g ? g->sig_thread : NULL;
            u64 now;
            if (!h) {
                g_place[i].h = NULL;
                continue;
            }
            if (g_place[i].h != h) {
                g_place[i].h = h;
                g_place[i].cpu = mg_thread_cpu_ns(h);
                g_place[i].state = 0;
                continue;
            }
            now = mg_thread_cpu_ns(h);
            used[i] = now > g_place[i].cpu ? now - g_place[i].cpu : 0;
            g_place[i].cpu = now;
            /* Busy (a fifth of a core over the two seconds, at least), or placed before: looked at below. */
            if ((used[i] >= 400000000ull || g_place[i].state) && n < PLACE_LOOKS && mg_thread_hold(h)) {
                look[n].i = i;
                look[n].asked = place_asked(i);
                look[n].background = g->nice >= 10;
                mg_strlcpy(look[n].name, g->name, sizeof(look[n].name));
                n++;
            }
        }
        thread_unlock();
        for (k = 0; k < n; k++) {
            mg_thread_regs regs;
            const mg_lib *lib;
            i = look[k].i;
            /* (Busy in the background the app put it in: left where it asked to be.) */
            if (used[i] < 400000000ull || look[k].background) {
                if (g_place[i].state) {
                    mg_thread_prefer_fast_cores(g_place[i].h, false);
                    mg_thread_set_priority(g_place[i].h, look[k].asked);
                    g_place[i].state = 0;
                }
                continue;
            }
            /* Whose code it runs: a service's library (scope other than the app's) is not the app's work. */
            lib = NULL;
            if (g_place[i].h != mg_thread_current() && mg_thread_suspend(g_place[i].h, &regs)) {
                mg_addr pc = MG_CODE_ADDR(regs.pc);
                mg_thread_resume(g_place[i].h);
                if (mg_ld_is_guest_code(pc)) lib = mg_ld_lib_of((const void *)pc);
            }
            if (lib && service_code(lib)) {
                if (g_place[i].state != 2) {
                    mg_thread_prefer_fast_cores(g_place[i].h, false);
                    mg_thread_set_priority(g_place[i].h, -2);
                    g_place[i].state = 2;
                    if (said++ < 40) mg_info("cores: thread %d runs a service's %s, %.0f%% of a core: let run at the lowest priority", i,
                                             mg_ld_lib_name(lib), (double)used[i] / 2e7);
                }
                slow++;
                continue;
            }
            if (first < 0 || used[i] > used[look[first].i]) {
                second = first;
                first = k;
            } else if (second < 0 || used[i] > used[look[second].i]) {
                second = k;
            }
        }
        for (k = 0; k < n; k++) {
            bool want = k == first || k == second;
            i = look[k].i;
            if (g_place[i].state == 2 || (!want && !g_place[i].state)) continue;
            if (want && g_place[i].state != 1) {
                bool on = mg_thread_prefer_fast_cores(g_place[i].h, true);
                const int level = look[k].asked > 0 ? look[k].asked : 0;
                mg_thread_set_priority(g_place[i].h, level);
                g_place[i].state = 1;
                if (said++ < 40) mg_info("cores: thread %d (\"%s\"), %.0f%% of a core: %s, at %s priority", i, look[k].name, (double)used[i] / 2e7,
                                         on ? "on the fastest cores" : "the cores cannot be chosen here",
                                         level > 0 ? "its own (above normal)" : "normal");
            } else if (want) {
                /* (Still placed: at normal at least, whatever the app has set it to since; one of its own above that stays.) */
                if (look[k].asked < 0) mg_thread_set_priority(g_place[i].h, 0);
            } else if (g_place[i].state == 1) {
                mg_thread_prefer_fast_cores(g_place[i].h, false);
                mg_thread_set_priority(g_place[i].h, look[k].asked);
                g_place[i].state = 0;
            }
            if (g_place[i].state == 1) fast++;
        }
        for (k = 0; k < n; k++) mg_thread_let_go(g_place[look[k].i].h);
        (void)fast;
        (void)slow;
    }
}

void mg_bionic_fast_cores_start(void)
{
    static volatile i32 started;
    mg_thread *t;
    if (mg_atomic_xchg(&started, 1)) return;
#if !MG_HOST_WINDOWS
    mg_info("cores: the fastest cores are not chosen on this host");
    return;
#endif
    mg_info("cores: the app's two busiest threads go to the fastest cores at normal priority, a service's busy ones to the lowest (some cores are faster here; the flag no-fast-cores keeps it off)");
    if (mg_flag("fast-cores-hard"))
        mg_info(mg_host_fast_cores_hard() ? "cores: the flag fast-cores-hard: those threads are kept on the fastest cores alone (an affinity mask, not a wish of CPU sets)"
                                          : "cores: the flag fast-cores-hard: no mask of the fastest cores here, CPU sets as before");
    t = mg_thread_start(place_observer, NULL, 64u * 1024u, "fast-cores");
    if (t) mg_thread_detach(t);
}

void mg_bionic_profile_start(void)
{
    static volatile i32 started;
    mg_thread *t;
    if (mg_atomic_xchg(&started, 1)) return;
#if !MG_HOST_WINDOWS
    if (prof_line_left()) mg_info("profile: threads are not sampled on this host (a thread is stopped by a signal here, which it may hold back)");
    return;
#endif
    t = mg_thread_start(prof_observer, NULL, 64u * 1024u, "profile-observer");
    if (t) {
        mg_thread_detach(t);
        if (prof_line_left()) mg_info("profile: sampling the busiest threads sixty times a second, said every ten seconds (the flag trace-profile)");
    }
}

/*
 * The hang report, in every run on Windows: a watchdog that looks every two seconds at who holds the log's lock, the
 * guest threads' lock and the mappings' (mg_libc_mem.c). Nothing the layer does holds any of them for long -- none is held
 * across a file's reading or writing -- so one held by the same thread for ten seconds is an app that stands still -- a
 * deadlock, which says nothing of itself: the core's lines stop (each waits for the log's lock) while the shell's go on.
 * How long is read from each holder's record (mg_holder_look): the clock after the record, never before -- read first, a
 * hold that began a moment after it came out 2^64 ns old, "18446744073.7 s", and was said as a stand-still that was
 * none (Viber's write-back thread on 0.1.0.669, a fault's report on 671). Once for each such stand-still it says who holds which lock since when and what it was doing
 * (the line it was writing; the function that took the threads' lock), and
 * where each thread that runs guest code is: pc, lr and its stack's way back, as trace-native-stacks says. The threads are
 * found and stopped without either lock -- while another thread holds the threads' lock no thread's record can go, and
 * each is stopped only while its registers and stack are copied. A holder that is not one of them (a thread of the
 * system's, which the exception handler logs from as from any other) is looked at by its id, deeper: its stack holds the
 * exception it is handling and the frames of whoever raised it. Said first as bare addresses in LocalState\hang.txt (to
 * name them may need a lock the stand-still holds), then with module and offset there and in the log, past its lock.
 */
#define HANG_SECONDS 10
#define HANG_THREADS 60
#define HANG_WORDS 1024
#define HANG_HOLDER_WORDS 4096

typedef struct hang_thread {
    i32 tid;
    u32 host_id;
    char name[32];
    mg_addr pc, lr;
    mg_addr words[HANG_WORDS];
    int nwords;
} hang_thread;

/* A holder that is not a guest thread, by its host id. */
typedef struct hang_holder {
    u32 host_id;
    mg_addr pc, lr;
    mg_addr words[HANG_HOLDER_WORDS];
    int nwords;
} hang_holder;

static size_t hang_add(char *out, size_t cap, size_t at, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (at >= cap) return at;
    va_start(ap, fmt);
    n = vsnprintf(out + at, cap - at, fmt, ap);
    va_end(ap);
    return n < 0 ? at : (at + (size_t)n < cap ? at + (size_t)n : cap - 1);
}

static void hang_write(const char *text, size_t size)
{
    char path[700];
    snprintf(path, sizeof(path), "%s/hang.txt", megler_data_dir());
    mg_file_write_all(path, text, size);
}

/*
 * When and by which build a report was said. LocalState\hang.txt outlives the run that wrote it, and was read as another
 * run's: a Lumia 650's Spotify had one of 0.1.0.674's (the old count, 18446744073.7 s, and the write-back thread asleep
 * between two passes, as Viber's of 669) under 0.1.0.687, where it was taken for the app standing still after a tap, and
 * its addresses named with 687's map gave nonsense. So an earlier run's goes aside as hang.prev.txt when the watch begins,
 * and a report's first line says the local time, how far into the run, and the linker's time stamp of the core's module,
 * which its build's map has at its top ("Timestamp is ..."): the map that names its addresses. The module, its stamp and the
 * zone's offset are found as the watch begins (hang_heading_facts): a stand-still may hold the loader's lock, and the
 * report's first lines are to need nothing but the clock.
 */
static u64 g_hang_began;
static i32 g_hang_utc_offset;
static char g_hang_module[96];
static u32 g_hang_stamp;

static void hang_heading_facts(void)
{
    const mg_addr self = MG_CODE_ADDR((mg_addr)mg_bionic_hang_heading);
    const i64 now = (i64)(mg_time_realtime_ns() / 1000000000ull);
    mg_addr base = 0;
    g_hang_utc_offset = mg_time_utc_offset(now, NULL);
    if (!mg_host_module_at(self, g_hang_module, sizeof(g_hang_module), &base) || !mg_host_module_stamp(self, &g_hang_stamp)) {
        g_hang_module[0] = 0;
        g_hang_stamp = 0;
    }
}

/* Seconds since the epoch as "YYYY-MM-DD hh:mm:ss" (the days to a date by Howard Hinnant's civil_from_days). */
static void hang_time(i64 t, char *out, size_t size)
{
    i64 days = t / 86400, rem = t % 86400, era, doe, yoe, doy, mp, y;
    unsigned d, m;
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    days += 719468;
    era = (days >= 0 ? days : days - 146096) / 146097;
    doe = days - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    d = (unsigned)(doy - (153 * mp + 2) / 5 + 1);
    m = (unsigned)(mp < 10 ? mp + 3 : mp - 9);
    y = yoe + era * 400 + (m <= 2 ? 1 : 0);
    snprintf(out, size, "%04d-%02u-%02u %02u:%02u:%02u", (int)y, m, d, (unsigned)(rem / 3600), (unsigned)(rem % 3600 / 60), (unsigned)(rem % 60));
}

size_t mg_bionic_hang_heading(char *out, size_t cap, size_t at)
{
    const i64 now = (i64)(mg_time_realtime_ns() / 1000000000ull);
    char when[32];
    /* (Looked at by a test, with no watch begun: found now.) */
    if (!g_hang_began) hang_heading_facts();
    hang_time(now + g_hang_utc_offset, when, sizeof(when));
    at = hang_add(out, cap, at, "hang: said %s local time", when);
    if (g_hang_began) at = hang_add(out, cap, at, ", %.0f s into the run", (double)(mg_time_monotonic_ns() - g_hang_began) / 1e9);
    if (g_hang_module[0] && g_hang_stamp)
        at = hang_add(out, cap, at, ", by %s of time stamp %08x: its build's map says \"Timestamp is %08x\"", g_hang_module, (unsigned)g_hang_stamp,
                      (unsigned)g_hang_stamp);
    return hang_add(out, cap, at, "\n");
}

/* An earlier run's report, if there is one, as hang.prev.txt: hang.txt is this run's or none. */
static void hang_earlier_aside(void)
{
    char from[700], to[700];
    mg_stat st;
    int err = 0;
    snprintf(from, sizeof(from), "%s/hang.txt", megler_data_dir());
    snprintf(to, sizeof(to), "%s/hang.prev.txt", megler_data_dir());
    if (mg_path_stat(from, &st, &err)) mg_path_rename(from, to, &err);
}

/* `threads`, `holders` and `text` are the watchdog's, made at its start: the allocator's lock may be what stands still. */
static void hang_report(hang_thread *threads, hang_holder *holders, const u32 *holder_ids, const char *what, char *text, size_t text_cap)
{
    int nholders = 0;
    char where[128];
    size_t at = 0, mark;
    int n = 0, i, k;
    bool locked = false;
    /* The threads under g_thread_lock if it comes free within a second; without it if it does not: held by another, no record can go meanwhile. */
    for (k = 0; k < 50 && !(locked = mg_lock_try(&g_thread_lock)); k++) mg_sleep_ns(20000000ull);
    for (i = 1; i < (int)MG_COUNT(g_tid_thread) && n < HANG_THREADS; i++) {
        mg_gthread *g = g_tid_thread[i];
        mg_thread *h = g ? g->sig_thread : NULL;
        mg_thread_regs regs;
        hang_thread *s = &threads[n];
        if (!h || h == mg_thread_current() || !mg_thread_suspend(h, &regs)) continue;
        s->tid = i;
        s->host_id = mg_thread_id(h);
        memcpy(s->name, g->name, sizeof(s->name));
        s->name[sizeof(s->name) - 1] = 0;
        s->pc = regs.pc;
        s->lr = MG_ARCH_ARM32 && regs.n > 13 ? regs.r[13] : 0;
        s->nwords = 0;
        if (g->stack_lo && g->stack_hi && regs.sp >= (mg_addr)g->stack_lo && regs.sp < (mg_addr)g->stack_hi) {
            mg_addr top = (mg_addr)g->stack_hi, from = regs.sp & ~(mg_addr)(sizeof(mg_addr) - 1);
            s->nwords = (int)((top - from) / sizeof(mg_addr) < HANG_WORDS ? (top - from) / sizeof(mg_addr) : HANG_WORDS);
            memcpy(s->words, (const void *)from, (size_t)s->nwords * sizeof(mg_addr));
        }
        mg_thread_resume(h);
        n++;
    }
    if (locked) mg_lock_release(&g_thread_lock);
    /* The holders that are none of those threads. */
    for (k = 0; k < 2; k++) {
        mg_thread_regs regs;
        hang_holder *hd = &holders[nholders];
        bool guest = false;
        if (!holder_ids[k] || (k == 1 && holder_ids[1] == holder_ids[0])) continue;
        for (i = 0; i < n && !guest; i++) guest = threads[i].host_id == holder_ids[k];
        if (guest) continue;
        hd->nwords = mg_thread_snapshot_id(holder_ids[k], &regs, hd->words, HANG_HOLDER_WORDS);
        if (hd->nwords < 0) continue;
        hd->host_id = holder_ids[k];
        hd->pc = regs.pc;
        hd->lr = MG_ARCH_ARM32 && regs.n > 13 ? regs.r[13] : 0;
        nholders++;
    }
    at = mg_bionic_hang_heading(text, text_cap, at);
    at = hang_add(text, text_cap, at, "hang: %s\n", what);
    mark = at;
    /* First the bare addresses: the words of each stack that may be code, unnamed. */
    for (i = 0; i < n; i++) {
        hang_thread *s = &threads[i];
        int shown = 0;
        at = hang_add(text, text_cap, at, "hang: thread %d \"%s\" (host %u): pc 0x%llx, lr 0x%llx; on the stack:", (int)s->tid, s->name,
                      (unsigned)s->host_id, (unsigned long long)s->pc, (unsigned long long)s->lr);
        for (k = 0; k < s->nwords && shown < 24; k++)
            if (s->words[k] >= 0x10000u && (mg_ld_is_guest_code(MG_CODE_ADDR(s->words[k])) || (MG_ARCH_ARM32 && (s->words[k] & 1u)))) {
                at = hang_add(text, text_cap, at, " 0x%llx", (unsigned long long)s->words[k]);
                shown++;
            }
        at = hang_add(text, text_cap, at, "\n");
    }
    for (i = 0; i < nholders; i++) {
        hang_holder *hd = &holders[i];
        int shown = 0;
        at = hang_add(text, text_cap, at, "hang: host thread %u, not one of the app's: pc 0x%llx, lr 0x%llx; on the stack:", (unsigned)hd->host_id,
                      (unsigned long long)hd->pc, (unsigned long long)hd->lr);
        for (k = 0; k < hd->nwords && shown < 64; k++)
            if (hd->words[k] >= 0x10000u && (MG_ARCH_ARM32 ? (hd->words[k] & 1u) != 0 : mg_ld_is_guest_code(hd->words[k]))) {
                at = hang_add(text, text_cap, at, " 0x%llx", (unsigned long long)hd->words[k]);
                shown++;
            }
        at = hang_add(text, text_cap, at, "\n");
    }
    hang_write(text, at);
    /* Then named, in the file and in the log. */
    at = mark;
    for (i = 0; i < n; i++) {
        hang_thread *s = &threads[i];
        mg_addr last = 0;
        int found = 0;
        at = hang_add(text, text_cap, at, "hang: thread %d \"%s\" (host %u): pc %s", (int)s->tid, s->name, (unsigned)s->host_id,
                      code_at(s->pc, where, sizeof(where)) ? where : "?");
        at = hang_add(text, text_cap, at, ", lr %s; on the stack:", code_at(s->lr, where, sizeof(where)) ? where : "?");
        for (k = 0; k < s->nwords && found < 14; k++) {
            mg_addr w = MG_CODE_ADDR(s->words[k]);
            if (w == last || !code_at(w, where, sizeof(where))) continue;
            at = hang_add(text, text_cap, at, "%s %s", found ? "," : "", where);
            last = w;
            found++;
        }
        at = hang_add(text, text_cap, at, "\n");
    }
    for (i = 0; i < nholders; i++) {
        hang_holder *hd = &holders[i];
        mg_addr last = 0;
        int found = 0;
        at = hang_add(text, text_cap, at, "hang: host thread %u, not one of the app's: pc %s", (unsigned)hd->host_id,
                      code_at(hd->pc, where, sizeof(where)) ? where : "?");
        at = hang_add(text, text_cap, at, ", lr %s; on the stack:", code_at(hd->lr, where, sizeof(where)) ? where : "?");
        for (k = 0; k < hd->nwords && found < 48; k++) {
            mg_addr w = MG_CODE_ADDR(hd->words[k]);
            if (w == last || !code_at(w, where, sizeof(where))) continue;
            at = hang_add(text, text_cap, at, "%s %s", found ? "," : "", where);
            last = w;
            found++;
        }
        at = hang_add(text, text_cap, at, "\n");
    }
    hang_write(text, at);
    /* The log, line by line, past its lock (which may be what stands still). */
    {
        char *line = text, *end;
        while (*line) {
            end = strchr(line, '\n');
            if (end) *end = 0;
            mg_log_unlocked(MG_LOG_WARN, line);
            if (!end) break;
            line = end + 1;
        }
    }
}

static MG_HOSTCB void hang_observer(void *unused)
{
    const u64 limit = HANG_SECONDS * 1000000000ull;
    hang_thread *threads = (hang_thread *)mg_alloc(sizeof(hang_thread) * HANG_THREADS);
    hang_holder *holders = (hang_holder *)mg_alloc(sizeof(hang_holder) * 2);
    char *text = (char *)mg_alloc(64u * 1024u);
    u32 said_log = 0, said_threads = 0, said_regions = 0;
    u64 said_log_at = 0, said_threads_at = 0, said_regions_at = 0;
    int reports = 0;
    (void)unused;
    hang_heading_facts();
    hang_earlier_aside();
    g_hang_began = mg_time_monotonic_ns();
    while (reports < 5) {
        /* Each lock's holder as one hold: who, since when and for how long, read whole (mg_holder_look). */
        mg_hold_seen log, thread, region;
        char line[300], what[900];
        u32 holder_ids[2];
        size_t at = 0;
        bool log_stuck, threads_stuck, regions_stuck;
        mg_sleep_ns(2000000000ull);
        log_stuck = mg_log_holder(&log, line, sizeof(line)) && log.held_ns >= limit;
        threads_stuck = mg_holder_look(&g_thread_hold, &thread, NULL, 0) && thread.held_ns >= limit;
        regions_stuck = mg_mem_lock_look(&region) && region.held_ns >= limit;
        /* Once for each stand-still: the same holder since the same moment is the one already said. */
        if (log_stuck && log.owner == said_log && log.since == said_log_at) log_stuck = false;
        if (threads_stuck && thread.owner == said_threads && thread.since == said_threads_at) threads_stuck = false;
        if (regions_stuck && region.owner == said_regions && region.since == said_regions_at) regions_stuck = false;
        if (!log_stuck && !threads_stuck && !regions_stuck) continue;
        /* (A lock said before and still held is said again with the new one: the report is of the whole stand-still.) */
        what[0] = 0;
        holder_ids[0] = holder_ids[1] = 0;
        if (log.owner && log.held_ns >= limit) {
            at = hang_add(what, sizeof(what), at, "the log's lock held %.1f s by host thread %u, writing \"%s\"; ", (double)log.held_ns / 1e9,
                          (unsigned)log.owner, line);
            said_log = log.owner;
            said_log_at = log.since;
            holder_ids[0] = log.owner;
        }
        if (thread.owner && thread.held_ns >= limit) {
            at = hang_add(what, sizeof(what), at, "the guest threads' lock held %.1f s by host thread %u, in %s", (double)thread.held_ns / 1e9,
                          (unsigned)thread.owner, thread.what ? thread.what : "?");
            at = hang_add(what, sizeof(what), at, "; ");
            said_threads = thread.owner;
            said_threads_at = thread.since;
            holder_ids[1] = thread.owner;
        }
        if (region.owner && region.held_ns >= limit) {
            at = hang_add(what, sizeof(what), at, "the mappings' lock held %.1f s by host thread %u, taken in %s; ", (double)region.held_ns / 1e9,
                          (unsigned)region.owner, region.what ? region.what : "?");
            said_regions = region.owner;
            said_regions_at = region.since;
            if (!holder_ids[1]) holder_ids[1] = region.owner;
            else if (!holder_ids[0]) holder_ids[0] = region.owner;
        }
        hang_add(what, sizeof(what), at, "the app stands still");
        hang_report(threads, holders, holder_ids, what, text, 64u * 1024u);
        reports++;
    }
    free(text);
    free(holders);
    free(threads);
}

void mg_bionic_hang_watch_start(void)
{
    static volatile i32 started;
    mg_thread *t;
    if (mg_atomic_xchg(&started, 1)) return;
#if !MG_HOST_WINDOWS
    return;
#endif
    t = mg_thread_start(hang_observer, NULL, 64u * 1024u, "hang-observer");
    if (t) mg_thread_detach(t);
}

void mg_bionic_cpu_trace_start(void)
{
    static volatile i32 started;
    mg_thread *t;
    if (mg_atomic_xchg(&started, 1)) return;
    t = mg_thread_start(cpu_observer, NULL, 64u * 1024u, "cpu-observer");
    if (t) {
        mg_thread_detach(t);
        mg_info("cpu: every five seconds, the processor the app had and its busiest threads (the flag trace-cpu)");
    }
}

/*
 * Whether an app's threads at nice 0 run below normal, giving way to the shell's (the flag app-threads-below-normal), or
 * at normal, as Android's nice 0 is (the default since 0.1.0.891). Windows runs the ready threads of the highest priority
 * and no other, where Linux gives a thread of a higher nice value a share of the processor and never nothing: below
 * normal, an app's threads waited for a core behind every thread at normal and above for as long as those were busy --
 * Telegram's Java threads from start() to run() 512 and 258 ms on average over two cold starts; with the flag
 * normal-priority, the same build and phone, 63 ms (0.1.0.889, the HP Elite x3). The
 * shell's UI thread runs above normal for it, so that input still goes first (App.cpp). The flag normal-priority, which
 * turned this on before, is the default now.
 */
bool mg_app_threads_give_way(void)
{
    static int give_way = -1;
    if (give_way < 0) give_way = mg_flag("app-threads-below-normal") ? 1 : 0;
    return give_way != 0;
}

/*
 * A thread the layer started (mg_thread_start: a Java thread, one of the layer's own) is about to end, and it made itself a
 * record (mg_gthread_self): the record stays, said to have ended and with no host thread, for the host's own record goes
 * when the thread is joined. Left to point there, it was still taken for the process's first thread where the memory freed
 * happened to read so: a signal another of the app's processes sent this one waited there for good, and the signals' pump
 * interrupted whatever thread that memory named, every millisecond (the core's tests on a BlackBerry DTEK50). A thread of
 * pthread_create's has put its record away before this (mg_pthread.c, thread_finish). The runtime's own end comes first.
 */
static void (*volatile g_runtime_thread_end)(void);

static MG_HOSTCB void host_thread_ends(void)
{
    void **tp;
    mg_gthread *t;
    if (g_runtime_thread_end) g_runtime_thread_end();
    tp = (void **)mg_guest_tp_get();
    t = tp ? (mg_gthread *)tp[1] : NULL;
    if (!t || t->exited) return;
    mg_signals_thread_gone(t);
    thread_lock("host_thread_ends");
    t->sig_thread = NULL;
    mg_atomic_xchg(&t->exited, 1);
    thread_unlock();
    mg_futex_wake(&t->exited, true);
    /* (Nothing uses it any more: a pthread_join of it takes it, as one of a thread of pthread_create's.) */
    mg_atomic_cas(&t->detached, 0, 2);
}

void mg_gthread_set_runtime_end(void (*fn)(void))
{
    g_runtime_thread_end = fn;
    mg_thread_set_end_hook(host_thread_ends);
}

mg_gthread *mg_gthread_self(void)
{
    void **tp = mg_tls_thread_pointer();
    mg_gthread *t = (mg_gthread *)tp[1];
    if (t) return t;
    t = (mg_gthread *)mg_alloc(sizeof(*t));
    t->tp = tp;
    t->scope_now = mg_ld_scope_ptr();
    t->tid = mg_gthread_take_tid(t);
    mg_thread_stack_bounds(&t->stack_lo, &t->stack_hi);
    t->sig_thread = mg_thread_current();
    mg_thread_set_end_hook(host_thread_ends);
    /* The process's hardware breakpoints, if a library left as the file has it was loaded (arm/mg_patch.c). */
    mg_gthread_take_breakpoints(t);
    /*
     * bionic's slots: 1 is the thread. 2 is TLS_SLOT_APP, the app's own from Android 10 on, and nothing on a thread that
     * has not set it: it was this thread's errno, as Android 9 had it there, and Go's runtime, told the device is API 29
     * or later, keeps its g in it -- a thread calling into Go found a g that was no g. errno is the thread's own (gerrno,
     * through __errno), not read through the slot by anything here.
     */
    tp[1] = t;
    return t;
}

/* ------------------------------------------------------ system properties */

typedef struct prop {
    char *name, *value;
    struct prop *next;
} prop;
static prop *g_props;
static mg_lock g_prop_lock = MG_LOCK_NAMED("the system properties' lock");

void mg_sysprop_set(const char *name, const char *value)
{
    prop *p;
    mg_lock_acquire(&g_prop_lock);
    for (p = g_props; p; p = p->next) {
        if (!strcmp(p->name, name)) {
            free(p->value);
            p->value = mg_strdup(value);
            mg_lock_release(&g_prop_lock);
            return;
        }
    }
    p = (prop *)mg_alloc(sizeof(*p));
    p->name = mg_strdup(name);
    p->value = mg_strdup(value);
    p->next = g_props;
    g_props = p;
    mg_lock_release(&g_prop_lock);
}

const char *mg_sysprop(const char *name)
{
    prop *p;
    const char *v = NULL;
    mg_lock_acquire(&g_prop_lock);
    for (p = g_props; p; p = p->next) {
        if (!strcmp(p->name, name)) {
            v = p->value;
            break;
        }
    }
    mg_lock_release(&g_prop_lock);
    return v;
}

/* Names are immutable and entries are never removed. Capture the head under
 * the lock, then call guest code without the lock: callbacks may read or set
 * properties themselves. Properties added during traversal belong to the next call. */
int mg_sysprop_foreach(void (*visit)(const void *, void *), void *cookie)
{
    prop *p;
    if (!visit) return -1;
    mg_lock_acquire(&g_prop_lock);
    p = g_props;
    mg_lock_release(&g_prop_lock);
    for (; p; p = p->next) visit(p->name, cookie);
    return 0;
}

const void *mg_sysprop_find_nth(unsigned index)
{
    prop *p;
    mg_lock_acquire(&g_prop_lock);
    for (p = g_props; p && index; p = p->next) index--;
    mg_lock_release(&g_prop_lock);
    return p ? p->name : NULL;
}

/* The phone's time zone (mg_bionic.h). Kept here as well as in the property, because the properties' defaults are set later than a shell may speak. */
static char g_timezone[64];

void mg_timezone_set(const char *id)
{
    mg_strlcpy(g_timezone, id ? id : "", sizeof(g_timezone));
    mg_sysprop_set("persist.sys.timezone", g_timezone[0] ? g_timezone : "UTC");
}

const char *mg_timezone_id(void) { return g_timezone; }

/* The phone's language and region (mg_bionic.h), kept here as the time zone is. */
static char g_locale[40] = "en-US";

static bool alpha(char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); }

void mg_locale_set(const char *tag)
{
    size_t i, first = 0;
    bool ok = tag != NULL && tag[0] != 0 && strlen(tag) < sizeof(g_locale);
    for (i = 0; ok && tag[i]; i++) {
        char ch = tag[i] == '_' ? '-' : tag[i];
        ok = alpha(ch) || (ch >= '0' && ch <= '9') || ch == '-';
        if (ch == '-' && !first) first = i;
    }
    if (ok) {
        if (!first) first = strlen(tag);
        ok = first >= 2 && first <= 3 && alpha(tag[0]) && alpha(tag[1]) && (first == 2 || alpha(tag[2]));
    }
    if (!ok) tag = "en-US";
    mg_strlcpy(g_locale, tag, sizeof(g_locale));
    for (i = 0; g_locale[i]; i++)
        if (g_locale[i] == '_') g_locale[i] = '-';
    mg_sysprop_set("persist.sys.locale", g_locale);
    mg_sysprop_set("ro.product.locale", g_locale);
}

const char *mg_locale_tag(void) { return g_locale; }

void mg_locale_parts(char *language, size_t language_size, char *region, size_t region_size)
{
    const char *p = g_locale;
    size_t n = 0;
    language[0] = region[0] = 0;
    while (p[n] && p[n] != '-') n++;
    if (language_size) {
        size_t i;
        for (i = 0; i < n && i + 1 < language_size; i++) language[i] = (char)(p[i] >= 'A' && p[i] <= 'Z' ? p[i] + 32 : p[i]);
        language[i] = 0;
    }
    /* The region: the first subtag after the language of two letters or three digits (a script's four letters come between). */
    while (p[n] == '-') {
        const char *s = p + n + 1;
        size_t len = 0;
        while (s[len] && s[len] != '-') len++;
        if ((len == 2 && alpha(s[0]) && alpha(s[1])) || (len == 3 && s[0] >= '0' && s[0] <= '9')) {
            size_t i;
            for (i = 0; i < len && i + 1 < region_size; i++) region[i] = (char)(s[i] >= 'a' && s[i] <= 'z' ? s[i] - 32 : s[i]);
            region[i] = 0;
            return;
        }
        n += 1 + len;
    }
}

/* The API level the device says it has: one number for the property, the NDK's AConfiguration and android_get_device_api_level. */
int mg_sdk_level(void)
{
    const char *v = mg_sysprop("ro.build.version.sdk");
    int n = v ? atoi(v) : 0;
    return n > 0 ? n : 28;
}

/* A property of the app's profile (props.txt: mg_props_each), over the device's. */
static void profile_prop(const char *name, const char *value, void *user)
{
    (void)user;
    mg_sysprop_set(name, value);
}

static void default_props(void)
{
    /* Android 9: the newest release whose devices were still commonly 32-bit. */
    static const char *const d[][2] = {
        { "ro.build.version.sdk", "28" },
        { "ro.build.version.release", "9" },
        { "ro.build.version.codename", "REL" },
        { "ro.build.id", "PQ3A.190801.002" },
        { "ro.build.display.id", "Megler" },
        { "ro.build.type", "user" },
        { "ro.build.tags", "release-keys" },
        { "ro.build.fingerprint", "google/sailfish/sailfish:9/PQ3A.190801.002/1:user/release-keys" },
        /* The device: Google's Pixel of 2016, whose Snapdragon 821 has the phone's graphics processor, the Adreno 530; the Java
           framework's Build names it too (framework-overlay/android/os/Build.java). A game chooses its detail by it. */
        { "ro.product.model", "Pixel" },
        { "ro.product.brand", "google" },
        { "ro.product.name", "sailfish" },
        { "ro.product.device", "sailfish" },
        { "ro.product.board", "sailfish" },
        { "ro.product.manufacturer", "Google" },
        /* The processor's: 32-bit ARM's on the phone, the desktop's own elsewhere, which alone it runs (MG_APK_ABI_ARM). */
#if MG_APK_ABI_ARM
        { "ro.product.cpu.abi", "armeabi-v7a" },
        { "ro.product.cpu.abi2", "armeabi" },
        { "ro.product.cpu.abilist", "armeabi-v7a,armeabi" },
        { "ro.product.cpu.abilist32", "armeabi-v7a,armeabi" },
        { "ro.product.cpu.abilist64", "" },
#else
        { "ro.product.cpu.abi", MG_GUEST_ABI },
        { "ro.product.cpu.abi2", "" },
        { "ro.product.cpu.abilist", MG_GUEST_ABI },
        { "ro.product.cpu.abilist32", MG_GUEST_LP64 ? "" : MG_GUEST_ABI },
        { "ro.product.cpu.abilist64", MG_GUEST_LP64 ? MG_GUEST_ABI : "" },
#endif
        { "ro.hardware", "sailfish" },
        { "ro.board.platform", "msm8996" },
        { "ro.debuggable", "0" },
        { "ro.secure", "1" },
        { "ro.adb.secure", "1" },
        { "ro.kernel.qemu", "0" },
        { "ro.sf.lcd_density", "320" },
        { "persist.sys.timezone", "UTC" },
        { "persist.sys.locale", "en-US" },
        { "ro.product.locale", "en-US" },
        { "ro.opengles.version", "131072" },
    };
    size_t i;
    for (i = 0; i < MG_COUNT(d); i++) mg_sysprop_set(d[i][0], d[i][1]);
    if (mg_arm64_translation_available()) {
        mg_sysprop_set("ro.product.cpu.abilist", "x86_64,arm64-v8a");
        mg_sysprop_set("ro.product.cpu.abilist64", "x86_64,arm64-v8a");
    }
    if (mg_flag("device-midrange")) {
        /* The flag device-midrange: Motorola's Moto G5 Plus, as Build says then (framework-overlay/android/os/Build.java). */
        static const char *const m[][2] = {
            { "ro.product.model", "Moto G (5) Plus" }, { "ro.product.brand", "motorola" }, { "ro.product.name", "potter" },
            { "ro.product.device", "potter" }, { "ro.product.board", "msm8953" }, { "ro.product.manufacturer", "motorola" },
            { "ro.hardware", "qcom" }, { "ro.board.platform", "msm8953" },
            { "ro.build.fingerprint", "motorola/potter/potter:9/PQ3A.190801.002/1:user/release-keys" },
        };
        for (i = 0; i < MG_COUNT(m); i++) mg_sysprop_set(m[i][0], m[i][1]);
        mg_info("device: told of a Moto G5 Plus (Snapdragon 625, Adreno 506): the flag device-midrange");
    }
    /* The app's profile over all of these (the Android shell's, docs/ANDROID.md, "Profiles"): the device it is told of. */
    mg_props_each(profile_prop, NULL);
    /* A zone the shell named before this ran is not undone by the default. */
    if (g_timezone[0]) mg_sysprop_set("persist.sys.timezone", g_timezone);
    /* (Likewise the language and region.) */
    mg_sysprop_set("persist.sys.locale", g_locale);
    mg_sysprop_set("ro.product.locale", g_locale);
}

/* ------------------------------------------------------------------- init */

void (*mg_guest_exit_hook)(int status);

void mg_bionic_init(void)
{
    if (g_inited) return;
    g_inited = true;
    default_props();
    mg_bionic_register(mg_tab_mem);
    mg_bionic_register(mg_tab_str);
    mg_bionic_register(mg_tab_wchar);
    mg_bionic_register(mg_tab_stdio);
    mg_bionic_register(mg_tab_io);
    mg_bionic_register(mg_tab_misc);
    mg_bionic_register(mg_tab_time);
    mg_bionic_register(mg_tab_math);
    mg_bionic_register(mg_tab_pthread);
    mg_bionic_register(mg_tab_dl);
    mg_bionic_register(mg_tab_log);
#if MG_ARCH_ARM32
    /* (ARM's run-time ABI: no other processor's code imports __aeabi_*.) */
    mg_bionic_register(mg_tab_aeabi);
#endif
    mg_bionic_register(mg_tab_net);
    mg_bionic_register(mg_tab_netdb);
    mg_bionic_register(mg_tab_zlib);
    mg_bionic_register(mg_tab_regex);
    /* (The unwinder of the ABIs with DWARF unwind tables: empty for armeabi-v7a, mg_unwind.c.) */
    mg_bionic_register(mg_tab_unwind);
    mg_bionic_register(mg_tab_ndk);
    mg_bionic_register(mg_tab_native_activity);
    mg_bionic_register(mg_opensles_table());
    mg_bionic_register(mg_media_table());
    mg_bionic_register(mg_aaudio_table());
    mg_bionic_register(mg_ahb_table());
    mg_bionic_register(mg_sensors_table());
    mg_bionic_register(mg_java_ndk_table());
    mg_bionic_register(mg_camera_ndk_table());
    make_hookable_exports();
}
