/*
 * Where the process's processor time goes, every thread of it (docs/PERFORMANCE.md).
 *
 * The threads are those the layer started (mg_thread_each): the app's Java threads, its native threads, the runtime's and the
 * core's own. Every PERIOD each is looked at, and one that is running is put to what it runs:
 *
 *   - a thread in one of the layer's waits (mg_thread_waiting: a futex, a condition, a sleep, a lock another thread holds)
 *     is waiting, and nothing more is asked of it; one that did not run at all since it was last looked at
 *     (mg_thread_cycles: Windows' cycle count, a system call) is stalled elsewhere, and not counted either;
 *   - a thread of the runtime's says what it does itself (mg_dvm_thread.doing, written at each change): bytecode interpreted
 *     or compiled -- and the method, mg_dvm_thread.running -- a call the general way, class loading, DEX files, allocating,
 *     JNI, the collector, the JIT, the shell's drawing; read as it is, the thread not stopped;
 *   - any other -- a Java thread in a native method or outside Java, a native thread of the app's -- is, on Windows,
 *     stopped for as long as its pc takes to read (mg_thread_suspend, no lock taken meanwhile) and put to the code
 *     the pc is in: compiled code (mg_dvm_jit_holds), a library of the app's, of the platform's (libcore's, the WebView's)
 *     or of a service (Google Play services'), Megler's own code (the core, bionic, the host layer; on the phone the shell's
 *     too, Megler.exe being all of them), graphics (ANGLE, Mesa, Direct3D, Direct2D and DirectWrite, the driver), Windows'
 *     own DLLs, or no module (V8's code, and other code a library makes) -- or, where Windows says the thread is in the
 *     kernel (x64, ARM64), to the kernel. Elsewhere (the POSIX test hosts, where a thread is stopped by a signal it may hold
 *     back) such a thread is not stopped: a native method is put to its binding's library, the rest is "not seen".
 *
 * Every WINDOW the threads' times are read (mg_thread_cpu_parts): each thread's user time is shared among what its samples
 * found, in their proportions; its kernel time is Windows'; a thread that used time no sample caught is "not sampled";
 * threads that ended said their last time as they went (the leave hook); the process's time beyond all of them is the
 * shell's and Windows' own threads' (the UI thread, the compositor, the driver's and the system pool's threads). Said as a
 * share of the process's time, with the process's share of the machine. Then what bytecode was most sampled, interpreted
 * and compiled, with why the JIT leaves the first interpreted (mg_dvm_jit_explain), and the native modules most sampled.
 * At the first frame a line for the app's start, its steps (mg_cpu_mark) and the same split of the time to it; at the run's
 * end one for the whole run.
 *
 * What it costs: a store or two where a thread changes what it does (the runtime's), the waits' depth kept by the host, a
 * system call per thread not waiting at each round, and a stop of one found outside Java on Windows. The line says the
 * sampler's own share of a core and how long threads were stopped. The flag cpu-profile (or MEGLER_CPU=dense) samples five
 * times as often, every 10 s says more methods and modules, and writes LocalState\cpu-profile.txt: every method sampled
 * and every native pc, in the form tools/profile-names.py reads; the flag no-cpu (MEGLER_CPU=off) leaves it all off.
 */
#include "mg_cpu.h"
#include "../dvm/mg_dvm_internal.h"
#include "../bionic/mg_bionic.h"
#include "../ld/mg_ld.h"
#include "../mg_core.h"
#include "../ndk/mg_audio.h"
#include "mg_run.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *megler_data_dir(void);

/* What a sample found a thread running; the order of the line. */
enum {
    CAT_INTERP, CAT_COMPILED, CAT_CALL, CAT_CLASS, CAT_DEX, CAT_ALLOC, CAT_JNI, CAT_GC, CAT_JIT, CAT_APP_LIB, CAT_PLATFORM_LIB,
    CAT_SERVICE_LIB, CAT_CORE, CAT_DRAWING, CAT_GRAPHICS, CAT_WINDOWS, CAT_NO_MODULE, CAT_UNSEEN, CAT_COUNT
};
/* (Not shares of user time: found in the kernel, whose time is the thread's kernel time; waiting.) */
#define CAT_KERNEL 0xFE
#define CAT_WAIT 0xFF

enum { ROLE_ANY, ROLE_GC, ROLE_SELF };

/* A thread followed: on the host's thread as its note (mg_thread_note), never freed -- one that ended is used again. */
typedef struct cpu_rec {
    struct cpu_rec *next;              /* every record, for their reuse */
    void *volatile java;               /* its mg_dvm_thread, once it is one of the runtime's */
    u8 role;
    bool dead;                         /* its thread ended (its last time said): used again at the next window */
    u64 user_at, kernel_at;            /* its times as last counted */
    u64 cycles_at;                     /* mg_thread_cycles as last looked at */
    u32 n[CAT_COUNT];                  /* its samples since its time was last counted */
    u32 kernel_samples;
    /*
     * This window's, for the line of the busiest threads (say_threads): its host thread (compared, and read only while it is
     * in the list), its name as the host knows it, its time, its samples, the waits it came out of, and the modules its
     * stops found it in most.
     */
    mg_thread *h;
    char name[24];
    u64 w_user, w_kernel;
    u32 w_n[CAT_COUNT];
    u32 wakes_at, w_wakes;
    i16 w_mod[3];
    u16 w_mod_n[3];
} cpu_rec;

/* What a time span's threads did: ns of each kind, and the counts. */
typedef struct cpu_acc {
    u64 cat[CAT_COUNT];
    u64 kernel;                        /* the followed threads' kernel time */
    u64 unsampled;                     /* user time of threads no sample caught running */
    u64 self;                          /* the sampler's own thread */
    u64 known;                         /* all of the followed threads' time, the sampler's and those that ended included */
    u64 stopped_ns;                    /* how long threads were stopped to be sampled */
    u32 samples, waiting, idle, stops, kernel_samples;
} cpu_acc;

static mg_lock g_lock = MG_LOCK_INIT;
/* The sampler's own tables (modules, methods, the round's samples): its rounds, and the run's end from another thread. */
static mg_lock g_work = MG_LOCK_INIT;
static struct {
    volatile i32 state;                /* 0 not started, 1 running, 2 off */
    bool dense;
    u64 period_ns, window_ns;
    mg_thread *self;
    bool seeding;                      /* the first pass: what threads used before the profile began is not counted */
    cpu_rec *recs, *free_recs;
    cpu_acc w, run, start;             /* this window, the whole run, the start (at the first frame) */
    u64 began, w_began;                /* monotonic ns */
    u64 proc_began, w_proc;            /* the process's time then */
    u64 mark_at[MG_CPU_STEPS], mark_cpu[MG_CPU_STEPS];
    volatile i32 marked[MG_CPU_STEPS];
    volatile i32 ended;
    int lines;
} C;

/* ------------------------------------------------------------------ records */

static cpu_rec *rec_new(void)
{
    cpu_rec *r;
    mg_lock_acquire(&g_lock);
    r = C.free_recs;
    if (r) {
        C.free_recs = r->next;
        memset(r, 0, sizeof(*r));
    } else {
        r = (cpu_rec *)mg_alloc(sizeof(*r));
    }
    r->next = C.recs;
    C.recs = r;
    mg_lock_release(&g_lock);
    return r;
}

/*
 * The record of a host thread, made the first time: its times so far its baseline in the first pass (they were before the
 * profile), none for a thread met later (it started since). The collector's threads are known by their names.
 */
static cpu_rec *rec_of(mg_thread *h, bool now_times)
{
    void *volatile *slot = mg_thread_note(h);
    cpu_rec *r = (cpu_rec *)*slot;
    const char *name;
    if (r) return r;
    r = rec_new();
    name = mg_thread_name(h);
    r->h = h;
    mg_strlcpy(r->name, name, sizeof(r->name));
    r->wakes_at = mg_thread_wakes(h);
    r->w_mod[0] = r->w_mod[1] = r->w_mod[2] = -1;
    if (!strcmp(name, "gc") || !strcmp(name, "gc marker") || !strcmp(name, "gc watch")) r->role = ROLE_GC;
    if (h == C.self) r->role = ROLE_SELF;
    if (now_times) mg_thread_cpu_parts(h, &r->user_at, &r->kernel_at);
    if (mg_atomic_cas_ptr(slot, NULL, r) != NULL) {
        /* (Another made it meanwhile: this one goes back.) */
        mg_lock_acquire(&g_lock);
        r->dead = true;
        mg_lock_release(&g_lock);
        r = (cpu_rec *)*slot;
    }
    return r;
}

void mg_cpu_java_thread(mg_thread *host, void *dvm_thread)
{
    cpu_rec *r;
    if (C.state != 1 || !host) return;
    r = rec_of(host, C.seeding);
    r->java = dvm_thread;
}

/* A thread's times now: its user time shared among its samples, its kernel time Windows'. Under g_lock. */
static void account(cpu_rec *r, u64 user, u64 kernel)
{
    u64 du = user > r->user_at ? user - r->user_at : 0, dk = kernel > r->kernel_at ? kernel - r->kernel_at : 0;
    u32 sum = 0, i;
    cpu_acc *both[2];
    int k;
    both[0] = &C.w;
    both[1] = &C.run;
    for (i = 0; i < CAT_COUNT; i++) {
        sum += r->n[i];
        r->w_n[i] += r->n[i];
    }
    r->w_user += du;
    r->w_kernel += dk;
    for (k = 0; k < 2; k++) {
        cpu_acc *a = both[k];
        a->known += du + dk;
        if (r->role == ROLE_SELF) {
            a->self += du + dk;
            continue;
        }
        a->kernel += dk;
        if (!sum) a->unsampled += du;
        else
            for (i = 0; i < CAT_COUNT; i++)
                if (r->n[i]) a->cat[i] += du * r->n[i] / sum;
    }
    memset(r->n, 0, sizeof(r->n));
    r->kernel_samples = 0;
    r->user_at = user;
    r->kernel_at = kernel;
}

/* The leave hook: on a thread as it ends, its last time said. */
static MG_HOSTCB void on_leave(mg_thread *h)
{
    cpu_rec *r = (cpu_rec *)*mg_thread_note(h);
    u64 user = 0, kernel = 0;
    u32 wakes;
    if (!r) return;
    mg_thread_cpu_parts(NULL, &user, &kernel);
    wakes = mg_thread_wakes(h);
    mg_lock_acquire(&g_lock);
    if (!r->dead) {
        account(r, user, kernel);
        r->w_wakes += wakes - r->wakes_at;
        r->wakes_at = wakes;
    }
    r->dead = true;
    mg_lock_release(&g_lock);
}

static MG_HOSTCB void close_one(mg_thread *h, void *user)
{
    cpu_rec *r = (cpu_rec *)*mg_thread_note(h);
    u64 us = 0, ks = 0;
    (void)user;
    u32 wakes;
    if (!r) return;
    mg_thread_cpu_parts(h, &us, &ks);
    wakes = mg_thread_wakes(h);
    mg_lock_acquire(&g_lock);
    if (!r->dead) {
        account(r, us, ks);
        r->w_wakes += wakes - r->wakes_at;
        r->wakes_at = wakes;
    }
    mg_lock_release(&g_lock);
}

/* A thread of the window's busiest (say_threads): what of its record the line needs, copied before the record can go. */
#define TOP_THREADS 8
typedef struct top_thread {
    mg_thread *h;                      /* NULL: it ended in the window */
    char name[24];
    u64 user, kernel;
    u32 n[CAT_COUNT];
    u32 wakes;
    i16 mod;
    bool java;
} top_thread;
static top_thread g_top[TOP_THREADS], g_woke[TOP_THREADS];
static int g_ntop, g_nwoke;
static u32 g_threads_seen, g_wakes_all;

/* `t` into the `cap`-long list `list` of `*n`, kept the most first by `key`. */
static void top_put(top_thread *list, int *n, int cap, const top_thread *t, u64 (*key)(const top_thread *))
{
    int i = *n < cap ? (*n)++ : cap - 1;
    if (i == cap - 1 && *n == cap && key(&list[i]) >= key(t)) return;
    while (i > 0 && key(&list[i - 1]) < key(t)) {
        list[i] = list[i - 1];
        i--;
    }
    list[i] = *t;
}
static u64 key_time(const top_thread *t) { return t->user + t->kernel; }
static u64 key_wakes(const top_thread *t) { return t->wakes; }

/* Under g_lock: the window's threads into g_top and g_woke, and their window's numbers begun again. */
static void top_take(void)
{
    cpu_rec *r;
    g_ntop = g_nwoke = 0;
    g_threads_seen = g_wakes_all = 0;
    for (r = C.recs; r; r = r->next) {
        top_thread t;
        int i, best = 0;
        if (r->role == ROLE_SELF) continue;
        if (r->w_user + r->w_kernel || r->w_wakes) {
            memset(&t, 0, sizeof(t));
            t.h = r->dead ? NULL : r->h;
            mg_strlcpy(t.name, r->name, sizeof(t.name));
            t.user = r->w_user;
            t.kernel = r->w_kernel;
            memcpy(t.n, r->w_n, sizeof(t.n));
            t.wakes = r->w_wakes;
            t.java = r->java != NULL;
            for (i = 1; i < 3; i++)
                if (r->w_mod_n[i] > r->w_mod_n[best]) best = i;
            t.mod = r->w_mod_n[best] ? r->w_mod[best] : -1;
            g_threads_seen++;
            g_wakes_all += t.wakes;
            if (t.user + t.kernel) top_put(g_top, &g_ntop, TOP_THREADS, &t, key_time);
            if (t.wakes) top_put(g_woke, &g_nwoke, TOP_THREADS, &t, key_wakes);
        }
        r->w_user = r->w_kernel = 0;
        memset(r->w_n, 0, sizeof(r->w_n));
        r->w_wakes = 0;
        r->w_mod[0] = r->w_mod[1] = r->w_mod[2] = -1;
        r->w_mod_n[0] = r->w_mod_n[1] = r->w_mod_n[2] = 0;
    }
}

/* Every thread's time counted (and with `top`, the window's busiest taken: top_take); then the records of threads that
   ended are free for others. */
static void account_all(bool top)
{
    cpu_rec **p;
    mg_thread_each(close_one, NULL);
    mg_lock_acquire(&g_lock);
    if (top) top_take();
    for (p = &C.recs; *p;) {
        cpu_rec *r = *p;
        if (r->dead) {
            *p = r->next;
            r->next = C.free_recs;
            C.free_recs = r;
        } else {
            p = &r->next;
        }
    }
    mg_lock_release(&g_lock);
}

/* ------------------------------------------------------------------ modules */

typedef struct cpu_mod {
    char name[40];
    mg_addr base;
    u8 cat;
    u32 n, n_all;                      /* samples in this window, and since the start */
} cpu_mod;
#define MODS 192
static cpu_mod g_mods[MODS];
static int g_nmods;
/* Each 64 KB of the address space's module (no two share one: Windows maps them so, and the layer's loader its libraries), +1. */
#define PAGE_CACHE 4096
static struct {
    mg_addr page;                      /* +1; 0 free */
    i16 mod;                           /* -1 none */
} g_page[PAGE_CACHE];

static void lower(const char *in, char *out, size_t size)
{
    size_t i;
    for (i = 0; in[i] && i + 1 < size; i++) out[i] = (char)(in[i] >= 'A' && in[i] <= 'Z' ? in[i] + 32 : in[i]);
    out[i] = 0;
}

static u8 host_module_cat(const char *name)
{
    static const char *const graphics[] = { "libglesv2.dll", "libegl.dll", "libgallium_wgl.dll", "libglesv2_mesa.dll", "libegl_mesa.dll",
                                            "d3d11.dll", "d3d12.dll", "d3d10warp.dll", "d3d9.dll", "dxgi.dll", "d3dcompiler_47.dll",
                                            "d2d1.dll", "dwrite.dll", "dcomp.dll" };
    /* (The graphics drivers' user-mode parts: NVIDIA's, AMD's, Intel's, Qualcomm's.) */
    static const char *const drivers[] = { "nvwgf2um", "nvd3dum", "nvldumd", "nvoglv", "amdxx", "atidxx", "aticfx", "igd10", "igd11", "igd12",
                                           "igdumd", "igxelp", "qcdx", "qcgpu", "adreno" };
    char low[48];
    size_t i;
    lower(name, low, sizeof(low));
    if (!strcmp(low, "megler-core.so") || !strcmp(low, "megler.exe") || !strcmp(low, "mg_tests.exe")) return CAT_CORE;
    for (i = 0; i < MG_COUNT(graphics); i++)
        if (!strcmp(low, graphics[i])) return CAT_GRAPHICS;
    for (i = 0; i < MG_COUNT(drivers); i++)
        if (!strncmp(low, drivers[i], strlen(drivers[i]))) return CAT_GRAPHICS;
    return CAT_WINDOWS;
}

static u8 guest_module_cat(const mg_lib *lib)
{
    char low[48];
    if (mg_ld_lib_scope(lib) != 0) return CAT_SERVICE_LIB;
    if (mg_ld_lib_is_runtime(lib)) return CAT_PLATFORM_LIB;
    lower(mg_ld_lib_name(lib), low, sizeof(low));
    /* (The WebView's Chromium is the platform's, whichever loader took it.) */
    if (strstr(low, "webviewchromium") || strstr(low, "monochrome") || strstr(low, "libchrome")) return CAT_PLATFORM_LIB;
    return CAT_APP_LIB;
}

/* The module `pc` is in, -1 for none. Only the sampler's thread asks (its tables are its own). */
static int mod_of(mg_addr pc)
{
    mg_addr page = pc >> 16, base = 0;
    u32 h = (u32)((u64)page * 2654435761u) & (PAGE_CACHE - 1);
    char name[96];
    u8 cat;
    int i;
    if (g_page[h].page == page + 1) return g_page[h].mod;
    name[0] = 0;
    if (mg_ld_is_guest_code(pc)) {
        mg_lib *lib = mg_ld_lib_of((const void *)pc);
        if (!lib) return -1;
        mg_strlcpy(name, mg_ld_lib_name(lib), sizeof(name));
        base = (mg_addr)mg_ld_lib_base(lib);
        cat = guest_module_cat(lib);
    } else if (mg_host_module_at(pc, name, sizeof(name), &base)) {
        cat = host_module_cat(name);
    } else {
        g_page[h].page = page + 1;
        g_page[h].mod = -1;
        return -1;
    }
    for (i = 0; i < g_nmods; i++)
        if (g_mods[i].base == base && !strcmp(g_mods[i].name, name)) break;
    if (i == g_nmods) {
        if (g_nmods == MODS) return -1;
        mg_strlcpy(g_mods[i].name, name, sizeof(g_mods[i].name));
        g_mods[i].base = base;
        g_mods[i].cat = cat;
        g_nmods++;
    }
    g_page[h].page = page + 1;
    g_page[h].mod = (i16)i;
    return i;
}

/* ------------------------------------------------------------------ what was sampled */

/* Bytecode by method: this window's (every mode) and, under cpu-profile, since the start. */
#define METHODS 4096
typedef struct meth_count {
    mg_dvm_method *m;
    u32 interp, compiled;
    u32 interp_coded;                  /* of `interp`, samples taken while the method had compiled code: not warming up */
} meth_count;
static meth_count g_meth[METHODS];
static meth_count *g_meth_all;         /* cpu-profile: DENSE_METHODS of them */
#define DENSE_METHODS 16384
/* cpu-profile: native pcs since the start. */
#define DENSE_PCS 16384
static struct dense_pc {
    mg_addr pc;
    u32 n;
} *g_pcs;
static u32 g_pcs_lost;

static void meth_add(meth_count *t, u32 slots, mg_dvm_method *m, bool compiled, bool coded)
{
    u32 i = (u32)(((mg_addr)m >> 4) * 2654435761u) & (slots - 1), k;
    for (k = 0; k < 64; k++, i = (i + 1) & (slots - 1)) {
        if (!t[i].m) t[i].m = m;
        if (t[i].m == m) {
            if (compiled) t[i].compiled++;
            else t[i].interp++;
            if (!compiled && coded) t[i].interp_coded++;
            return;
        }
    }
}

static void pc_add(mg_addr pc)
{
    u32 i = (u32)((u64)(pc >> 1) * 2654435761u) & (DENSE_PCS - 1), k;
    for (k = 0; k < 64; k++, i = (i + 1) & (DENSE_PCS - 1)) {
        if (!g_pcs[i].pc) g_pcs[i].pc = pc;
        if (g_pcs[i].pc == pc) {
            g_pcs[i].n++;
            return;
        }
    }
    g_pcs_lost++;
}

/* A round's samples, put to what they are once no thread is stopped. */
typedef struct pend {
    cpu_rec *r;
    mg_dvm_method *m;                  /* the method a thread of the runtime's ran */
    mg_addr pc;                        /* a stopped thread's, else 0 */
    u8 cat;
    i8 kernel;
    bool coded;                        /* interpreted, its method had compiled code then */
    bool main;                         /* the app's main thread's (mg_cpu_main_thread) */
} pend;
#define PENDING 512
static pend g_pend[PENDING];
static int g_npend;
static u32 g_round_waiting, g_round_idle, g_round_stops;
/* Rounds this window, and of them those while instructions were watched (g_dvm.slow: a trace, a step limit, the runtime's
   profile or its count of instructions -- nothing compiled runs then, and bytecode is all interpreted). */
static u32 g_rounds, g_rounds_watched;
static u64 g_round_stopped_ns;

/* NULL when the round's list is full. */
static pend *pend_add(cpu_rec *r, u8 cat, mg_dvm_method *m, mg_addr pc, int kernel)
{
    pend *p;
    if (g_npend == PENDING) return NULL;
    p = &g_pend[g_npend++];
    p->r = r;
    p->cat = cat;
    p->m = m;
    p->pc = pc;
    p->kernel = (i8)kernel;
    p->coded = false;
    p->main = false;
    return p;
}

/*
 * The app's main thread's native code (mg_cpu_main_thread): its samples by module and by place, a place 128 bytes of code --
 * where the time of "their own code" in "hot: the main thread in native methods" goes: the app's library itself, or Megler's
 * code under it (its C library, its locks, its handlers of faults), or Windows' (a fault's dispatch, a system call). Facebook's
 * main thread spent 1.6 s in ten in its libraries' own code as a feed stalled (0.1.0.879), and nothing said whose code it was.
 */
static void *volatile g_main_java;
#define MAIN_PLACES 256
static struct {
    u32 mod[MODS];
    u32 samples, kernel, no_module;
    struct {
        mg_addr at;                    /* the place's first byte +1; 0 free */
        u32 n;
    } place[MAIN_PLACES];
} g_main;

void mg_cpu_main_thread(void *dvm_thread) { g_main_java = dvm_thread; }

static void main_note(mg_addr pc, int kernel, int mod)
{
    const mg_addr at = (pc & ~(mg_addr)127) + 1;
    u32 i = (u32)((u64)(at >> 7) * 2654435761u) & (MAIN_PLACES - 1), k;
    g_main.samples++;
    if (kernel > 0) {
        g_main.kernel++;
        return;
    }
    if (mod < 0) g_main.no_module++;
    else g_main.mod[mod]++;
    for (k = 0; k < 32; k++, i = (i + 1) & (MAIN_PLACES - 1)) {
        if (!g_main.place[i].at) g_main.place[i].at = at;
        if (g_main.place[i].at == at) {
            g_main.place[i].n++;
            return;
        }
    }
}

#if !MG_HOST_WINDOWS
/* A native method's own code where the thread cannot be stopped: its binding's library, or the core's C. */
static u8 native_cat(mg_dvm_method *m)
{
    mg_dvm_native_info *nat = m ? m->nat : NULL;
    int mod;
    if (!nat) return CAT_UNSEEN;
    if (nat->native) return CAT_CORE;
    if (!nat->jni) return CAT_UNSEEN;
    mod = mod_of((mg_addr)nat->jni);
    return mod >= 0 ? g_mods[mod].cat : CAT_UNSEEN;
}
#endif

static MG_HOSTCB void round_one(mg_thread *h, void *user)
{
    cpu_rec *r = rec_of(h, C.seeding);
    mg_dvm_thread *j = (mg_dvm_thread *)r->java;
    u8 doing = DVM_DOING_NONE;
    u64 cycles;
    (void)user;
    if (r->role == ROLE_SELF || r->dead) return;
    /* (Its name now: a thread names itself after it starts -- bionic's pthread_setname_np, the shell's.) */
    if (!r->name[0] && mg_thread_name(h)[0]) mg_strlcpy(r->name, mg_thread_name(h), sizeof(r->name));
    if (mg_thread_waiting(h)) {
        g_round_waiting++;
        return;
    }
    /* (Not in a wait of the layer's, but stalled elsewhere since it was last looked at -- a page of a file read in, a
       wait inside Windows' or the driver's code: not running.) */
    cycles = mg_thread_cycles(h);
    if (cycles && cycles == r->cycles_at) {
        g_round_idle++;
        return;
    }
    r->cycles_at = cycles;
    if (r->role == ROLE_GC) {
        pend_add(r, CAT_GC, NULL, 0, -1);
        return;
    }
    if (j) {
        /*
         * What it does and in which method, read while it runs on: a thread calling small methods changes both many times a
         * millisecond, and the method read before what it does and again after differs then -- read again, a few times, so
         * that a call or a return between the two readings does not put one method's time on another (a method interpreted
         * counted as compiled, or as interpreted beside code it never had).
         */
        mg_dvm_method *m = j->running, *again;
        int tries = 0;
        for (;;) {
            doing = j->doing;
            again = j->running;
            if (again == m || ++tries == 4) break;
            m = again;
        }
        m = again;
        switch (doing) {
        case DVM_DOING_INTERP: {
            pend *p = pend_add(r, CAT_INTERP, m, 0, -1);
            /* (Whether it was warming up or interpreted beside its code: an exit, a loop not entered, a call into it not.) */
            if (p && m && m->jit) p->coded = true;
            return;
        }
        case DVM_DOING_COMPILED: pend_add(r, CAT_COMPILED, m, 0, -1); return;
        case DVM_DOING_CALL: pend_add(r, CAT_CALL, NULL, 0, -1); return;
        case DVM_DOING_CLASS: pend_add(r, CAT_CLASS, NULL, 0, -1); return;
        case DVM_DOING_DEX: pend_add(r, CAT_DEX, NULL, 0, -1); return;
        case DVM_DOING_ALLOC: pend_add(r, CAT_ALLOC, NULL, 0, -1); return;
        case DVM_DOING_JNI: pend_add(r, CAT_JNI, NULL, 0, -1); return;
        case DVM_DOING_GC: pend_add(r, CAT_GC, NULL, 0, -1); return;
        case DVM_DOING_JIT: pend_add(r, CAT_JIT, NULL, 0, -1); return;
        /* (A monitor another thread holds is a wait.) */
        case DVM_DOING_MONITOR: g_round_waiting++; return;
        default: break;                /* drawing, a native method, outside Java */
        }
    }
    if (doing == DVM_DOING_GFX) {
        pend_add(r, CAT_DRAWING, NULL, 0, -1);
        return;
    }
#if MG_HOST_WINDOWS
    {
        /* Stopped for as long as its pc takes to read; nothing locked meanwhile. */
        mg_thread_regs regs;
        u64 at = mg_time_monotonic_ns();
        if (mg_thread_suspend(h, &regs)) {
            mg_thread_resume(h);
            /*
             * Its count read again: a thread waiting for a core when it was asked to stop ran only to stop (Windows makes it
             * run the stop's call in the kernel), and goes back to waiting for one. Its count as it was before the stop
             * had that run say "it ran" at the next round, which stopped it again, and so at every round while it waited:
             * each time it got a core it could give it up to the stop again (the stops 20 to 30 ms each on average, a round
             * every 25 ms; Facebook on the HP Elite x3, 878).
             */
            r->cycles_at = mg_thread_cycles(h);
            g_round_stopped_ns += mg_time_monotonic_ns() - at;
            g_round_stops++;
            pend *p = pend_add(r, 0, doing == DVM_DOING_NATIVE ? j->running : NULL, MG_CODE_ADDR(regs.pc), regs.kernel);
            if (p && j && (void *)j == g_main_java && doing == DVM_DOING_NATIVE) p->main = true;
        }
    }
#else
    /* (Not stopped here: a native method by its binding; an app's own thread, or one native code attached, not seen; the
       core's own threads -- the audio mixer, the render thread, the signals' pump -- Megler's code.) */
    if (doing == DVM_DOING_NATIVE) pend_add(r, native_cat(j->running), NULL, 0, -1);
    else pend_add(r, j || !strcmp(mg_thread_name(h), "guest") ? CAT_UNSEEN : CAT_CORE, NULL, 0, -1);
#endif
}

/* A stop's module among the three its thread's stops found most this window (the least of them gives way). */
static void rec_mod(cpu_rec *r, int mod)
{
    int i, least = 0;
    for (i = 0; i < 3; i++)
        if (r->w_mod[i] == mod) {
            if (r->w_mod_n[i] < 0xFFFF) r->w_mod_n[i]++;
            return;
        }
    for (i = 1; i < 3; i++)
        if (r->w_mod_n[i] < r->w_mod_n[least]) least = i;
    r->w_mod[least] = (i16)mod;
    r->w_mod_n[least] = 1;
}

/*
 * The places in the host's own modules -- Windows' DLLs, Megler.exe, the graphics driver -- the stops found threads in, this
 * window, 16 bytes each: named at the window's end by the module's exports (mg_host_export_near). A thread in a system call
 * is stopped at its stub in ntdll, each call an export of its own: which calls the process's threads were in, where ARM32's
 * Windows does not say whether a stopped thread was in the kernel at all (the HP Elite x3's threads were found in ntdll at
 * 80% of their stops, 0.1.0.886, and nothing said where).
 */
#define PLACES 1024
static struct {
    mg_addr at;                        /* +1; 0 free */
    u32 n;
} g_place[PLACES];
static u32 g_places_lost;

static void place_add(mg_addr pc)
{
    const mg_addr at = (pc & ~(mg_addr)15) + 1;
    u32 i = (u32)((u64)(at >> 4) * 2654435761u) & (PLACES - 1), k;
    for (k = 0; k < 32; k++, i = (i + 1) & (PLACES - 1)) {
        if (!g_place[i].at) g_place[i].at = at;
        if (g_place[i].at == at) {
            g_place[i].n++;
            return;
        }
    }
    g_places_lost++;
}

/* One round: every thread looked at, then its sample put to what it is (no thread stopped by then). */
static void sample_round(void)
{
    int i;
    g_npend = 0;
    g_round_waiting = g_round_idle = g_round_stops = 0;
    g_round_stopped_ns = 0;
    g_rounds++;
    if (g_dvm.slow) g_rounds_watched++;
    mg_thread_each(round_one, NULL);
    for (i = 0; i < g_npend; i++) {
        pend *p = &g_pend[i];
        if (p->pc) {
            if (p->kernel > 0) {
                p->cat = CAT_KERNEL;
            } else if (mg_dvm_jit_holds(p->pc)) {
                p->cat = CAT_COMPILED;
            } else {
                int mod = mod_of(p->pc);
                p->cat = mod >= 0 ? g_mods[mod].cat : CAT_NO_MODULE;
                if (mod >= 0) {
                    g_mods[mod].n++;
                    g_mods[mod].n_all++;
                    rec_mod(p->r, mod);
                    if (!mg_ld_is_guest_code(p->pc)) place_add(p->pc);
                }
                if (g_pcs) pc_add(p->pc);
            }
            if (p->main) main_note(p->pc, p->kernel, p->kernel > 0 || mg_dvm_jit_holds(p->pc) ? -1 : mod_of(p->pc));
        }
        if (p->m && (p->cat == CAT_INTERP || p->cat == CAT_COMPILED)) {
            meth_add(g_meth, METHODS, p->m, p->cat == CAT_COMPILED, p->coded);
            if (g_meth_all) meth_add(g_meth_all, DENSE_METHODS, p->m, p->cat == CAT_COMPILED, p->coded);
        }
    }
    mg_lock_acquire(&g_lock);
    for (i = 0; i < g_npend; i++) {
        pend *p = &g_pend[i];
        if (p->r->dead) continue;
        if (p->cat < CAT_COUNT) p->r->n[p->cat]++;
        else if (p->cat == CAT_KERNEL) {
            C.w.kernel_samples++;
            C.run.kernel_samples++;
        }
    }
    C.w.samples += (u32)g_npend;
    C.run.samples += (u32)g_npend;
    C.w.waiting += g_round_waiting;
    C.run.waiting += g_round_waiting;
    C.w.idle += g_round_idle;
    C.run.idle += g_round_idle;
    C.w.stops += g_round_stops;
    C.run.stops += g_round_stops;
    C.w.stopped_ns += g_round_stopped_ns;
    C.run.stopped_ns += g_round_stopped_ns;
    mg_lock_release(&g_lock);
}

/* ------------------------------------------------------------------ the lines */

static double share(u64 part, u64 of) { return of ? 100.0 * (double)part / (double)of : 0.0; }

/* A span's time split, as a share of the process's `proc` ns in it: the part every line has. */
static size_t split_text(char *out, size_t cap, const cpu_acc *a, u64 proc)
{
    const u64 *c = a->cat;
    const u64 other = proc > a->known ? proc - a->known : 0;
    const u64 runtime = c[CAT_CALL] + c[CAT_CLASS] + c[CAT_DEX] + c[CAT_ALLOC] + c[CAT_JNI];
    const u64 native = c[CAT_APP_LIB] + c[CAT_PLATFORM_LIB] + c[CAT_SERVICE_LIB];
    /* (Short words: a line of the log holds 1024 bytes. docs/PERFORMANCE.md says what each is.) */
    return (size_t)snprintf(out, cap,
                            "bytecode %.1f%% (interpreted %.1f, compiled %.1f), runtime %.1f%% (general calls %.1f, classes %.1f, DEX "
                            "%.1f, allocating %.1f, JNI %.1f), collector %.1f%%, JIT %.1f%%, libraries %.1f%% (app %.1f, platform %.1f, "
                            "services %.1f), Megler %.1f%%, drawing %.1f%%, graphics %.1f%%, Windows %.1f%% (user %.1f, kernel %.1f), "
                            "no module %.1f%%, not seen %.1f%%, not sampled %.1f%%, other threads %.1f%%, profile %.1f%%",
                            share(c[CAT_INTERP] + c[CAT_COMPILED], proc), share(c[CAT_INTERP], proc), share(c[CAT_COMPILED], proc),
                            share(runtime, proc), share(c[CAT_CALL], proc), share(c[CAT_CLASS], proc), share(c[CAT_DEX], proc),
                            share(c[CAT_ALLOC], proc), share(c[CAT_JNI], proc), share(c[CAT_GC], proc), share(c[CAT_JIT], proc),
                            share(native, proc), share(c[CAT_APP_LIB], proc), share(c[CAT_PLATFORM_LIB], proc),
                            share(c[CAT_SERVICE_LIB], proc), share(c[CAT_CORE], proc), share(c[CAT_DRAWING], proc),
                            share(c[CAT_GRAPHICS], proc), share(c[CAT_WINDOWS] + a->kernel, proc), share(c[CAT_WINDOWS], proc),
                            share(a->kernel, proc), share(c[CAT_NO_MODULE], proc), share(c[CAT_UNSEEN], proc),
                            share(a->unsampled, proc), share(other, proc), share(a->self, proc));
}

/*
 * The `top` methods with the most samples of `which` (0 interpreted, 1 compiled), the most first, each at least half a
 * percent of `all`: into `best` (their slots), how many.
 */
static int methods_top(meth_count *t, u32 slots, u32 all, int which, int top, u32 *best_at)
{
    int k, n = 0;
    for (k = 0; k < top; k++) {
        u32 best = 0, i, at_best = 0, c;
        bool taken;
        int q;
        for (i = 0; i < slots; i++) {
            c = which ? t[i].compiled : t[i].interp;
            if (!t[i].m || c <= best) continue;
            for (taken = false, q = 0; q < n; q++) taken |= best_at[q] == i;
            if (!taken) {
                best = c;
                at_best = i;
            }
        }
        if (!best || best * 200 < all) break;
        best_at[n++] = at_best;
    }
    return n;
}

/* "6.1% java/util/HashMap.get, ..." for those, as far as `cap` holds them. */
static void methods_text(char *out, size_t cap, const meth_count *t, const u32 *at_slots, int n, u32 all, int which)
{
    size_t at = 0;
    int k;
    out[0] = 0;
    for (k = 0; k < n && at + 200 < cap; k++) {
        const meth_count *c = &t[at_slots[k]];
        at += (size_t)snprintf(out + at, cap - at, "%s%.1f%% %s.%s", k ? ", " : "", share(which ? c->compiled : c->interp, all), c->m->cls->name,
                               c->m->name);
    }
}

static void say_methods(int top, int explain)
{
    char text[900];
    u32 i, all = 0, interp = 0, compiled = 0, coded = 0, slots[32];
    mg_dvm_jit_stats j;
    int n, k;
    for (i = 0; i < METHODS; i++) {
        interp += g_meth[i].interp;
        compiled += g_meth[i].compiled;
        coded += g_meth[i].interp_coded;
    }
    all = interp + compiled;
    mg_dvm_jit_census(&j);
    if (all) {
        if (top > 32) top = 32;
        n = methods_top(g_meth, METHODS, all, 0, top, slots);
        methods_text(text, sizeof(text) - 300, g_meth, slots, n, all, 0);
        mg_info("cpu: bytecode, %u samples: interpreted %.0f%% (%.0f with the method's code there), compiled %.0f%%; the JIT %u methods "
                "compiled, %u refused, compiling %.0f ms (the longest %.1f); instructions watched %.0f%% of the time (nothing compiled runs "
                "then); interpreted most: %s",
                (unsigned)all, share(interp, all), share(coded, all), share(compiled, all), (unsigned)j.methods, (unsigned)j.refused,
                (double)j.compile_ns / 1e6, (double)j.compile_longest_ns / 1e6, share(g_rounds_watched, g_rounds), text[0] ? text : "-");
        /* Why the JIT leaves the first of them interpreted: a line each. */
        for (k = 0; k < n && k < explain; k++) {
            const meth_count *c = &g_meth[slots[k]];
            char why[600];
            mg_dvm_jit_explain(c->m, why, sizeof(why));
            mg_info("cpu: interpreted %.1f%% %s.%s%s, %u%% of it with its code there: %s", share(c->interp, all), c->m->cls->name, c->m->name,
                    (c->m->flags & DVM_ACC_NATIVE) ? " (native)" : "", (unsigned)(c->interp ? c->interp_coded * 100 / c->interp : 0), why);
        }
        n = methods_top(g_meth, METHODS, all, 1, top > 4 ? top / 2 : top, slots);
        methods_text(text, sizeof(text), g_meth, slots, n, all, 1);
        if (n) mg_info("cpu: compiled most: %s", text);
    }
    memset(g_meth, 0, sizeof(g_meth));
    g_rounds = g_rounds_watched = 0;
}

static void say_modules(void)
{
    char line[1200];
    u32 all = 0;
    size_t at;
    int i, k;
    bool said[MODS];
    for (i = 0; i < g_nmods; i++) all += g_mods[i].n;
    if (!all) return;
    memset(said, 0, sizeof(said));
    at = (size_t)snprintf(line, sizeof(line), "cpu: code the threads were stopped in, %u samples:", (unsigned)all);
    for (k = 0; k < 12 && at + 80 < sizeof(line); k++) {
        int best = -1;
        for (i = 0; i < g_nmods; i++)
            if (!said[i] && g_mods[i].n && (best < 0 || g_mods[i].n > g_mods[best].n)) best = i;
        if (best < 0 || g_mods[best].n * 100 < all) break;
        said[best] = true;
        at += (size_t)snprintf(line + at, sizeof(line) - at, "%s %s %.0f%%", k ? "," : "", g_mods[best].name, share(g_mods[best].n, all));
    }
    mg_info("%s", line);
    for (i = 0; i < g_nmods; i++) g_mods[i].n = 0;
}

/*
 * This window's places in the host's modules (place_add), by function where the module exports one at or before the place
 * (ntdll.dll!NtWaitForAlertByThreadId+0x8), else by module and offset (Megler.exe's: the build's map names them): the most
 * first, each at least 1% of the stops.
 */
static void say_places(void)
{
    enum { NAMED = 48 };
    struct {
        char name[72];
        u32 n;
    } named[NAMED];
    int nn = 0, i, k;
    u32 all = 0;
    char line[1000];
    size_t at;
    for (i = 0; i < PLACES; i++) all += g_place[i].n;
    if (all < 10) {
        memset(g_place, 0, sizeof(g_place));
        g_places_lost = 0;
        return;
    }
    /* The busiest places first, NAMED at most, each to its function's name; places of one function add up. */
    for (k = 0; k < 4 * NAMED; k++) {
        u32 best = 0;
        int b = -1, mod, q;
        char name[72], fn[48];
        mg_addr pc, base = 0, fat = 0;
        for (i = 0; i < PLACES; i++)
            if (g_place[i].n > best) {
                best = g_place[i].n;
                b = i;
            }
        if (b < 0 || best * 200 < all) break;
        pc = g_place[b].at - 1;
        g_place[b].n = 0;
        mod = mod_of(pc);
        if (mod >= 0) base = g_mods[mod].base;
        if (mod >= 0 && mg_host_export_near(pc, fn, sizeof(fn), &fat) && pc - fat < 0x4000)
            snprintf(name, sizeof(name), "%s!%s", g_mods[mod].name, fn);
        else if (mod >= 0)
            snprintf(name, sizeof(name), "%s+0x%x", g_mods[mod].name, (unsigned)(pc - base));
        else
            snprintf(name, sizeof(name), "0x%llx", (unsigned long long)pc);
        for (q = 0; q < nn && strcmp(named[q].name, name); q++) {}
        if (q == nn) {
            if (nn == NAMED) continue;
            mg_strlcpy(named[nn].name, name, sizeof(named[nn].name));
            named[nn++].n = 0;
        }
        named[q].n += best;
    }
    at = (size_t)snprintf(line, sizeof(line), "cpu: the places in the host's code the stops found most, of %u stops there (16 bytes each, by "
                                              "the module's exports):", (unsigned)all);
    for (k = 0; k < 14 && at + 90 < sizeof(line); k++) {
        int b = -1;
        for (i = 0; i < nn; i++)
            if (named[i].n && (b < 0 || named[i].n > named[b].n)) b = i;
        if (b < 0 || named[b].n * 100 < all) break;
        at += (size_t)snprintf(line + at, sizeof(line) - at, "%s %s %.0f%%", k ? "," : "", named[b].name, share(named[b].n, all));
        named[b].n = 0;
    }
    if (!k) at += (size_t)snprintf(line + at, sizeof(line) - at, " none above 1%%");
    mg_info("%s", line);
    memset(g_place, 0, sizeof(g_place));
    g_places_lost = 0;
}

/*
 * The exceptions raised in the window (mg_host_exception_counts), a second, with what the core's handler made of the
 * commonest: pages flipped between writable and executable, svc instructions made traps, thread-pointer reads at their
 * breakpoints, PLT entries entered in ARM state; and the access violations ART's own fault handler took (its implicit
 * checks: a null reference, a stack overflow; bionic/mg_libc_misc.c, mg_signal_runtime_fault). Said when there were any.
 */
static void say_exceptions(u64 wall)
{
    static u32 was[MG_EXC_KINDS], was_wx, was_svc, was_tpb, was_tpu, was_plt, was_back, was_race, was_heal, was_turns, was_lazy, was_rnull,
        was_rother;
    u32 now[MG_EXC_KINDS], d[MG_EXC_KINDS], wx, svc, tpb, tpu, plt, back, race, heal, turns, lazy, rnull, rother, all = 0;
    const double secs = wall ? (double)wall / 1e9 : 1.0;
    int i;
    mg_host_exception_counts(now);
    wx = mg_core_wx_flips();
    mg_core_trap_counts(&svc, &tpb, &tpu);
    plt = mg_core_plt_rescues();
    mg_mmap_fault_kinds(&back, &race, &heal, &turns, &lazy);
    mg_signal_runtime_counts(&rnull, &rother);
    for (i = 0; i < MG_EXC_KINDS; i++) {
        d[i] = now[i] - was[i];
        all += d[i];
        was[i] = now[i];
    }
    if (all)
        mg_info("cpu: exceptions, %.1f a second: access violations %.1f (pages the layer repaired %.1f: flipped between writable and "
                "executable %.1f, given back by madvise and touched again %.1f, repaired by another thread %.1f, healed %.1f, filled "
                "from their file as touched or copied as written %.1f; ART's own checks %.1f: null references %.1f, stack overflows %.1f), illegal "
                "instructions %.1f, breakpoints %.1f (svc made traps %.1f, thread-pointer reads %.1f and at their use %.1f, PLT entries in "
                "ARM state %.1f), misaligned %.1f, C++ %.1f, interruptions back %.1f, other programs' traffic %.1f, others %.1f",
                all / secs, d[MG_EXC_ACCESS] / secs, (wx - was_wx) / secs, (turns - was_turns) / secs, (back - was_back) / secs,
                (race - was_race) / secs, (heal - was_heal) / secs, (lazy - was_lazy) / secs,
                (rnull - was_rnull + rother - was_rother) / secs, (rnull - was_rnull) / secs, (rother - was_rother) / secs,
                d[MG_EXC_ILLEGAL] / secs, d[MG_EXC_BREAKPOINT] / secs,
                (svc - was_svc) / secs, (tpb - was_tpb) / secs, (tpu - was_tpu) / secs, (plt - was_plt) / secs, d[MG_EXC_ALIGN] / secs,
                d[MG_EXC_CPP] / secs, d[MG_EXC_RESUME] / secs, d[MG_EXC_TRAFFIC] / secs, d[MG_EXC_OTHER] / secs);
    was_wx = wx;
    was_back = back;
    was_race = race;
    was_heal = heal;
    was_turns = turns;
    was_lazy = lazy;
    was_rnull = rnull;
    was_rother = rother;
    was_svc = svc;
    was_tpb = tpb;
    was_tpu = tpu;
    was_plt = plt;
}

/* A thread as the lines of the busiest name it: its Java name, else its host name, else its kind. */
static void top_name(const top_thread *t, char *out, size_t cap)
{
    char name[48];
    u32 id = 0;
    name[0] = 0;
    if (t->h && t->java && mg_dvm_thread_name_of_host(t->h, name, sizeof(name), &id) && name[0]) {
        snprintf(out, cap, "\"%s\"", name);
        return;
    }
    if (t->name[0]) snprintf(out, cap, "%s", t->name);
    else snprintf(out, cap, "%s", t->java ? "a Java thread" : "a native thread");
    if (!t->h) mg_strlcpy(out + strlen(out), " (ended)", cap - strlen(out));
}

/*
 * The window's busiest threads (top_take): each its share of a core, the kernel's part of it, how many times a second it
 * came out of a wait, and what its samples found it doing most; then the threads that woke most, with what the latest of
 * them waits on now -- what keeps a process busy that has nothing to do. Two lines at most each.
 */
static void say_threads(u64 wall)
{
    static const char *const cats[CAT_COUNT] = { "interpreted", "compiled", "general calls", "classes", "DEX", "allocating", "JNI",
                                                 "collector", "JIT", "app's libraries", "platform's libraries", "services' libraries",
                                                 "Megler", "drawing", "graphics", "Windows", "no module", "not seen" };
    char line[1000], name[64];
    size_t at;
    int k, part = 0;
    const double secs = wall ? (double)wall / 1e9 : 1.0;
    if (!g_ntop && !g_nwoke) return;
    at = (size_t)snprintf(line, sizeof(line), "cpu: the busiest threads of %u, by their time in %.1f s:", (unsigned)g_threads_seen, secs);
    for (k = 0; k < g_ntop; k++) {
        const top_thread *t = &g_top[k];
        char what[160];
        size_t w = 0;
        u32 all = 0, i, b1 = CAT_COUNT, b2 = CAT_COUNT;
        if ((t->user + t->kernel) * 200 < wall) break;
        for (i = 0; i < CAT_COUNT; i++) {
            all += t->n[i];
            if (t->n[i] && (b1 == CAT_COUNT || t->n[i] > t->n[b1])) b1 = i;
        }
        for (i = 0; i < CAT_COUNT; i++)
            if (i != b1 && t->n[i] && (b2 == CAT_COUNT || t->n[i] > t->n[b2])) b2 = i;
        what[0] = 0;
        if (b1 < CAT_COUNT) w += (size_t)snprintf(what + w, sizeof(what) - w, "; %s %.0f%%", cats[b1], share(t->n[b1], all));
        if (b2 < CAT_COUNT && t->n[b2] * 10 >= all) w += (size_t)snprintf(what + w, sizeof(what) - w, ", %s %.0f%%", cats[b2], share(t->n[b2], all));
        if (t->mod >= 0 && t->mod < g_nmods) w += (size_t)snprintf(what + w, sizeof(what) - w, " (%s)", g_mods[t->mod].name);
        top_name(t, name, sizeof(name));
        if (at + strlen(name) + strlen(what) + 80 > sizeof(line)) {
            mg_info("%s", line);
            if (++part == 2) break;
            at = (size_t)snprintf(line, sizeof(line), "cpu: the busiest threads, on:");
        }
        at += (size_t)snprintf(line + at, sizeof(line) - at, "%s %s %.1f%% of a core (kernel %.1f), %.0f wakes/s%s", k ? " |" : "", name,
                               share(t->user + t->kernel, wall), share(t->kernel, wall), (double)t->wakes / secs, what);
    }
    if (part < 2 && k) mg_info("%s", line);
    at = (size_t)snprintf(line, sizeof(line), "cpu: wakes, %.0f a second on all threads; the threads that woke most:", (double)g_wakes_all / secs);
    for (k = 0; k < g_nwoke; k++) {
        const top_thread *t = &g_woke[k];
        char waits[200];
        mg_thread_wait w;
        waits[0] = 0;
        if ((double)t->wakes / secs < 1.0) break;
        top_name(t, name, sizeof(name));
        /* What it waits on now, if it is waiting: the kind, and what the waiter said or the lock's name. */
        if (t->h) {
            bool live;
            char host_name[24];
            live = mg_thread_name_if_live(t->h, host_name, sizeof(host_name));
            if (live && mg_thread_wait_of(t->h, &w)) {
                static const char *const kinds[] = { "-", "a lock", "a condition", "a futex", "a sleep", "a join" };
                char mod[48];
                mg_addr base = 0;
                size_t q = (size_t)snprintf(waits, sizeof(waits), ", now in %s", w.kind >= 0 && w.kind <= MG_WAIT_JOIN ? kinds[w.kind] : "a wait");
                if (w.what) q += (size_t)snprintf(waits + q, sizeof(waits) - q, " (%s)", w.what);
                if (w.from && mg_host_module_at((mg_addr)w.from, mod, sizeof(mod), &base))
                    snprintf(waits + q, sizeof(waits) - q, " from %s+0x%x", mod, (unsigned)((mg_addr)w.from - base));
            }
        }
        if (at + strlen(name) + strlen(waits) + 60 > sizeof(line)) break;
        at += (size_t)snprintf(line + at, sizeof(line) - at, "%s %s %.0f/s (%.1f%% of a core)%s", k ? " |" : "", name, (double)t->wakes / secs,
                               share(t->user + t->kernel, wall), waits);
    }
    mg_info("%s", line);
}

/* The main thread's native code this window (main_note): by module, then the places sampled most, each module+offset. */
static void say_main(void)
{
    char line[1000];
    size_t at;
    int i, k;
    bool said[MODS];
    const u32 all = g_main.samples;
    if (all < 10) {
        memset(&g_main, 0, sizeof(g_main));
        return;
    }
    memset(said, 0, sizeof(said));
    at = (size_t)snprintf(line, sizeof(line), "cpu: the main thread's native code, %u samples (stopped in native methods):", (unsigned)all);
    for (k = 0; k < 8 && at + 80 < sizeof(line); k++) {
        int best = -1;
        for (i = 0; i < g_nmods; i++)
            if (!said[i] && g_main.mod[i] && (best < 0 || g_main.mod[i] > g_main.mod[best])) best = i;
        if (best < 0 || g_main.mod[best] * 100 < all) break;
        said[best] = true;
        at += (size_t)snprintf(line + at, sizeof(line) - at, "%s %s %.0f%%", k ? "," : "", g_mods[best].name, share(g_main.mod[best], all));
    }
    if (g_main.kernel) at += (size_t)snprintf(line + at, sizeof(line) - at, ", in the kernel %.0f%%", share(g_main.kernel, all));
    if (g_main.no_module) at += (size_t)snprintf(line + at, sizeof(line) - at, ", no module %.0f%%", share(g_main.no_module, all));
    at += (size_t)snprintf(line + at, sizeof(line) - at, "; the places sampled most (128 bytes each):");
    for (k = 0; k < 10 && at + 90 < sizeof(line); k++) {
        u32 best = 0;
        int b = -1, mod;
        for (i = 0; i < MAIN_PLACES; i++)
            if (g_main.place[i].n > best) {
                best = g_main.place[i].n;
                b = i;
            }
        if (b < 0 || best * 100 < all) break;
        mod = mod_of(g_main.place[b].at - 1);
        if (mod >= 0)
            at += (size_t)snprintf(line + at, sizeof(line) - at, "%s %s+0x%x %.0f%%", k ? "," : "", g_mods[mod].name,
                                   (unsigned)(g_main.place[b].at - 1 - g_mods[mod].base), share(best, all));
        else
            at += (size_t)snprintf(line + at, sizeof(line) - at, "%s 0x%llx %.0f%%", k ? "," : "", (unsigned long long)(g_main.place[b].at - 1),
                                   share(best, all));
        g_main.place[b].n = 0;
    }
    if (!k) at += (size_t)snprintf(line + at, sizeof(line) - at, " none above 1%%");
    mg_info("%s", line);
    memset(&g_main, 0, sizeof(g_main));
}

/* cpu-profile: LocalState\cpu-profile.txt, every method and every native pc sampled since the start. */
static void dense_file(double seconds)
{
    size_t cap = 4096 + (size_t)DENSE_METHODS * 160 + (size_t)DENSE_PCS * 64, at = 0;
    char *file, path[700];
    u32 i, pcs = 0;
    if (!g_meth_all || !g_pcs) return;
    file = (char *)malloc(cap);
    if (!file) return;
    for (i = 0; i < DENSE_PCS; i++) pcs += g_pcs[i].n;
    at += (size_t)snprintf(file + at, cap - at, "# Megler cpu-profile, %.0f s after it began: bytecode sampled by method (\"method interpreted "
                                                "interpreted-with-its-code compiled class.name signature\"), native code by address (module, offset in it, count) as tools/profile-names.py "
                                                "reads them\n", seconds);
    for (i = 0; i < DENSE_METHODS && at + 400 < cap; i++)
        if (g_meth_all[i].m)
            at += (size_t)snprintf(file + at, cap - at, "method %u %u %u %s.%s %s\n", (unsigned)g_meth_all[i].interp, (unsigned)g_meth_all[i].interp_coded,
                                   (unsigned)g_meth_all[i].compiled, g_meth_all[i].m->cls->name, g_meth_all[i].m->name, g_meth_all[i].m->sig);
    at += (size_t)snprintf(file + at, cap - at, "thread 0 \"all threads\" samples %u waits 0 unknown 0\n", (unsigned)(pcs + g_pcs_lost));
    for (i = 0; i < DENSE_PCS && at + 128 < cap; i++) {
        int mod;
        if (!g_pcs[i].pc) continue;
        mod = mod_of(g_pcs[i].pc);
        if (mod < 0) at += (size_t)snprintf(file + at, cap - at, "run ? 0x%llx %u\n", (unsigned long long)g_pcs[i].pc, (unsigned)g_pcs[i].n);
        else
            at += (size_t)snprintf(file + at, cap - at, "run %s 0x%x %u\n", g_mods[mod].name, (unsigned)(g_pcs[i].pc - g_mods[mod].base),
                                   (unsigned)g_pcs[i].n);
    }
    snprintf(path, sizeof(path), "%s/cpu-profile.txt", megler_data_dir());
    if (!mg_file_write_all(path, file, at)) mg_info("cpu: %s could not be written", path);
    free(file);
}

static void say_window(const char *what, const cpu_acc *a, u64 wall, u64 proc)
{
    char text[2400];
    int cores = mg_cpu_count();
    split_text(text, sizeof(text), a, proc);
    mg_info("cpu: %s%.1f s, the process %.2f of %d cores (%.0f%%): %s; %u samples, %u in the kernel, %u waiting, %u stalled; the profile's "
            "thread %.2f%% of a core, threads stopped %.3f%% of the time (%u stops)",
            what, (double)wall / 1e9, wall ? (double)proc / (double)wall : 0.0, cores, wall ? 100.0 * (double)proc / (double)wall / cores : 0.0, text,
            (unsigned)a->samples, (unsigned)a->kernel_samples, (unsigned)a->waiting, (unsigned)a->idle, share(a->self, wall),
            share(a->stopped_ns, wall), (unsigned)a->stops);
}

/* The window closed: its threads' time counted and said, and what bytecode and native code it sampled most. */
static void close_window(void)
{
    const u64 now = mg_time_monotonic_ns(), proc = mg_process_cpu_ns();
    cpu_acc w;
    int i;
    account_all(true);
    mg_lock_acquire(&g_lock);
    w = C.w;
    memset(&C.w, 0, sizeof(C.w));
    mg_lock_release(&g_lock);
    if (C.lines++ < 2000) {
        say_window("", &w, now - C.w_began, proc > C.w_proc ? proc - C.w_proc : 0);
        say_methods(C.dense ? 16 : 8, C.dense ? 16 : 4);
        say_modules();
        say_places();
        say_threads(now - C.w_began);
        say_exceptions(now - C.w_began);
        {
            /*
             * The cores' clocks as the window ends, measured on each (what a running thread gets there), and Windows' own
             * figures beside them: a limit under the highest may be the phone holding them back (heat, the battery), or
             * only the power scheme's lowest allowed, which some phones give as the clock now.
             */
            char clocks[1600];
            if (mg_host_core_clocks(clocks, sizeof(clocks)))
                mg_info("cpu: the cores' clocks, measured on each (Windows' own now/limit/highest beside): %s", clocks);
        }
        say_main();
    } else {
        memset(g_place, 0, sizeof(g_place));
    }
    if (C.dense) dense_file((double)(now - C.began) / 1e9);
    C.w_began = now;
    C.w_proc = proc;
    /* (Addresses that were in no module are looked at again: a library may have been loaded there since.) */
    for (i = 0; i < PAGE_CACHE; i++)
        if (g_page[i].mod < 0) g_page[i].page = 0;
}

/* ------------------------------------------------------------------ the app's start */

void mg_cpu_mark(int step)
{
    static const char *const names[MG_CPU_STEPS] = { "the runtime", "DEX files", "natives", "AppRunner.run", "the Application", "onCreate",
                                                     "onCreate returned", "the first activity", "layout", "draw", "the first frame" };
    char steps[600], text[700];
    size_t at = 0;
    u64 now;
    int i;
    if (C.state != 1 || step < 0 || step >= MG_CPU_STEPS || mg_atomic_xchg(&C.marked[step], 1)) return;
    now = mg_time_monotonic_ns();
    C.mark_at[step] = now - C.began;
    C.mark_cpu[step] = mg_thread_cpu_ns(NULL);
    if (step != MG_CPU_FIRST_FRAME) return;
    /*
     * The first frame: the time to it, its steps, the main thread's processor time from AppRunner.run on, and the process's
     * time split as the windows' are, from the session's start.
     */
    account_all(false);
    mg_lock_acquire(&g_lock);
    C.start = C.run;
    mg_lock_release(&g_lock);
    steps[0] = 0;
    for (i = 0; i < MG_CPU_FIRST_FRAME; i++)
        if (C.marked[i] && at + 40 < sizeof(steps))
            at += (size_t)snprintf(steps + at, sizeof(steps) - at, "%s%s %.2f", at ? ", " : "", names[i], (double)C.mark_at[i] / 1e9);
    split_text(text, sizeof(text), &C.start, mg_process_cpu_ns() - C.proc_began);
    {
        u64 ns[DVM_DOING_COUNT];
        mg_dvm_stats s;
        mg_dvm_jit_stats j;
        const u64 proc = mg_process_cpu_ns() - C.proc_began;
        mg_dvm_doing_totals(ns);
        mg_dvm_get_stats(&s);
        mg_dvm_jit_census(&j);
        mg_info("cpu: startup: the first frame %.2f s after the session began, the steps at (s) %s; the main thread busy %.2f s from "
                "AppRunner.run; timed on the runtime's threads: class loading %.2f s, DEX files %.2f s, the collector %.2f s, the JIT %.2f s; "
                "%u classes linked, %u initialised, %u methods compiled",
                (double)C.mark_at[step] / 1e9, steps[0] ? steps : "none said",
                C.marked[MG_CPU_MAIN] ? (double)(C.mark_cpu[step] - C.mark_cpu[MG_CPU_MAIN]) / 1e9 : 0.0, (double)ns[DVM_DOING_CLASS] / 1e9,
                (double)ns[DVM_DOING_DEX] / 1e9, (double)ns[DVM_DOING_GC] / 1e9, (double)ns[DVM_DOING_JIT] / 1e9, (unsigned)s.classes_linked,
                (unsigned)s.classes_initialised, (unsigned)j.methods);
        mg_info("cpu: startup's time, the process %.2f s of processor time to the first frame: %s", (double)proc / 1e9, text);
    }
}

/* ------------------------------------------------------------------ the sampler */

/* With g_work held. */
static void run_end(void)
{
    const u64 now = mg_time_monotonic_ns(), proc = mg_process_cpu_ns();
    cpu_acc run;
    if (mg_atomic_xchg(&C.ended, 1)) return;
    close_window();
    mg_lock_acquire(&g_lock);
    run = C.run;
    mg_lock_release(&g_lock);
    say_window("the whole run, ", &run, now - C.began, proc - C.proc_began);
}

static MG_HOSTCB void seed_one(mg_thread *h, void *user)
{
    (void)user;
    rec_of(h, true);
}

static MG_HOSTCB void sampler(void *arg)
{
    u64 next;
    (void)arg;
    C.self = mg_thread_current();
    /*
     * Above every thread it stops: a thread outside Java is stopped while its pc is read, and stays stopped until this
     * thread runs again to let it go. At normal priority, with the app's busy threads above normal on every core, that was
     * a wait for a core of its own: on the HP Elite x3 (Facebook flinging its feed, 0.1.0.877) the stops added up to 50 to
     * 87% of the time, 12 to 37 ms a stop -- the render thread in its present and the main thread in the app's native
     * methods among the threads stopped. (A stop of a thread inside a system call lasts until the call returns; the thread
     * loses nothing meanwhile, and is let go as soon as it has stopped.) Its own work is a few microseconds a thread every
     * 25 ms.
     */
    mg_thread_set_priority(NULL, 3);
    mg_thread_set_leave_hook(on_leave);
    /* (The threads there now: their time so far is before the profile.) */
    C.seeding = true;
    mg_thread_each(seed_one, NULL);
    C.seeding = false;
    C.w_began = mg_time_monotonic_ns();
    C.w_proc = mg_process_cpu_ns();
    next = C.w_began + C.window_ns;
    for (;;) {
        u64 now;
        /*
         * An app not on the screen and not heard is looked at once a second (as the Java driver's sampler rests:
         * mg_java.c, hot_rests), and said once a minute.
         */
        const bool rests = mg_run_paused() && !mg_audio_heard_within(10000);
        /*
         * And a round that found no thread running is followed by the next 100 ms later, not 25 (not with cpu-profile): an idle
         * app's process was woken forty times a second to find every thread waiting. A thread's time is shared among its own
         * samples in their proportions (account), so rounds further apart cost the shares nothing but grain.
         */
        const bool quiet = !C.dense && g_npend == 0;
        mg_run_timer_check();
        mg_sleep_ns(rests ? 1000000000ull : quiet ? 100000000ull : C.period_ns);
        mg_lock_acquire(&g_work);
        if (C.ended || mg_run_over()) {
            run_end();
            mg_lock_release(&g_work);
            return;
        }
        sample_round();
        now = mg_time_monotonic_ns();
        if (now >= next) {
            close_window();
            next = now + (rests ? 60000000000ull : C.window_ns);
        }
        mg_lock_release(&g_work);
    }
}

void mg_cpu_start(void)
{
    const char *env = getenv("MEGLER_CPU");
    mg_thread *t;
    if (mg_atomic_cas(&C.state, 0, 2) != 0) return;
    if ((env && !strcmp(env, "off")) || mg_flag("no-cpu")) {
        mg_info("cpu: the processor's profile is off (the flag no-cpu)");
        return;
    }
    C.dense = (env && !strcmp(env, "dense")) || mg_flag("cpu-profile");
#ifdef MG_WP81
    /* Profiling suspends native threads to sample their PCs. Keep it
       available on request without interrupting normal rendering. */
    if (!C.dense && (!env || !*env)) return;
#endif
    C.period_ns = C.dense ? 5000000ull : 25000000ull;
    C.window_ns = C.dense ? 10000000000ull : 20000000000ull;
    if (C.dense) {
        g_meth_all = (meth_count *)mg_alloc(sizeof(meth_count) * DENSE_METHODS);
        g_pcs = (struct dense_pc *)mg_alloc(sizeof(struct dense_pc) * DENSE_PCS);
    }
    C.began = mg_time_monotonic_ns();
    C.proc_began = mg_process_cpu_ns();
    mg_atomic_xchg(&C.state, 1);
    t = mg_thread_start(sampler, NULL, (size_t)128 << 10, "cpu");
    if (!t) {
        mg_atomic_xchg(&C.state, 2);
        return;
    }
    mg_thread_detach(t);
    mg_info("cpu: where the process's time goes, every thread sampled every %u ms, said every %u s%s (docs/PERFORMANCE.md)",
            (unsigned)(C.period_ns / 1000000ull), (unsigned)(C.window_ns / 1000000000ull),
            C.dense ? ", with every method and native address in LocalState\\cpu-profile.txt (the flag cpu-profile)" : "");
}

void mg_cpu_end(void)
{
    if (C.state != 1 || C.ended) return;
    mg_lock_acquire(&g_work);
    run_end();
    mg_lock_release(&g_work);
}
