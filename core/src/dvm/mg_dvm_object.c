/*
 * Objects, arrays, strings and Class objects; monitors; the calling thread's
 * state; making and describing exceptions.
 *
 * Nothing is freed yet. An object is one zeroed allocation from the runtime's
 * heap (mg_dvm_heap.c) that lives as long as the process; docs/JAVA.md has the
 * collector's design, and everything here goes through alloc_raw.
 */
#include "../artvm/mg_artvm.h"
#include "../bionic/mg_bionic.h"
#include "mg_dvm_internal.h"
#include "../run/mg_cpu.h"
#include "../mg_core.h"

#include <stdio.h>

/* ------------------------------------------------------------------ threads */

static MG_THREAD_LOCAL mg_dvm_thread *t_self;
static mg_dvm_thread *g_threads;
/*
 * What threads that have ended had made and executed (the living ones keep their own counts: mg_dvm_thread.made_objects,
 * executed). Without them a total over the threads falls back when one ends, and the frame meter's difference of two
 * totals went hugely negative.
 */
static u64 g_gone_objects, g_gone_bytes, g_gone_executed;

/*
 * The timed kinds of what threads do (DVM_DOING_TIMED: class loading, DEX files, the collector, the JIT), summed over every
 * thread in the host's ticks: added to as a thread leaves one, an interlocked addition (a thread that is in one now has
 * its time so far added only as it leaves).
 */
static volatile i64 g_doing_ticks[DVM_DOING_COUNT];

void mg_dvm_doing_switch(mg_dvm_thread *t, u8 was, u8 now)
{
    const u64 at = mg_time_ticks();
    (void)now;
    if (DVM_DOING_TIMED(was) && at > t->doing_since) {
        i64 d = (i64)(at - t->doing_since), old;
        do old = g_doing_ticks[was];
        while (mg_atomic_cas64(&g_doing_ticks[was], old, old + d) != old);
    }
    t->doing_since = at;
}

void mg_dvm_doing_totals(u64 ns[DVM_DOING_COUNT])
{
    int i;
    for (i = 0; i < DVM_DOING_COUNT; i++) {
        /* (Read whole: an interlocked compare that changes nothing.) */
        i64 v = mg_atomic_cas64(&g_doing_ticks[i], 0, 0);
        ns[i] = v > 0 ? mg_ticks_ns((u64)v) : 0;
    }
}

int mg_dvm_drawing_begins(void) { return mg_dvm_doing_self(DVM_DOING_GFX); }
void mg_dvm_drawing_ends(int was) { mg_dvm_done_self((u8)was); }

void mg_dvm_thread_costs(mg_dvm_costs *out)
{
    mg_dvm_thread *t = mg_dvm_self();
    out->executed = t->executed;
    out->waited_ns = t->waited_ns;
    out->native_ns = mg_ticks_ns(t->native_ticks);
    out->natives = t->natives;
    out->alloc_ns = mg_ticks_ns(t->alloc_ticks);
    out->allocs = t->allocs;
    out->blocked_ns = mg_ticks_ns(t->blocked_ticks);
}

u64 mg_dvm_executed_all(void)
{
    mg_dvm_thread *t;
    u64 n;
    mg_dvm_lock();
    n = g_gone_executed;
    for (t = g_threads; t; t = t->next) n += t->executed;
    mg_dvm_unlock();
    return n;
}

static bool g_stacks_trace;
static void stacks_thread_ends(mg_dvm_thread *t);

/* The calling thread has ended (mg_gthread_set_runtime_end): it is no longer one of the runtime's, to be stopped or scanned. */
static void thread_ends(void)
{
    mg_dvm_thread *t = t_self, **p;
    if (!t) return;
    if (g_stacks_trace) stacks_thread_ends(t);
    mg_dvm_lock();
    for (p = &g_threads; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    mg_dvm_gc_thread_gone(t);
    g_gone_objects += t->made_objects;
    g_gone_bytes += t->made_bytes;
    g_gone_executed += t->executed;
    mg_dvm_unlock();
    t_self = NULL;
    /* Its frame stack goes; the small rest stays, for whoever still holds its address (a Thread whose nativePeer was read a moment ago). */
    mg_mem_release(t->stack, sizeof(mg_dvm_reg) * t->stack_words);
    while (t->nsegs > 0) {
        t->nsegs--;
        mg_mem_release(t->segs[t->nsegs].base, sizeof(mg_dvm_reg) * t->segs[t->nsegs].words);
    }
    if (t->spare.base) mg_mem_release(t->spare.base, sizeof(mg_dvm_reg) * t->spare.words);
    t->spare.base = NULL;
    /* (Off the list of threads, under the runtime's lock: no collection reads it from here on.) */
    free(t->jni_held);
    t->jni_held = NULL;
    t->jni_held_at = 0;
    t->stack = t->sp = t->stack_end = NULL;
    t->stack_committed = 0;
}

bool mg_dvm_in_frames(const mg_dvm_thread *t, const void *p, size_t size)
{
    int i;
    if (t->stack && (mg_addr)p >= (mg_addr)t->stack && (mg_addr)p + size <= (mg_addr)(t->stack + t->stack_committed)) return true;
    for (i = 0; i < t->nsegs; i++)
        if ((mg_addr)p >= (mg_addr)t->segs[i].base && (mg_addr)p + size <= (mg_addr)(t->segs[i].base + t->segs[i].committed)) return true;
    return false;
}

void mg_dvm_threads_each(void (*fn)(mg_dvm_thread *t, void *user), void *user)
{
    mg_dvm_thread *t;
    for (t = g_threads; t; t = t->next) fn(t, user);
}

/*
 * For a fault's report (mg_core.c, mg_core_set_fault_detail): the Java frames of the thread that faulted, innermost first,
 * each method and the place it last called out from -- what the native code that faulted was called by, or what the
 * runtime was running. Read as they lie, with nothing made and nothing locked: the thread may have stopped anywhere in the
 * runtime. A frame outside the thread's own stack of frames ends the list. Nothing for a thread that never ran Java.
 * WhatsApp's end in the interpreter (an access at address 0x23, called from its native library) said only "Megler.exe".
 */
void mg_dvm_fault_frames(char *out, size_t cap)
{
    mg_dvm_thread *t = t_self;
    mg_dvm_frame *f;
    size_t n = 0;
    int depth = 0;
    if (!cap) return;
    out[0] = 0;
    if (!t || !t->stack) return;
    for (f = t->top; f && depth < 16 && n + 200 < cap; f = f->prev, depth++) {
        const mg_dvm_method *m;
        if (!mg_dvm_in_frames(t, f, sizeof(*f))) break;
        m = f->m;
        if (!m || !m->cls || !m->cls->name || !m->name) break;
        n += (size_t)snprintf(out + n, cap - n, "%s%s.%s%s at %u", depth ? ", " : "\n  its Java frames: ", m->cls->name, m->name,
                              (m->flags & DVM_ACC_NATIVE) ? " (native)" : "", (unsigned)f->pc);
        if (n >= cap) { out[cap - 1] = 0; return; }
    }
}

static mg_dvm_thread *make_self(size_t words)
{
    mg_dvm_thread *t;
    void *lo = NULL, *hi = NULL;
    t = (mg_dvm_thread *)mg_alloc(sizeof(*t));
    /* Where the host's stack ends, if the host knows and what it says holds for where this function stands now. */
    mg_thread_stack_bounds(&lo, &hi);
    if (lo && (mg_addr)&lo > (mg_addr)lo && (mg_addr)&lo < (mg_addr)hi) t->c_stack_low = (mg_addr)lo + 48u * 1024u;
    /* What the collector needs to stop it and scan its stack: the whole of it, from its real base, wherever it registered from. */
    t->host = mg_thread_current();
    if (lo && hi && (mg_addr)&lo > (mg_addr)lo && (mg_addr)&lo < (mg_addr)hi) {
        t->stack_lo = (mg_addr)lo;
        t->stack_hi = (mg_addr)hi;
    }
    t->c_stack_min = hi ? (mg_addr)hi : 0;
    mg_gthread_set_runtime_end(thread_ends);
    /* The first segment of its frame stack (the rest when the frames need it: mg_dvm_stack_seg). */
    t->stack_max = words;
    t->stack_words = words < DVM_STACK_FIRST_WORDS ? words : DVM_STACK_FIRST_WORDS;
    t->stack_peak = t->stack_words;
    t->stack = (mg_dvm_reg *)mg_mem_reserve(sizeof(mg_dvm_reg) * t->stack_words);
    if (!t->stack || !mg_mem_commit(t->stack, sizeof(mg_dvm_reg) * t->stack_words, MG_PROT_RW))
        mg_fatal("dvm: no memory for a thread's frame stack");
    t->stack_committed = t->stack_words;
    t->stack_end = t->stack + t->stack_committed - DVM_STACK_RESERVE;
    t->sp = t->stack;
    t->id = mg_thread_self_id();
    mg_dvm_lock();
    t->next = g_threads;
    g_threads = t;
    mg_dvm_unlock();
    t_self = t;
    /* (The processor's profile reads what it does from here: run/mg_cpu.c.) */
    mg_cpu_java_thread(t->host, t);
    return t;
}

mg_dvm_thread *mg_dvm_self(void) { return t_self ? t_self : make_self(DVM_STACK_WORDS); }
mg_dvm_thread *mg_dvm_self_existing(void) { return t_self; }
mg_dvm_thread *mg_dvm_self_sized(size_t words) { return t_self ? t_self : make_self(words); }

void mg_dvm_thread_census(u32 *threads, u32 *attached, u64 *frame_bytes, u64 *c_reserved, u64 *c_peak)
{
    mg_dvm_thread *t;
    *threads = *attached = 0;
    *frame_bytes = *c_reserved = *c_peak = 0;
    mg_dvm_lock();
    for (t = g_threads; t; t = t->next) {
        (*threads)++;
        if (t->stack_max == DVM_STACK_ATTACHED_WORDS) (*attached)++;
        *frame_bytes += sizeof(mg_dvm_reg) * (u64)(t->stack_below + t->stack_words + (t->spare.base ? t->spare.words : 0));
        /* A thread native code attached brought its own host stack; the ones the runtime made are the ones we sized. */
        if (t->stack_max != DVM_STACK_ATTACHED_WORDS && t->stack_hi > t->stack_lo) *c_reserved += (u64)(t->stack_hi - t->stack_lo);
        if (t->c_stack_min && t->stack_hi > t->c_stack_min && (u64)(t->stack_hi - t->c_stack_min) > *c_peak) *c_peak = (u64)(t->stack_hi - t->c_stack_min);
    }
    mg_dvm_unlock();
}
void mg_dvm_thread_names(void (*fn)(const char *name, bool attached, void *user), void *user)
{
    mg_dvm_thread *t;
    char name[48];
    mg_dvm_lock();
    for (t = g_threads; t; t = t->next) {
        mg_dvm_thread_label(t, name, sizeof(name));
        fn(name, t->stack_max == DVM_STACK_ATTACHED_WORDS, user);
    }
    mg_dvm_unlock();
}

void mg_dvm_frame_census(u64 *reserved, u64 *committed, u64 *deepest)
{
    mg_dvm_thread *t;
    int i;
    *reserved = *committed = *deepest = 0;
    mg_dvm_lock();
    for (t = g_threads; t; t = t->next) {
        u64 used = sizeof(mg_dvm_reg) * (u64)(t->stack_below + (size_t)(t->sp - t->stack));
        *reserved += sizeof(mg_dvm_reg) * (u64)(t->stack_words + (t->spare.base ? t->spare.words : 0));
        *committed += sizeof(mg_dvm_reg) * (u64)(t->stack_committed + (t->spare.base ? t->spare.committed : 0));
        for (i = 0; i < t->nsegs; i++) {
            *reserved += sizeof(mg_dvm_reg) * (u64)t->segs[i].words;
            *committed += sizeof(mg_dvm_reg) * (u64)t->segs[i].committed;
        }
        if (t->stack && used > *deepest) *deepest = used;
    }
    mg_dvm_unlock();
}
mg_dvm_thread *mg_dvm_self_attached(void) { return t_self ? t_self : make_self(DVM_STACK_ATTACHED_WORDS); }

bool mg_dvm_frames_in(const void *base, size_t size)
{
    const u8 *lo = (const u8 *)base, *hi = lo + size;
    mg_dvm_thread *t;
    bool in = false;
    int i;
    mg_dvm_lock();
    for (t = g_threads; t && !in; t = t->next) {
        in = (t->stack && (const u8 *)t->stack >= lo && (const u8 *)t->stack < hi) ||
             (t->spare.base && (const u8 *)t->spare.base >= lo && (const u8 *)t->spare.base < hi);
        for (i = 0; i < t->nsegs && i < DVM_STACK_SEGS && !in; i++)
            in = t->segs[i].base && (const u8 *)t->segs[i].base >= lo && (const u8 *)t->segs[i].base < hi;
    }
    mg_dvm_unlock();
    return in;
}

/* --------------------------------------------------------------- allocation */

static mg_jobj *g_out_of_memory;       /* made at the start, for when nothing more can be made */

/* An allocation's bytes go to the collector's count in pieces of at least this much (mg_dvm_thread.gc_unsaid). */
#define GC_PIECE (32u * 1024u)

void mg_dvm_object_roots(void (*fn)(mg_jobj *o, void *user), void *user)
{
    if (g_out_of_memory) fn(g_out_of_memory, user);
    if (g_dvm.app_loader) fn(g_dvm.app_loader, user);
    mg_dvm_loader_roots(fn, user);
}

/*
 * Where objects are made: every 256 KB a thread makes, the method it runs then (mg_dvm_thread.running: the native one for
 * what a native method makes through JNI) and the class of the object, counted; said every ten seconds (mg_java.c's
 * sampler). Yandex Maps made some 50 MB every 3 s, a collection of 160-250 ms each time, the main thread a half of it, and
 * the collector's line could say only whose (package 534).
 */
#define MADE_SAMPLE (256u << 10)
#define MADE_SLOTS 1024
static struct {
    const mg_dvm_method *m, *by;
    const mg_dvm_class *c;
    u32 n;
} g_made[MADE_SLOTS];
static mg_lock g_made_lock = MG_LOCK_NAMED("the objects' census lock");
static u32 g_made_samples;

/* A method of the platform's own library, which makes objects for whoever calls it: StringBuilder's char[], HashMap's nodes. */
static bool made_for_others(const mg_dvm_method *m)
{
    const char *n = m->cls->name;
    return !strncmp(n, "java/", 5) || !strncmp(n, "libcore/", 8) || !strncmp(n, "sun/", 4) || !strncmp(n, "dalvik/", 7);
}

/*
 * `m` made an object of `c`; `t`'s frames say the first method above it that is not the platform's library's (`by`): who
 * the StringBuilder's growing arrays (Arrays.copyOf [C, 16% of what Yandex Maps made) were for. Read by the thread itself.
 */
static void made_note(const mg_dvm_thread *t, const mg_dvm_method *m, const mg_dvm_class *c, u32 samples)
{
    const mg_dvm_method *by = NULL;
    const mg_dvm_frame *f;
    u32 i, tries, depth = 0;
    if (m && made_for_others(m))
        for (f = t->top; f && depth < 32; f = f->prev, depth++)
            if (f->m && !made_for_others(f->m)) {
                by = f->m;
                break;
            }
    i = (u32)((((mg_addr)m >> 4) ^ ((mg_addr)c >> 3) ^ ((mg_addr)by >> 5)) * 2654435761u) & (MADE_SLOTS - 1);
    mg_lock_acquire(&g_made_lock);
    g_made_samples += samples;
    for (tries = 0; tries < 64 && g_made[i].c && (g_made[i].m != m || g_made[i].c != c || g_made[i].by != by); tries++) i = (i + 1) & (MADE_SLOTS - 1);
    if (!g_made[i].c) {
        g_made[i].m = m;
        g_made[i].c = c;
        g_made[i].by = by;
    }
    if (g_made[i].m == m && g_made[i].c == c && g_made[i].by == by) g_made[i].n += samples;
    mg_lock_release(&g_made_lock);
}

void mg_dvm_made_say(void)
{
    char line[2400];
    size_t at;
    u32 all;
    int k;
    mg_lock_acquire(&g_made_lock);
    all = g_made_samples;
    at = (size_t)snprintf(line, sizeof(line), "made: %u MB in all, sampled every 256 KB, by the method that made it and the class (and for whom, when it is the platform's)",
                          (unsigned)(all / 4));
    for (k = 0; k < 14 && all && at + 240 < sizeof(line); k++) {
        u32 best = 0, i, at_best = 0;
        for (i = 0; i < MADE_SLOTS; i++)
            if (g_made[i].c && g_made[i].n > best) {
                best = g_made[i].n;
                at_best = i;
            }
        if (!best || best * 100 < all) break;
        at += (size_t)snprintf(line + at, sizeof(line) - at, ", %u%% %s%s%s%s %s", (unsigned)(best * 100 / all), g_made[at_best].m ? g_made[at_best].m->cls->name : "(no method)",
                               g_made[at_best].m ? "." : "", g_made[at_best].m ? g_made[at_best].m->name : "",
                               g_made[at_best].m && (g_made[at_best].m->flags & DVM_ACC_NATIVE) ? " (native)" : "", g_made[at_best].c->name);
        if (g_made[at_best].by)
            at += (size_t)snprintf(line + at, sizeof(line) - at, " for %s.%s", g_made[at_best].by->cls->name, g_made[at_best].by->name);
        g_made[at_best].n = 0;
    }
    memset(g_made, 0, sizeof(g_made));
    g_made_samples = 0;
    mg_lock_release(&g_made_lock);
    if (all) mg_info("%s", line);
}

/* `fixed`: in the space of objects that never move (mg_dvm_heap_alloc_fixed), as a Class object, a string constant, and the objects of a class that never moves (gc_fixed) are. */
static mg_jobj *alloc_raw(mg_dvm_class *c, int kind, u64 body, bool fixed)
{
    mg_dvm_obj *o = NULL;
    size_t size = MG_DVM_HEADER + (size_t)body;
    mg_dvm_thread *self = mg_dvm_self();
    /*
     * The time it takes, for bytecode's own allocations (those made inside a native method are in that method's time). A
     * collection that runs here is timed whole. The heap's own work is timed for one allocation in 32, which counts for
     * 32: reading the clock twice costs more than an allocation does.
     */
    bool bytecode = self->native_depth == 0, sampled = bytecode && (self->allocs & 31) == 0, due = false;
    u64 started = 0;
    /* (What it does, for the processor's profile: put back at each return below.) */
    const u8 was = mg_dvm_doing(self, DVM_DOING_ALLOC);
    self->allocs++;
    /* What the collector will follow in objects of the class, known before the first of them exists (it may allocate nothing). */
    if (kind != MG_J_PRIM_ARRAY && kind != MG_J_OBJ_ARRAY && kind != MG_J_STRING && !c->ref_slots_ready) mg_dvm_gc_class_ready(c);
    /*
     * A collection, when enough has been made since the last one (mg_dvm_gc.c), before this one is. The thread tells the
     * collector what it made a piece at a time; a collection is then late by less than a piece a thread.
     */
    self->gc_unsaid += size > 0x7FFFFFFFu ? 0x7FFFFFFFu : (u32)size;
    if (self->gc_unsaid >= GC_PIECE) {
        u32 piece = self->gc_unsaid;
        self->gc_unsaid = 0;
        due = mg_dvm_gc_counted(piece);
    }
    if (due) {
        started = bytecode ? mg_time_ticks() : 0;
        mg_dvm_gc("allocation", NULL);
        if (started) self->alloc_ticks += mg_time_ticks() - started;
    }
    if (sampled) started = mg_time_ticks();
    fixed = fixed || c->gc_fixed;
    if (body <= 0x7FFF0000u) o = (mg_dvm_obj *)(fixed ? mg_dvm_heap_alloc_fixed(size) : mg_dvm_heap_alloc(size));
    if (sampled) self->alloc_ticks += (mg_time_ticks() - started) * 32;
    if (!o && body <= 0x7FFF0000u) {
        /* Nothing more to be had: a collection that clears soft references, and once more. */
        started = bytecode ? mg_time_ticks() : 0;
        mg_dvm_gc("out of memory", NULL);
        o = (mg_dvm_obj *)(fixed ? mg_dvm_heap_alloc_fixed(size) : mg_dvm_heap_alloc(size));
        if (started) self->alloc_ticks += mg_time_ticks() - started;
    }
    if (!o) {
        if (!g_out_of_memory) mg_fatal("dvm: out of memory (%u bytes for a %s)", (unsigned)body, c->name);
        mg_dvm_doing(self, was);
        mg_dvm_throw_object(g_out_of_memory);
        return NULL;
    }
    if (g_dvm.profiling) {
        /* Who makes the objects: the innermost method of the thread, a native one included. */
        mg_dvm_thread *t = mg_dvm_self();
        if (t->top) {
            mg_dvm_method_prof *p = mg_dvm_prof(t->top->m);
            p->objects++;
            p->bytes += size;
        }
    }
    o->j.refs = 1;
    o->j.kind = (u8)kind;
    o->j.permanent = true;
    o->j.dvm = true;
    o->j.cls = c->jc;
    o->cls = c;
    o->size = (u32)size;
    self->made_objects++;
    self->made_bytes += size;
    self->made_sample += (u32)size;
    if (self->made_sample >= MADE_SAMPLE) {
        made_note(self, self->running, c, self->made_sample / MADE_SAMPLE);
        self->made_sample %= MADE_SAMPLE;
    }
    if (c->finalizable || c->gc_ref) mg_dvm_gc_born(&o->j);
    mg_dvm_doing(self, was);
    return &o->j;
}

void mg_dvm_get_stats(mg_dvm_stats *out)
{
    memset(out, 0, sizeof(*out));
    out->dex_files = mg_dvm_dex_count();
    out->classes_defined = mg_dvm_defined_count();
    out->classes_linked = (u32)g_dvm.n_linked;
    out->classes_initialised = (u32)g_dvm.n_initialised;
    out->strings_interned = (u32)g_dvm.n_interned;
    {
        /* Every thread's own counts, read without stopping it: each is a word or two only that thread writes. */
        mg_dvm_thread *t;
        u64 objects = g_gone_objects, bytes = g_gone_bytes;
        mg_dvm_lock();
        for (t = g_threads; t; t = t->next) {
            objects += t->made_objects;
            bytes += t->made_bytes;
        }
        mg_dvm_unlock();
        out->objects = objects;
        out->object_bytes = bytes;
    }
    out->instructions = g_dvm.steps;
    out->meta_bytes = (u64)(u32)g_dvm.meta_units * 16;
    out->meta_classes = (u64)(u32)g_dvm.meta_kind_units[DVM_META_CLASS] * 16;
    out->meta_methods = (u64)(u32)g_dvm.meta_kind_units[DVM_META_METHOD] * 16;
    out->meta_fields = (u64)(u32)g_dvm.meta_kind_units[DVM_META_FIELD] * 16;
    out->meta_vtables = (u64)(u32)g_dvm.meta_kind_units[DVM_META_VTABLE] * 16;
    out->meta_dex = (u64)(u32)g_dvm.meta_kind_units[DVM_META_DEX] * 16;
    out->meta_names = (u64)(u32)g_dvm.meta_kind_units[DVM_META_NAME] * 16;
    out->meta_pools = (u64)(u32)g_dvm.meta_kind_units[DVM_META_POOL] * 16;
    out->meta_dex_caches = mg_dvm_dex_cache_bytes();
    out->meta_chunks = mg_dvm_meta_chunks(&out->meta_chunks_fitted);
}

mg_jobj *mg_dvm_alloc_object(mg_dvm_class *c)
{
    mg_jobj *o;
    if (c->prim || c->name[0] == '[' || (c->flags & (DVM_ACC_INTERFACE | DVM_ACC_ABSTRACT)) || c == g_dvm.c_class) {
        mg_dvm_throw("java/lang/InstantiationError", "%s", c->name);
        return NULL;
    }
    if (c == g_dvm.c_string) return mg_dvm_alloc_string(NULL, 0);
    o = alloc_raw(c, MG_J_OBJECT, (u64)c->nslots * sizeof(mg_jvalue), false);
    return o;
}

static u32 element_size(char kind)
{
    switch (kind) {
    case 'Z': case 'B': return 1;
    case 'C': case 'S': return 2;
    case 'I': case 'F': return 4;
    case 'J': case 'D': return 8;
    default: return (u32)sizeof(mg_jobj *);
    }
}

mg_jobj *mg_dvm_alloc_array(mg_dvm_class *array_class, i32 len)
{
    mg_jobj *a;
    u32 esz = element_size(array_class->elem);
    if (len < 0) {
        mg_dvm_throw("java/lang/NegativeArraySizeException", "%d", (int)len);
        return NULL;
    }
    a = alloc_raw(array_class, array_class->elem == 'L' ? MG_J_OBJ_ARRAY : MG_J_PRIM_ARRAY, (u64)(u32)len * esz, false);
    if (!a) return NULL;
    if (array_class->elem == 'L') {
        a->u.oarr.v = (mg_jobj **)(void *)mg_dvm_slots(a);
        a->u.oarr.len = (u32)len;
    } else {
        a->u.arr.data = mg_dvm_slots(a);
        a->u.arr.len = (u32)len;
        a->u.arr.esz = (u8)esz;
        a->u.arr.etype = array_class->elem;
    }
    return a;
}

mg_jobj *mg_dvm_new_array(const char *array_class, i32 len)
{
    MG_ART_ROUTE(mg_artvm_new_array(array_class, len));
    mg_dvm_class *c = array_class[0] == '[' ? mg_dvm_find_class(array_class) : NULL;
    if (!c) {
        if (array_class[0] != '[') mg_dvm_throw("java/lang/IllegalArgumentException", "%s is not an array class", array_class);
        return NULL;
    }
    return mg_dvm_alloc_array(c, len);
}

/* ------------------------------------------------------------------ strings */

/* A string; `fixed`: in the space of objects that never move (a string constant, which is interned and so fixed). */
static mg_jobj *alloc_string_in(const u16 *chars, i32 len, bool fixed)
{
    mg_dvm_class *c = g_dvm.c_string ? g_dvm.c_string : mg_dvm_find_class("java/lang/String");
    mg_jobj *s;
    if (!c) return NULL;
    if (len < 0) len = 0;
    /*
     * The class's slots first (libcore's String has one, its hash), then the text. One unit more than the text, zero:
     * nothing here needs it, and a debugger or a careless reader is the better for it.
     */
    s = alloc_raw(c, MG_J_STRING, (u64)c->nslots * sizeof(mg_jvalue) + ((u64)(u32)len + 1) * 2, fixed);
    if (!s) return NULL;
    s->u.str.u16 = (u16 *)(void *)(mg_dvm_slots(s) + c->nslots);
    s->u.str.len16 = len;
    if (chars && len) memcpy(s->u.str.u16, chars, (size_t)len * 2);
    return s;
}

mg_jobj *mg_dvm_alloc_string(const u16 *chars, i32 len) { return alloc_string_in(chars, len, false); }

mg_jobj *mg_dvm_new_string_utf16(const u16 *chars, i32 len)
{
    MG_ART_ROUTE(mg_artvm_new_string_utf16(chars, len));
    return mg_dvm_alloc_string(chars, len);
}

/* Standard UTF-8 to UTF-16, four-byte sequences becoming surrogate pairs. `out` NULL: only counts. Bad bytes become U+FFFD. */
static i32 utf8_to_utf16(const char *s, u16 *out)
{
    const u8 *p = (const u8 *)s;
    i32 k = 0;
    while (*p) {
        u32 c = *p++;
        int extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1, i;
        if (extra < 0) {
            if (out) out[k] = 0xFFFD;
            k++;
            continue;
        }
        if (extra) c &= (u32)(0x3F >> extra);
        for (i = 0; i < extra && (*p & 0xC0) == 0x80; i++) c = (c << 6) | (*p++ & 0x3F);
        if (c >= 0x10000 && c <= 0x10FFFF) {
            c -= 0x10000;
            if (out) {
                out[k] = (u16)(0xD800 | (c >> 10));
                out[k + 1] = (u16)(0xDC00 | (c & 0x3FF));
            }
            k += 2;
        } else {
            if (out) out[k] = c > 0xFFFF ? 0xFFFD : (u16)c;
            k++;
        }
    }
    return k;
}

mg_jobj *mg_dvm_new_string(const char *utf8)
{
    MG_ART_ROUTE(mg_artvm_new_string(utf8));
    mg_jobj *s;
    if (!utf8) return NULL;
    s = mg_dvm_alloc_string(NULL, utf8_to_utf16(utf8, NULL));
    if (s) utf8_to_utf16(utf8, s->u.str.u16);
    return s;
}

const u16 *mg_dvm_string_utf16(mg_jobj *s, i32 *len)
{
    MG_ART_ROUTE(mg_artvm_string_utf16(s, len));
    if (!s || s->kind != MG_J_STRING) {
        if (len) *len = 0;
        return NULL;
    }
    if (len) *len = s->u.str.len16;
    return s->u.str.u16;
}

const char *mg_dvm_string_utf8(mg_jobj *s)
{
    MG_ART_ROUTE(mg_artvm_string_utf8(s));
    const u16 *u;
    char *out;
    size_t k = 0;
    i32 n, i;
    if (!s || s->kind != MG_J_STRING) return NULL;
    if (s->u.str.utf8) return s->u.str.utf8;
    u = s->u.str.u16;
    n = s->u.str.len16;
    out = (char *)mg_alloc((size_t)n * 3 + 1);
    for (i = 0; i < n; i++) {
        u32 c = u[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00);
            i++;
            out[k++] = (char)(0xF0 | (c >> 18));
            out[k++] = (char)(0x80 | ((c >> 12) & 0x3F));
            out[k++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[k++] = (char)(0x80 | (c & 0x3F));
        } else if (c == 0) {
            /* U+0000 as Java's modified UTF-8 writes it: the text is handed out as a C string and must not end here. */
            out[k++] = (char)0xC0;
            out[k++] = (char)0x80;
        } else if (c < 0x80) {
            out[k++] = (char)c;
        } else if (c < 0x800) {
            out[k++] = (char)(0xC0 | (c >> 6));
            out[k++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[k++] = (char)(0xE0 | (c >> 12));
            out[k++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[k++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[k] = 0;
    /* Two threads may both have made it: one copy is kept. */
    if (mg_atomic_cas_ptr((void *volatile *)(void *)&s->u.str.utf8, NULL, out) != NULL) free(out);
    return s->u.str.utf8;
}

/*
 * The interned strings: a table of their hashes and the strings, open-addressed and grown to stay at most half full, under
 * the runtime's lock. It was 4096 lists of nodes each allocated on its own: an app's tens of thousands of strings made each
 * lookup (a string constant's first use, String.intern) walk a list a dozen long, and each collection walk every node, a
 * cache miss each, with the world stopped.
 */
typedef struct interned {
    u32 hash;
    mg_jobj *s;                        /* NULL: an empty slot */
} interned;

static interned *g_interned;
static u32 g_intern_cap, g_intern_n;   /* slots, a power of two; strings in them */
/*
 * The table as a collection alongside the app found it at its first stop, which its markers read while the app runs
 * (mg_dvm_gc.c, "marking alongside the app"): nothing is ever taken out of the table, so every string it had then is in it;
 * grown meanwhile, it is kept as it was, not freed, until they have read it (mg_dvm_interned_release).
 */
static interned *g_intern_held;
static u32 g_intern_held_cap;
/*
 * The table as one that looks without the runtime's lock finds it (mg_dvm_intern_string): a string interned already is
 * found there with no lock taken. The runtime's lock is held for long stretches by the linking of classes, and Play Store's
 * flags -- three files of 2200 to 3000 flags, their names mostly the same -- are each interned in turn (String.intern) on a
 * thread that holds what its main thread waits for: that thread stood in String.intern, waiting for the lock, in every look
 * at it during the start (the BlackBerry Leap). A table outgrown is never freed (a looker may be in it), which costs at most
 * as much again as the table; a slot is filled hash first and string second, so a looker sees a string whole or not at all.
 */
typedef struct intern_view {
    interned *slots;
    u32 cap;
} intern_view;
static intern_view *volatile g_intern_view;

static u32 hash_utf16(const u16 *s, i32 n)
{
    u32 h = 0;
    i32 i;
    for (i = 0; i < n; i++) h = 31 * h + s[i];
    return h;
}

/* The table twice as large, every string in it again. False when there is no memory for it. */
static bool intern_grow(void)
{
    u32 cap = g_intern_cap ? g_intern_cap * 2 : 4096, i, k;
    interned *t = (interned *)calloc(cap, sizeof(*t));
    if (!t) return false;
    intern_view *v = (intern_view *)malloc(sizeof(*v));
    if (!v) {
        free(t);
        return false;
    }
    for (i = 0; i < g_intern_cap; i++) {
        if (!g_interned[i].s) continue;
        for (k = g_interned[i].hash & (cap - 1); t[k].s; k = (k + 1) & (cap - 1)) {}
        t[k] = g_interned[i];
    }
    /* (The table outgrown is kept: a look without the lock may be in it -- g_intern_view.) */
    g_interned = t;
    g_intern_cap = cap;
    v->slots = t;
    v->cap = cap;
    /* (A full barrier on every host: the table and its view whole before a looker finds them.) */
    mg_atomic_cas_ptr((void *volatile *)(void *)&g_intern_view, (void *)g_intern_view, v);
    return true;
}

/* A string interned already, looked for without the runtime's lock (g_intern_view); NULL where it is not found so. */
static mg_jobj *intern_look(const mg_jobj *s, u32 h)
{
    const intern_view *v = g_intern_view;
    u32 k, tries;
    if (!v) return NULL;
    for (k = h & (v->cap - 1), tries = 0; tries < v->cap; k = (k + 1) & (v->cap - 1), tries++) {
        const volatile interned *slot = (const volatile interned *)&v->slots[k];
        mg_jobj *e = slot->s;
        if (!e) return NULL;
        /* (A hash read before its slot's string is the slot's old one, 0: a miss, and the lock's way is taken.) */
        if (slot->hash == h && e->u.str.len16 == s->u.str.len16 && !memcmp(e->u.str.u16, s->u.str.u16, (size_t)s->u.str.len16 * 2))
            return e;
    }
    return NULL;
}

mg_jobj *mg_dvm_intern_string(mg_jobj *s)
{
    mg_jobj *kept = s;
    bool found = false;
    u32 h, k;
    if (!s || s->kind != MG_J_STRING) return s;
    h = hash_utf16(s->u.str.u16, s->u.str.len16);
    if ((kept = intern_look(s, h)) != NULL) return kept;
    kept = s;
    mg_dvm_lock();
    /* (No memory to grow it, and no room left: the string as it is, not interned.) */
    if ((g_intern_n + 1) * 2 > g_intern_cap && !intern_grow() && g_intern_n + 1 >= g_intern_cap) {
        mg_dvm_unlock();
        return s;
    }
    for (k = h & (g_intern_cap - 1); g_interned[k].s; k = (k + 1) & (g_intern_cap - 1)) {
        mg_jobj *e = g_interned[k].s;
        if (g_interned[k].hash == h && e->u.str.len16 == s->u.str.len16 && !memcmp(e->u.str.u16, s->u.str.u16, (size_t)s->u.str.len16 * 2)) {
            kept = e;
            found = true;
            break;
        }
    }
    if (!found) {
        /* (Never moved by the compaction: the JIT's code holds string constants' addresses, mg_dvm_jit.c.) */
        mg_dvm_obj_fix(s);
        g_interned[k].hash = h;
        /* (The hash, and the string's own words, before the slot's string -- a full barrier: intern_look reads them after it.) */
        mg_atomic_cas_ptr((void *volatile *)(void *)&g_interned[k].s, NULL, s);
        g_intern_n++;
        mg_atomic_add(&g_dvm.n_interned, 1);
        /*
         * Put in while a collection marks alongside the app (its stops take this lock): marked now, as what is made then is,
         * since its second stop does not read the table again (roots_pushed in mg_dvm_gc.c). A string holds no references.
         */
        if (mg_dvm_heap_black()) mg_dvm_heap_set_mark_shared(s);
    }
    mg_dvm_unlock();
    return kept;
}

void mg_dvm_interned_each(void (*fn)(mg_jobj *s, void *user), void *user)
{
    u32 i;
    for (i = 0; i < g_intern_cap; i++)
        if (g_interned[i].s) fn(g_interned[i].s, user);
}

void mg_dvm_interned_part(u32 from, u32 to, void (*fn)(mg_jobj *s, void *user), void *user)
{
    u32 i;
    if (to > g_intern_cap) to = g_intern_cap;
    for (i = from; i < to; i++)
        if (g_interned[i].s) fn(g_interned[i].s, user);
}

u32 mg_dvm_interned_slots(void) { return g_intern_cap; }

/* (With the runtime's lock held: the collection's first stop.) */
u32 mg_dvm_interned_hold(void)
{
    g_intern_held = g_interned;
    g_intern_held_cap = g_interned ? g_intern_cap : 0;
    return g_intern_held_cap;
}

/* (Read while the app runs: a slot filled meanwhile is read as it was or as it is, a word either way.) */
void mg_dvm_interned_held_part(u32 from, u32 to, void (*fn)(mg_jobj *s, void *user), void *user)
{
    const interned *t = g_intern_held;
    u32 i;
    if (to > g_intern_held_cap) to = g_intern_held_cap;
    for (i = from; i < to; i++) {
        mg_jobj *s = ((const volatile interned *)t)[i].s;
        if (s) fn(s, user);
    }
}

void mg_dvm_interned_release(void)
{
    mg_dvm_lock();
    /* (An outgrown table is not freed: intern_grow.) */
    g_intern_held = NULL;
    g_intern_held_cap = 0;
    mg_dvm_unlock();
}

/*
 * String constants given to the app's code as others (mg_dvm_string_swap_add: the flag string-swap-<old>=<new>, a
 * compatibility profile's). TikTok Lite sends "x-tt-lite-enable-h265: 1" with every request, a constant of its own code, and
 * its server then sends H.265 to the phones it lists for hardware decoding; a phone whose graphics processor decodes none
 * gets H.264 without that header. Exactly the old text, in the app's own DEX files only: the boot class path and the
 * framework keep theirs.
 */
static struct {
    char from[96], to[96], why[128];
    volatile i32 said;
} g_swaps[4];
static volatile i32 g_nswaps;

static bool swap_text_ok(const char *s, size_t n)
{
    size_t i;
    if (!n || n >= sizeof(g_swaps[0].from)) return false;
    for (i = 0; i < n; i++)
        if ((u8)s[i] < 0x20 || (u8)s[i] > 0x7E) return false;
    return true;
}

bool mg_dvm_string_swap_add(const char *from_to, const char *why)
{
    const char *eq = from_to ? strchr(from_to, '=') : NULL;
    size_t n, i;
    int k = g_nswaps;
    if (!eq || !swap_text_ok(from_to, (size_t)(eq - from_to)) || !swap_text_ok(eq + 1, strlen(eq + 1))) {
        mg_warn("strings: \"%s\" (%s) is not <old>=<new> of printable ASCII, each under 96 characters: no string is given as another", from_to ? from_to : "",
                why ? why : "");
        return false;
    }
    n = (size_t)(eq - from_to);
    for (i = 0; i < (size_t)k; i++)
        if (strlen(g_swaps[i].from) == n && !memcmp(g_swaps[i].from, from_to, n)) return !strcmp(g_swaps[i].to, eq + 1);
    if (k == (int)MG_COUNT(g_swaps)) {
        mg_warn("strings: %s: no more than %d strings are given as others", why ? why : from_to, (int)MG_COUNT(g_swaps));
        return false;
    }
    memcpy(g_swaps[k].from, from_to, n);
    g_swaps[k].from[n] = 0;
    mg_strlcpy(g_swaps[k].to, eq + 1, sizeof(g_swaps[k].to));
    mg_strlcpy(g_swaps[k].why, why ? why : "", sizeof(g_swaps[k].why));
    mg_atomic_xchg(&g_nswaps, k + 1);
    mg_info("strings: the app's string constant \"%s\" is to be given to its code as \"%s\" (%s)", g_swaps[k].from, g_swaps[k].to, g_swaps[k].why);
    return true;
}

bool mg_dvm_string_swap_at(int i, const char **from, const char **to, const char **why)
{
    if (i < 0 || i >= g_nswaps) return false;
    if (from) *from = g_swaps[i].from;
    if (to) *to = g_swaps[i].to;
    if (why) *why = g_swaps[i].why;
    return true;
}

/* The text the app's code is given for a constant of `d` that is `p` (modified UTF-8, `len16` units), its length in *len16. */
static const u8 *swapped_string(const mg_dvm_dex *d, const u8 *p, u32 *len16)
{
    int i;
    if (!d->app) return p;
    for (i = 0; i < g_nswaps; i++)
        if (*len16 == (u32)strlen(g_swaps[i].from) && !strcmp((const char *)p, g_swaps[i].from)) {
            if (!mg_atomic_xchg(&g_swaps[i].said, 1))
                mg_info("strings: a string %s names was given as \"%s\": \"%s\" of %s (said once)", g_swaps[i].why, g_swaps[i].to, g_swaps[i].from, d->name);
            *len16 = (u32)strlen(g_swaps[i].to);
            return (const u8 *)g_swaps[i].to;
        }
    return p;
}

mg_jobj *mg_dvm_const_string(mg_dvm_dex *d, u32 idx)
{
    mg_jobj *s;
    const u8 *p;
    u16 *out;
    u32 len16, k = 0;
    if (idx >= d->nstr) {
        mg_dvm_throw("java/lang/VerifyError", "string index %u of %u in %s", (unsigned)idx, (unsigned)d->nstr, d->name);
        return NULL;
    }
    s = mg_dvm_cached_string(d, idx);
    if (s) return s;
    p = (const u8 *)mg_dvm_dex_string(d, idx, &len16);
    if (g_nswaps) p = swapped_string(d, p, &len16);
    /* (Made where what never moves is: it is interned, and the JIT's code may hold its address.) */
    s = alloc_string_in(NULL, (i32)len16, true);
    if (!s) return NULL;
    out = s->u.str.u16;
    /* A DEX file's strings are modified UTF-8: one to three bytes a UTF-16 unit, surrogates each on their own, U+0000 as two bytes. */
    while (*p && k < len16) {
        u32 c = *p++;
        if (c < 0x80) out[k++] = (u16)c;
        else if ((c & 0xE0) == 0xC0) {
            out[k++] = (u16)(((c & 0x1F) << 6) | (*p & 0x3F));
            if (*p) p++;
        } else if ((c & 0xF0) == 0xE0) {
            u32 c2 = *p ? *p++ : 0, c3 = *p ? *p++ : 0;
            out[k++] = (u16)(((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F));
        } else out[k++] = 0xFFFD;
    }
    s->u.str.len16 = (i32)k;
    s = mg_dvm_intern_string(s);
    /* (Fixed when interned; one the table had no room for is kept here and in the JIT's code all the same.) */
    mg_dvm_obj_fix(s);
    mg_dvm_cache_put(d->scache, idx, s);
    return s;
}

bool mg_dvm_arraycopy(mg_jobj *src, i32 sp, mg_jobj *dst, i32 dp, i32 n)
{
    i32 i;
    if (!src || !dst) {
        return mg_dvm_throw("java/lang/NullPointerException", "%s", src ? "dst == null" : "src == null");
    }
    if ((src->kind != MG_J_PRIM_ARRAY && src->kind != MG_J_OBJ_ARRAY) || src->kind != dst->kind
        || (src->kind == MG_J_PRIM_ARRAY && src->u.arr.etype != dst->u.arr.etype)) {
        return mg_dvm_throw("java/lang/ArrayStoreException", "arraycopy from a %s to a %s", mg_dvm_class_of(src)->name, mg_dvm_class_of(dst)->name);
    }
    if (sp < 0 || dp < 0 || n < 0 || sp > mg_dvm_array_length(src) - n || dp > mg_dvm_array_length(dst) - n) {
        return mg_dvm_throw("java/lang/ArrayIndexOutOfBoundsException", "src.length=%d srcPos=%d dst.length=%d dstPos=%d length=%d", (int)mg_dvm_array_length(src),
                            (int)sp, (int)mg_dvm_array_length(dst), (int)dp, (int)n);
    }
    if (src->kind == MG_J_PRIM_ARRAY) {
        memmove((u8 *)dst->u.arr.data + (size_t)dp * dst->u.arr.esz, (const u8 *)src->u.arr.data + (size_t)sp * src->u.arr.esz, (size_t)n * src->u.arr.esz);
        return true;
    }
    /* References into an array of a narrower class are checked one by one, and what was stored before the first that does not fit stays. */
    if (!mg_dvm_assignable(mg_dvm_class_of(src)->component, mg_dvm_class_of(dst)->component)) {
        for (i = 0; i < n; i++) {
            mg_jobj *o = src->u.oarr.v[sp + i];
            if (o && !mg_dvm_is_instance(o, mg_dvm_class_of(dst)->component)) {
                return mg_dvm_throw("java/lang/ArrayStoreException", "%s cannot be stored in an array of type %s", mg_dvm_class_of(o)->name, mg_dvm_class_of(dst)->name);
            }
            dst->u.oarr.v[dp + i] = o;
        }
        return true;
    }
    memmove(dst->u.oarr.v + dp, src->u.oarr.v + sp, sizeof(mg_jobj *) * (size_t)n);
    return true;
}

/* ------------------------------------------------------------ Class objects */

mg_jobj *mg_dvm_mirror(mg_dvm_class *c)
{
    mg_jobj *m = c->mirror;
    mg_dvm_class *cc;
    if (m) return m;
    cc = g_dvm.c_class ? g_dvm.c_class : mg_dvm_find_class("java/lang/Class");
    if (!cc) return NULL;
    m = alloc_raw(cc, MG_J_CLASS, (u64)cc->nslots * sizeof(mg_jvalue), true);
    if (!m) return NULL;
    m->native = c;
    m->u.klass.jc = c->jc;
    /*
     * Filled before it is published: a mirror another thread finds must be whole. It was published first and filled after,
     * and a thread that asked for the same class meanwhile had one without its component type, superclass or interfaces --
     * Sberbank's coroutines copying an array (Arrays.copyOf) met a null component type so. Made twice by two threads at
     * once, the first one published stays, the other is an object nothing refers to. (Until then `m` is held by this C
     * stack, which the collector scans.)
     */
    if (g_dvm.fill_mirror) g_dvm.fill_mirror(m, c);
    mg_atomic_cas_ptr((void *volatile *)(void *)&c->mirror, NULL, m);
    return c->mirror;
}

/*
 * The hash of the address the object had when its hash was first asked for. An object's address is its identity while it
 * stays; the compaction (mg_dvm_gc.c) moves objects, and one it moves after its hash was asked for (HASHED) keeps that
 * hash in the collector's table (HASH_KEPT). A thread here holds the object, so it is not moved while this runs.
 */
u32 mg_dvm_identity_hash(const mg_jobj *o)
{
    if (o->dvm) {
        const u8 f = o->gc;
        if (f & MG_JOBJ_HASH_KEPT) return mg_dvm_gc_kept_hash(o);
        if (!(f & MG_JOBJ_HASHED)) mg_dvm_obj_flag((mg_jobj *)o, MG_JOBJ_HASHED);
    }
    return mg_dvm_address_hash(o);
}

/*
 * The flags are one byte of the word that holds kind, permanent and dvm too, which are written once, before the object is
 * anyone else's: an interlocked OR on that word sets one without losing another set at the same time.
 */
_Static_assert(offsetof(mg_jobj, kind) % 4 == 0 && offsetof(mg_jobj, gc) == offsetof(mg_jobj, kind) + 3, "the flags share kind's word");
void mg_dvm_obj_flag(mg_jobj *o, u32 flag)
{
    volatile i32 *word = (volatile i32 *)(void *)((u8 *)o + offsetof(mg_jobj, kind));
    union {
        i32 w;
        u8 b[4];
    } bits;
    i32 old;
    bits.w = 0;
    bits.b[offsetof(mg_jobj, gc) - offsetof(mg_jobj, kind)] = (u8)flag;
    do old = *word;
    while ((old & bits.w) != bits.w && mg_atomic_cas(word, old, old | bits.w) != old);
}

/* ----------------------------------------------------------------- monitors */

/*
 * A Java monitor: a lock with its owner and how many times the owner holds
 * it, made the first time an object is locked. wait() lets go of every level
 * and takes them all back, as Java's does.
 */
typedef struct monitor {
    mg_lock mu;
    mg_cond cv;
    volatile u32 owner;
    int count;
    u32 notified;                      /* counts notify and notifyAll, under mu: how a waiter tells being woken from waking by itself */
    u32 notifier;                      /* the thread of the last notify or notifyAll (its host id), under mu */
} monitor;

static bool g_monitor_trace;
static u32 g_monitor_trace_main;

typedef struct monitor_total {
    u32 object, owner, count;
    const char *cls;
    mg_dvm_method *method;
    u64 ns, max_ns;
} monitor_total;
static monitor_total g_monitor_totals[64];
static int g_monitor_total_count;

/* Written only by the watched main thread, copied while it is suspended.
 * Metadata and numeric addresses only: no retained application objects. */
static void monitor_count_wait(mg_jobj *o, u32 owner, u64 ns, mg_dvm_thread *self)
{
    const char *cls = o->kind == MG_J_CLASS && o->native ? ((mg_dvm_class *)o->native)->name : mg_dvm_class_of(o)->name;
    monitor_total *s;
    int i;
    for (i = 0; i < g_monitor_total_count; ++i)
        if (g_monitor_totals[i].object == (u32)(mg_addr)o && g_monitor_totals[i].cls == cls) break;
    if (i == 64) return;
    if (i == g_monitor_total_count) ++g_monitor_total_count;
    s = &g_monitor_totals[i];
    s->object = (u32)(mg_addr)o;
    s->cls = cls;
    s->owner = owner;
    s->method = self->top ? self->top->m : NULL;
    ++s->count;
    s->ns += ns;
    if (ns > s->max_ns) s->max_ns = ns;
}

void mg_dvm_thread_label(const mg_dvm_thread *t, char *out, size_t n)
{
    const mg_dvm_class *cls;
    snprintf(out, n, "thread %u", (unsigned)t->id);
    for (cls = t->peer ? mg_dvm_class_of(t->peer) : NULL; cls; cls = cls->super) {
        int i;
        for (i = 0; i < cls->nifields; ++i) {
            const mg_dvm_field *field = &cls->ifields[i];
            if (!strcmp(field->name, "name") && !strcmp(field->type, "Ljava/lang/String;")) {
                const mg_jobj *name = mg_dvm_slots(t->peer)[field->slot].l;
                if (name && name->kind == MG_J_STRING && n > 3) {
                    size_t j, len = (size_t)name->u.str.len16;
                    if (len > n - 3) len = n - 3;
                    out[0] = '"';
                    for (j = 0; j < len; ++j) out[1 + j] = name->u.str.u16[j] >= 32 && name->u.str.u16[j] < 127 ? (char)name->u.str.u16[j] : '?';
                    out[1 + len] = '"';
                    out[2 + len] = 0;
                }
                return;
            }
        }
    }
}

typedef struct monitor_sample {
    u32 thread, owner, object;
    u64 waiting_ns;
    const char *object_class;
    u32 waits_on;                      /* the object of the wait() it is in (mg_dvm_thread.waiting_on), and its class */
    const char *waits_on_class;
    char name[80];
    mg_dvm_method *methods[32];
    u32 pcs[32];
    int frames;
} monitor_sample;

/* A thread's Java name (its java.lang.Thread's `name`), under the VM lock; empty when it has none. */
static void thread_name_copy(const mg_dvm_thread *t, char *out, size_t cap)
{
    mg_dvm_class *cls;
    out[0] = 0;
    for (cls = t->peer ? mg_dvm_class_of(t->peer) : NULL; cls; cls = cls->super) {
        int i;
        for (i = 0; i < cls->nifields; ++i) {
            mg_dvm_field *field = &cls->ifields[i];
            if (!strcmp(field->name, "name") && !strcmp(field->type, "Ljava/lang/String;")) {
                mg_jobj *name = mg_dvm_slots(t->peer)[field->slot].l;
                if (name && name->kind == MG_J_STRING) {
                    int j, n = name->u.str.len16;
                    if (n >= (int)cap) n = (int)cap - 1;
                    for (j = 0; j < n; ++j) out[j] = name->u.str.u16[j] < 128 ? (char)name->u.str.u16[j] : '?';
                    out[n] = 0;
                }
                return;
            }
        }
    }
}

/* Copy only while stopped: no allocation, logging or Java calls until every
 * thread has resumed. The VM lock excludes GC and thread-stack destruction. */
static void monitor_sample_copy(mg_dvm_thread *t, monitor_sample *s)
{
    mg_dvm_frame *f;
    mg_jobj *o = t->waiting_monitor;
    s->thread = t->id;
    if (o) {
        monitor *m = (monitor *)MG_DVM_OBJ(o)->monitor;
        s->object = (u32)(mg_addr)o;
        s->object_class = o->kind == MG_J_CLASS && o->native ? ((mg_dvm_class *)o->native)->name : mg_dvm_class_of(o)->name;
        s->owner = m ? m->owner : 0;
        s->waiting_ns = mg_time_monotonic_ns() - t->monitor_wait_ns;
    }
    if (t->waiting_on) {
        mg_jobj *w = t->waiting_on;
        s->waits_on = (u32)(mg_addr)w;
        s->waits_on_class = w->kind == MG_J_CLASS && w->native ? ((mg_dvm_class *)w->native)->name : mg_dvm_class_of(w)->name;
    }
    thread_name_copy(t, s->name, sizeof(s->name));
    for (f = t->top; f && s->frames < 32; f = f->prev) {
        if (!mg_dvm_in_frames(t, f, sizeof(*f)) || !f->m) break;
        s->methods[s->frames] = f->m;
        s->pcs[s->frames++] = f->pc;
    }
}

static MG_HOSTCB void monitor_observer(void *unused)
{
    u64 last = 0, last_totals = 0;
    (void)unused;
    while (g_dvm.running) {
        monitor_sample samples[4];
        monitor_total totals[64];
        mg_dvm_thread *stopped[4], *t;
        mg_thread_regs regs;
        u32 wanted = g_monitor_trace_main;
        int count = 0, ntotals = 0, i, j;
        u64 now;
        mg_sleep_ns(100000000ull);
        now = mg_time_monotonic_ns();
        if (now - last < 2000000000ull) continue;
        memset(samples, 0, sizeof(samples));
        mg_dvm_lock();
        for (t = g_threads; t && t->id != wanted; t = t->next) {}
        if (t && (t->waiting_monitor || now - last_totals >= 5000000000ull) && t->host && mg_thread_suspend(t->host, &regs)) {
            stopped[count++] = t;
            if (now - last_totals >= 5000000000ull) {
                ntotals = g_monitor_total_count;
                memcpy(totals, g_monitor_totals, sizeof(totals));
                last_totals = now;
            }
            if (t->waiting_monitor && now >= t->monitor_wait_ns && now - t->monitor_wait_ns >= 1000000ull) {
                monitor_sample_copy(t, &samples[0]);
                wanted = samples[0].owner;
                while (wanted && count < 4) {
                    bool repeated = false;
                    for (i = 0; i < count; ++i) if (stopped[i]->id == wanted) repeated = true;
                    if (repeated) break;
                    for (t = g_threads; t && t->id != wanted; t = t->next) {}
                    if (!t || !t->host || !mg_thread_suspend(t->host, &regs)) break;
                    /* Ownership can change between observing its id and
                     * stopping that thread. Do not mislabel a former owner. */
                    {
                        mg_jobj *lock = stopped[count - 1]->waiting_monitor;
                        monitor *held = lock ? (monitor *)MG_DVM_OBJ(lock)->monitor : NULL;
                        if (!held || held->owner != t->id) {
                            samples[count - 1].owner = held ? held->owner : 0;
                            mg_thread_resume(t->host);
                            break;
                        }
                    }
                    stopped[count] = t;
                    monitor_sample_copy(t, &samples[count]);
                    wanted = samples[count++].owner;
                }
            }
            for (i = count - 1; i >= 0; --i) mg_thread_resume(stopped[i]->host);
        }
        mg_dvm_unlock();
        for (i = 0; i < 4 && i < ntotals; ++i) {
            int best = i;
            monitor_total tmp, *s;
            for (j = i + 1; j < ntotals; ++j) if (totals[j].ns > totals[best].ns) best = j;
            tmp = totals[i]; totals[i] = totals[best]; totals[best] = tmp;
            s = &totals[i];
            if (s->ns < 10000000ull) continue;
            mg_warn("monitor-total: main=%u object=%08x class=%s waits=%u total=%.1f ms max=%.1f ms last-owner=%u site=%s.%s",
                    g_monitor_trace_main, s->object, s->cls, s->count, (double)s->ns / 1e6, (double)s->max_ns / 1e6, s->owner,
                    s->method ? s->method->cls->name : "?", s->method ? s->method->name : "?");
        }
        if (!samples[0].object) continue;
        last = now;
        for (i = 0; i < count; ++i) {
            monitor_sample *s = &samples[i];
            mg_warn("monitor-trace: %s tid=%u name=%s waiting=%.1f ms object=%08x class=%s owner=%u",
                    i ? "owner" : "MAIN", s->thread, s->name, (double)s->waiting_ns / 1e6,
                    s->object, s->object_class ? s->object_class : "(not entering a monitor)", s->owner);
            for (j = 0; j < s->frames; ++j) {
                mg_dvm_method *m = s->methods[j];
                mg_warn("monitor-trace: tid=%u #%d %s.%s%s pc=%u line=%d", s->thread, j,
                        m->cls->name, m->name, m->sig, s->pcs[j], mg_dvm_dex_line(m, s->pcs[j]));
            }
        }
    }
}

void mg_dvm_monitor_trace_start(void)
{
    mg_thread *observer;
    if (g_monitor_trace) return;
    g_monitor_trace_main = mg_dvm_self()->id;
    g_monitor_trace = true;
    observer = mg_thread_start(monitor_observer, NULL, 128u * 1024u, "monitor-observer");
    if (observer) {
        mg_thread_detach(observer);
        mg_info("monitor-trace: watching Java main tid=%u; waits >=1 ms, at most one sample per 2 s; object totals every 5 s", g_monitor_trace_main);
    } else {
        g_monitor_trace = false;
        mg_warn("monitor-trace: observer could not start");
    }
}

/*
 * The flag trace-stacks (mg_java.c starts it): five seconds after the app's main thread starts and every two seconds after,
 * the Java stack of every thread whose stack changed since the round before is said in the log, its 24 top frames; the
 * others are counted in one line. The first round says all of them. A thread that ends is said as it ends (thread_ends),
 * and one that could not be stopped is named. That says where an app that stands still with nothing in the log is waiting,
 * and which threads came and went in between (VK mp3 mod's sign-in stopped after its anonymous token, with every thread
 * idle ten seconds later). Each thread is stopped only while its frames are copied, under the VM lock, as for the monitor
 * trace. After the app was suspended the rounds go on from when it resumed. At most 6000 lines a run.
 */
#define STACKS_THREADS 64
#define STACKS_FRAMES 24

static volatile i32 g_stacks_lines;

static bool stacks_line_left(void)
{
    return mg_atomic_add(&g_stacks_lines, 1) <= 6000;
}

static bool same_stack(const monitor_sample *a, const monitor_sample *b)
{
    int i;
    if (a->thread != b->thread || a->frames != b->frames) return false;
    for (i = 0; i < a->frames; ++i)
        if (a->methods[i] != b->methods[i] || a->pcs[i] != b->pcs[i]) return false;
    return true;
}

/* A thread that ends, said by itself on its way out (thread_ends), with the frames it still has. */
static void stacks_thread_ends(mg_dvm_thread *t)
{
    monitor_sample s;
    memset(&s, 0, sizeof(s));
    monitor_sample_copy(t, &s);
    if (stacks_line_left()) mg_info("stacks: thread %u \"%s\" ends, %d Java frames left", s.thread, s.name, s.frames);
}

static MG_HOSTCB void stacks_observer(void *unused)
{
    static monitor_sample now[STACKS_THREADS], before[STACKS_THREADS];
    int nbefore = 0, round = 1;
    u64 next = mg_time_monotonic_ns() + 5000000000ull, last = 0;
    (void)unused;
    while (g_dvm.running && mg_atomic_add(&g_stacks_lines, 0) < 6000) {
        mg_dvm_thread *t;
        mg_thread_regs regs;
        u32 missed[8];
        int count = 0, more = 0, nmissed = 0, same = 0, i, j, k;
        char missing[96];
        u64 at;
        mg_sleep_ns(100000000ull);
        at = mg_time_monotonic_ns();
        /* A sleep far longer than asked for: the app was suspended. The rounds go on from now, not to make up for it. */
        if (last && at - last > 1000000000ull && next < at) next = at;
        last = at;
        if (at < next) continue;
        next = at + 2000000000ull;
        memset(now, 0, sizeof(now));
        mg_dvm_lock();
        for (t = g_threads; t; t = t->next) {
            if (count == STACKS_THREADS) {
                ++more;
                continue;
            }
            if (!t->host || !mg_thread_suspend(t->host, &regs)) {
                if (nmissed < (int)MG_COUNT(missed)) missed[nmissed++] = t->id;
                continue;
            }
            monitor_sample_copy(t, &now[count++]);
            mg_thread_resume(t->host);
        }
        mg_dvm_unlock();
        for (i = 0; i < count; ++i) {
            for (k = 0; k < nbefore && !same_stack(&now[i], &before[k]); ++k) {}
            if (k < nbefore) ++same;
        }
        missing[0] = 0;
        for (i = 0, k = 0; i < nmissed && k < (int)sizeof(missing) - 16; ++i)
            k += snprintf(missing + k, sizeof(missing) - (size_t)k, "%s%u", i ? ", " : "; not stopped: ", (unsigned)missed[i]);
        if (!stacks_line_left()) break;
        mg_info("stacks: round %d, %d Java threads, %d as two seconds before%s%s", round, count + nmissed + more, same, more ? " (and more not said)" : "",
                missing);
        for (i = 0; i < count; ++i) {
            monitor_sample *s = &now[i];
            for (k = 0; k < nbefore && !same_stack(s, &before[k]); ++k) {}
            if (k < nbefore) continue;
            if (!stacks_line_left()) break;
            if (s->object)
                mg_info("stacks: thread %u \"%s\", waiting %.1f s for the monitor of a %s that thread %u holds:", s->thread, s->name,
                        (double)s->waiting_ns / 1e9, s->object_class ? s->object_class : "?", s->owner);
            else
                mg_info("stacks: thread %u \"%s\"%s", s->thread, s->name, s->frames ? ":" : ": no Java frames");
            for (j = 0; j < s->frames && j < STACKS_FRAMES && stacks_line_left(); ++j) {
                mg_dvm_method *m = s->methods[j];
                int line = mg_dvm_dex_line(m, s->pcs[j]);
                if (m->flags & DVM_ACC_NATIVE) mg_info("stacks:   %s.%s (native)", m->cls->name, m->name);
                else if (line >= 0) mg_info("stacks:   %s.%s line %d", m->cls->name, m->name, line);
                else mg_info("stacks:   %s.%s at %u", m->cls->name, m->name, s->pcs[j]);
            }
        }
        memcpy(before, now, sizeof(before));
        nbefore = count;
        ++round;
    }
}

/*
 * Every Java thread's stack now, once (megler_say_stacks: the shell's flag ui-stacks-<n>, set while the app runs). trace-stacks
 * is read at the app's start and says its 6000 lines in the first minutes of an app with a hundred threads: TikTok Lite stood
 * still at a swipe after eight (0.1.0.916), its threads by then said nowhere. All of them here, their top 32 frames, with the
 * monitor one waits to enter (and who holds it) and the object one waits on. Each is stopped only while its frames are copied,
 * under the VM lock, as for trace-stacks; the samples are made before and said after, nothing allocated while one is stopped.
 */
void mg_dvm_stacks_say(void)
{
    enum { MOST = 512 };
    monitor_sample *s = (monitor_sample *)calloc(MOST, sizeof(*s));
    mg_dvm_thread *t;
    mg_thread_regs regs;
    int count = 0, more = 0, nmissed = 0, i, j;
    u32 missed[16];
    if (!s) {
        mg_warn("stacks: no memory for the Java threads' round");
        return;
    }
    mg_dvm_lock();
    for (t = g_threads; t; t = t->next) {
        if (count == MOST) {
            ++more;
            continue;
        }
        if (t->host && t->host == mg_thread_current()) {
            monitor_sample_copy(t, &s[count++]);
            continue;
        }
        if (!t->host || !mg_thread_suspend(t->host, &regs)) {
            if (nmissed < (int)MG_COUNT(missed)) missed[nmissed] = t->id;
            ++nmissed;
            continue;
        }
        monitor_sample_copy(t, &s[count++]);
        mg_thread_resume(t->host);
    }
    mg_dvm_unlock();
    mg_info("stacks: every Java thread now (asked for while the app runs): %d of them said, %d more not, %d not stopped", count, more, nmissed);
    for (i = 0; i < nmissed && i < (int)MG_COUNT(missed); ++i) mg_info("stacks: thread %u could not be stopped", missed[i]);
    for (i = 0; i < count; ++i) {
        const monitor_sample *x = &s[i];
        if (x->object)
            mg_info("stacks: thread %u \"%s\", waiting %.1f s to enter the monitor of a %s (%08x) that thread %u holds:", x->thread, x->name,
                    (double)x->waiting_ns / 1e9, x->object_class ? x->object_class : "?", x->object, x->owner);
        else if (x->waits_on)
            mg_info("stacks: thread %u \"%s\", in wait() of a %s (%08x):", x->thread, x->name, x->waits_on_class ? x->waits_on_class : "?", x->waits_on);
        else
            mg_info("stacks: thread %u \"%s\"%s", x->thread, x->name, x->frames ? ":" : ": no Java frames");
        for (j = 0; j < x->frames; ++j) {
            mg_dvm_method *m = x->methods[j];
            int line = mg_dvm_dex_line(m, x->pcs[j]);
            if (m->flags & DVM_ACC_NATIVE) mg_info("stacks:   %s.%s (native)", m->cls->name, m->name);
            else if (line >= 0) mg_info("stacks:   %s.%s line %d", m->cls->name, m->name, line);
            else mg_info("stacks:   %s.%s at %u", m->cls->name, m->name, x->pcs[j]);
        }
    }
    free(s);
}

bool mg_dvm_thread_name_of(u32 id, char *out, size_t cap)
{
    mg_dvm_thread *t;
    bool found = false;
    if (!cap) return false;
    out[0] = 0;
    if (!id) return false;
    mg_dvm_lock();
    for (t = g_threads; t && t->id != id; t = t->next) {}
    if (t) {
        thread_name_copy(t, out, cap);
        found = true;
    }
    mg_dvm_unlock();
    return found;
}

bool mg_dvm_thread_name_of_host(const mg_thread *h, char *out, size_t cap, u32 *id)
{
    mg_dvm_thread *t;
    bool found = false;
    if (!cap) return false;
    out[0] = 0;
    if (id) *id = 0;
    if (!h) return false;
    mg_dvm_lock();
    for (t = g_threads; t && t->host != h; t = t->next) {}
    if (t) {
        thread_name_copy(t, out, cap);
        if (id) *id = t->id;
        found = true;
    }
    mg_dvm_unlock();
    return found;
}

/*
 * The main thread standing in a wait (the sampler's report, mg_java.c hot_main): its stack, with the object of its wait() or
 * the monitor it waits to enter and that monitor's owner, and the stacks of the threads that wait to enter a monitor, the
 * owners named. Each thread is stopped only while its frames are copied, under the VM lock, as for trace-stacks. TikTok
 * Lite's screen stayed black on a Lumia 650 with its main thread in Object.wait for minutes, and the log did not say whose
 * wait (package 619; trace-stacks had used up its 6000 lines on 190 threads first). This report, in 620, found it idle in its
 * looper: the window behind the app's translucent consent activity had been taken away (AppRunner.launch).
 */
#define STUCK_THREADS 120
#define STUCK_FRAMES 16

static void stuck_frames(const monitor_sample *s, int most)
{
    int j;
    for (j = 0; j < s->frames && j < most; ++j) {
        mg_dvm_method *m = s->methods[j];
        int line = mg_dvm_dex_line(m, s->pcs[j]);
        if (m->flags & DVM_ACC_NATIVE) mg_warn("stuck:   %s.%s (native)", m->cls->name, m->name);
        else if (line >= 0) mg_warn("stuck:   %s.%s line %d", m->cls->name, m->name, line);
        else mg_warn("stuck:   %s.%s at %u", m->cls->name, m->name, s->pcs[j]);
    }
    if (s->frames > most) mg_warn("stuck:   (%d frames more)", s->frames - most);
}

/*
 * Whether a sample's wait is its looper's: the first frame that is not Object.wait is MessageQueue.next, where Megler's queue
 * waits for its next message -- a main thread with nothing to do, not one that stands in a wait. The data app's main thread was
 * said so at its start, idle.
 */
static bool looper_idle(const monitor_sample *s);

/*
 * Whether a sample is of a thread with nothing to do: its looper's wait (looper_idle), or a pool's worker waiting for a task
 * (ThreadPoolExecutor.getTask, ScheduledThreadPoolExecutor's queue). For the flag stuck-all.
 */
static bool sample_idle(const monitor_sample *s)
{
    int j;
    if (looper_idle(s)) return true;
    for (j = 0; j < s->frames; ++j) {
        const mg_dvm_method *m = s->methods[j];
        if (!strcmp(m->name, "getTask") && strstr(m->cls->name, "ThreadPoolExecutor")) return true;
        if (!strcmp(m->name, "take") && strstr(m->cls->name, "Queue")) return true;
    }
    return false;
}

static bool looper_idle(const monitor_sample *s)
{
    int j;
    for (j = 0; j < s->frames; ++j) {
        const mg_dvm_method *m = s->methods[j];
        if (!strcmp(m->cls->name, "java/lang/Object") && !strcmp(m->name, "wait")) continue;
        return !strcmp(m->cls->name, "android/os/MessageQueue") && !strcmp(m->name, "next");
    }
    return false;
}

bool mg_dvm_stuck_say(mg_dvm_thread *main_thread, double seconds, const void **idle_on)
{
    static monitor_sample s[STUCK_THREADS];
    mg_dvm_thread *t;
    mg_thread_regs regs;
    int count = 0, blocked = 0, holders = 0, i, k;
    u32 want;
    bool main_copied = false;
    const void *on = NULL;
    memset(s, 0, sizeof(s));
    mg_dvm_lock();
    for (t = g_threads; t && t != main_thread; t = t->next) {}
    if (t && t->host && mg_thread_suspend(t->host, &regs)) {
        monitor_sample_copy(t, &s[count++]);
        on = (const void *)t->waiting_on;
        mg_thread_resume(t->host);
        main_copied = true;
    }
    /* (seconds 0: asked every 10 s by the flag stuck-force, mg_java.c -- said whatever the main thread does.) */
    if (main_copied && looper_idle(&s[0]) && seconds > 0) {
        mg_dvm_unlock();
        if (idle_on) *idle_on = on;
        return false;
    }
    for (t = g_threads; t; t = t->next) {
        if (t == main_thread || !t->waiting_monitor) continue;
        ++blocked;
        if (count == STUCK_THREADS || !t->host || !mg_thread_suspend(t->host, &regs)) continue;
        monitor_sample_copy(t, &s[count++]);
        mg_thread_resume(t->host);
    }
    /*
     * And the owner of the monitor the main thread waits for -- and that owner's owner, where it waits for another -- when
     * it waits to enter none itself and so is not among those: what it does with the monitor held is what holds the main
     * thread up. Smash Hit's main thread stood for good waiting for a HashMap of Google Play services' client library, and
     * the report named only the number of the thread that held it (0.1.0.681).
     */
    for (k = 0, want = main_copied ? s[0].owner : 0; want && k < 4 && count < STUCK_THREADS; ++k) {
        for (i = 0; i < count && s[i].thread != want; ++i) {}
        if (i < count) {
            want = s[i].owner;
            continue;
        }
        for (t = g_threads; t && t->id != want; t = t->next) {}
        if (!t || !t->host || !mg_thread_suspend(t->host, &regs)) break;
        monitor_sample_copy(t, &s[count]);
        mg_thread_resume(t->host);
        want = s[count++].owner;
        ++holders;
    }
    /*
     * With the flag stuck-all, every other thread that has something to do as well: a main thread that waits on a future
     * waits for a thread no monitor names (Play Store's, in its activity's lifecycle callbacks, for a LightweightExecutor's
     * task).
     */
    if (mg_flag("stuck-all")) {
        const bool idle_too = mg_flag("stuck-idle");
        for (t = g_threads; t && count < STUCK_THREADS; t = t->next) {
            if (t == main_thread || t->waiting_monitor || !t->host) continue;
            for (i = 0; i < count && s[i].thread != t->id; ++i) {}
            if (i < count || !mg_thread_suspend(t->host, &regs)) continue;
            monitor_sample_copy(t, &s[count]);
            mg_thread_resume(t->host);
            if (s[count].frames && (idle_too || !sample_idle(&s[count]))) ++count;
        }
    }
    mg_dvm_unlock();
    if (!main_copied) {
        mg_warn("stuck: the main thread has stood %.1f s in a wait, and could not be stopped to see where", seconds);
        return true;
    }
    mg_warn("stuck: the main thread has stood %.1f s in a wait; its stack, %d of the %d other threads that wait to enter a monitor, and %d "
            "holder%s of the monitors waited for:", seconds, count - 1 - holders, blocked, holders, holders == 1 ? "" : "s");
    for (i = 0; i < count; ++i) {
        const monitor_sample *x = &s[i];
        if (x->object)
            mg_warn("stuck: thread %u \"%s\", waiting %.1f s for the monitor of a %s (%08x) that thread %u holds:", x->thread, x->name,
                    (double)x->waiting_ns / 1e9, x->object_class ? x->object_class : "?", x->object, x->owner);
        else if (x->waits_on)
            mg_warn("stuck: thread %u \"%s\", in wait() of a %s (%08x):", x->thread, x->name, x->waits_on_class ? x->waits_on_class : "?",
                    x->waits_on);
        else
            mg_warn("stuck: thread %u \"%s\"%s", x->thread, x->name, x->frames ? ":" : ": no Java frames");
        stuck_frames(x, i ? STUCK_FRAMES : 32);
    }
    return true;
}

/*
 * Whether a thread stands waiting to enter a monitor that another holds: `waiter` waits for a monitor of `holder`'s, or for
 * one whose holder waits for one of `holder`'s, and so on, four monitors at most. That is exact, not a guess: a thread that
 * waits to enter a monitor lets none of its own go, so `waiter` runs nothing until `holder` lets its monitor go. For
 * megler.MicroG, whose threads wait for the app's main thread to attach Google Play services' Application
 * (megler.Native.mainWaitsForMe): a main thread that waits for a monitor of the waiting thread's attaches nothing, and the
 * thread waited its ten seconds for nothing (Citymapper, at every start).
 *
 * A thread that waits for no monitor is not stopped: its field alone is read. One that does is stopped while its monitor's
 * owner is read (the monitor's object is its own while it waits, as mg_dvm_stuck_say reads it), under the VM's lock, which
 * keeps the threads.
 */
bool mg_dvm_waits_for(mg_dvm_thread *waiter, u32 holder)
{
    mg_dvm_thread *t = waiter;
    mg_thread_regs regs;
    const u32 me = mg_thread_self_id();
    bool found = false;
    int k;
    if (!waiter || !waiter->waiting_monitor) return false;
    mg_dvm_lock();
    for (k = 0; t && k < 4; ++k) {
        mg_dvm_thread *next;
        mg_jobj *o;
        monitor *m;
        u32 owner;
        if (t->id == me || !t->waiting_monitor || !t->host || !mg_thread_suspend(t->host, &regs)) break;
        o = t->waiting_monitor;
        m = o ? (monitor *)MG_DVM_OBJ(o)->monitor : NULL;
        owner = m ? m->owner : 0;
        mg_thread_resume(t->host);
        if (!owner || owner == t->id) break;
        if (owner == holder) {
            found = true;
            break;
        }
        for (next = g_threads; next && next->id != owner; next = next->next) {}
        t = next;
    }
    mg_dvm_unlock();
    return found;
}

void mg_dvm_stacks_trace_start(void)
{
    mg_thread *observer;
    if (g_stacks_trace) return;
    g_stacks_trace = true;
    observer = mg_thread_start(stacks_observer, NULL, 64u * 1024u, "stacks-observer");
    if (observer) {
        mg_thread_detach(observer);
        mg_info("stacks: every Java thread's stack in 5 s, then those that changed every 2 s, and threads as they end (the flag trace-stacks)");
    } else {
        mg_warn("stacks: the observer could not start");
    }
}

void mg_dvm_object_dying(void *p)
{
    mg_dvm_obj *o = (mg_dvm_obj *)p;
    int i;
    if (o->monitor) free(o->monitor);
    if (o->j.kind == MG_J_STRING && o->j.u.str.utf8) free(o->j.u.str.utf8);
    /* A string AllocObject made and a JNI call of a String constructor filled keeps its text in a buffer of its own (mg_jni.c). */
    if (o->j.kind == MG_J_STRING && o->j.native) free(o->j.native);
    if (o->j.fields) {
        mg_dvm_gc_fields_gone(&o->j);
        for (i = 0; i < o->j.nfields; i++) free(o->j.fields[i].name);
        free(o->j.fields);
    }
    /* (A reference object no longer counts toward the collector's list of those it finds while marking.) */
    if (o->cls && o->cls->gc_ref && o->j.kind == MG_J_OBJECT) mg_dvm_gc_reference_gone();
    /* (Moved after its identity hash was asked for: the hash kept for it goes too.) */
    if (o->j.gc & MG_JOBJ_HASH_KEPT) mg_dvm_gc_hash_gone(&o->j);
}

static monitor *monitor_of(mg_jobj *o)
{
    mg_dvm_obj *d = MG_DVM_OBJ(o);
    monitor *m = (monitor *)d->monitor;
    if (m) return m;
    m = (monitor *)mg_alloc(sizeof(*m));
    mg_lock_init(&m->mu);
    mg_cond_init(&m->cv);
    if (mg_atomic_cas_ptr(&d->monitor, NULL, m) != NULL) free(m);
    return (monitor *)d->monitor;
}

/* The class an object stands for in a wait's report: a Class object's own class, any other's. */
static mg_dvm_class *wait_class(mg_jobj *o)
{
    return o->kind == MG_J_CLASS && o->native ? (mg_dvm_class *)o->native : mg_dvm_class_of(o);
}

/*
 * The Java method that waits: the first frame from the top that is not the wait's own machinery -- Object.wait, Thread's
 * parking, Unsafe's, java.util.concurrent's (a latch, a future, a lock, a queue) -- so that a FutureTask.get on the main
 * thread is said as its caller's, not as Thread.parkFor$'s.
 */
static bool wait_machinery(const mg_dvm_method *m)
{
    const char *c = m->cls->name;
    if (!strcmp(c, "java/lang/Object")) return !strcmp(m->name, "wait");
    if (!strcmp(c, "java/lang/Thread")) return !strncmp(m->name, "park", 4) || !strcmp(m->name, "sleep");
    return !strcmp(c, "sun/misc/Unsafe") || !strncmp(c, "java/util/concurrent/", 21);
}

static mg_dvm_method *wait_caller(const mg_dvm_thread *t)
{
    const mg_dvm_frame *f;
    for (f = t->top; f; f = f->prev)
        if (f->m && !wait_machinery(f->m)) return f->m;
    return NULL;
}

void mg_dvm_monitor_enter(mg_jobj *o)
{
    monitor *m = monitor_of(o);
    u32 me = mg_thread_self_id();
    if (m->owner == me) {
        m->count++;
        return;
    }
    if (!mg_lock_try(&m->mu)) {
        /* Another thread has it: the wait, counted for bytecode's own monitor-enter (inside a native method it is the method's). */
        mg_dvm_thread *self = mg_dvm_self();
        u64 started = self->native_depth ? 0 : mg_time_ticks();
        u32 observed_owner = m->owner;
        /* (Published always, not for trace-monitors alone: a report of the main thread standing in a wait names the threads
           waiting to enter a monitor, mg_dvm_stuck_say.) */
        const u8 was = mg_dvm_doing(self, DVM_DOING_MONITOR);
        self->monitor_wait_ns = mg_time_monotonic_ns();
        self->waiting_cls = wait_class(o);
        self->waiting_caller = self->top ? self->top->m : NULL;
        self->waiting_holder = observed_owner;
        self->waiting_monitor = o;
        mg_lock_acquire(&m->mu);
        self->waiting_monitor = NULL;
        mg_dvm_doing(self, was);
        if (g_monitor_trace && me == g_monitor_trace_main)
            monitor_count_wait(o, observed_owner, mg_time_monotonic_ns() - self->monitor_wait_ns, self);
        if (started) self->blocked_ticks += mg_time_ticks() - started;
    }
    m->owner = me;
    m->count = 1;
}

bool mg_dvm_monitor_exit(mg_jobj *o)
{
    monitor *m = (monitor *)MG_DVM_OBJ(o)->monitor;
    if (!m || m->owner != mg_thread_self_id()) return false;
    if (--m->count == 0) {
        m->owner = 0;
        mg_lock_release(&m->mu);
    }
    return true;
}

/* The gate parked threads leave their wait through while a collection's stop holds them (mg_dvm_thread.parked). */
static mg_lock g_park_lock = MG_LOCK_INIT;
static mg_cond g_park_cond = MG_COND_INIT;

bool mg_dvm_park_hold(mg_dvm_thread *t) { return mg_atomic_cas(&t->parked, 1, 2) == 1; }

void mg_dvm_park_release(mg_dvm_thread *t)
{
    mg_lock_acquire(&g_park_lock);
    mg_atomic_cas(&t->parked, 2, 1);
    mg_cond_broadcast(&g_park_cond);
    mg_lock_release(&g_park_lock);
}

/*
 * Out of the parked state, 1 to 0; while a stop holds the thread (2), it waits for the stop to let it go -- with the
 * monitor's lock let go meanwhile, taken again after, as wait() takes it again anyway: the collector's threads may want it.
 */
static void park_leave(mg_dvm_thread *self, monitor *m)
{
    if (mg_atomic_cas(&self->parked, 1, 0) == 1) return;
    mg_lock_release(&m->mu);
    mg_lock_acquire(&g_park_lock);
    while (mg_atomic_cas(&self->parked, 1, 0) != 1) mg_cond_wait(&g_park_cond, &g_park_lock);
    mg_lock_release(&g_park_lock);
    mg_lock_acquire(&m->mu);
}

/*
 * wait()'s wait, parked: the callee-saved registers into the thread's record, the stack from here up left alone, and the
 * thread marked parked (1) before it waits; out of it (park_leave) before anything else. Nothing here holds an object:
 * the caller's (the object waited on) is in its frame or its registers, which setjmp has put in park_regs. A function of
 * its own, never inlined, so that its caller's frame is above `park_sp`.
 */
static MG_NOINLINE void park_wait(mg_dvm_thread *self, monitor *m, u32 seen, u64 deadline)
{
    volatile mg_addr here = 0;
    if (setjmp(self->park_regs) == 0) {
        self->park_sp = (mg_addr)&here;
        mg_atomic_xchg(&self->parked, 1);
    }
    while (m->notified == seen && !self->interrupted) {
        u64 now;
        if (!deadline) {
            mg_cond_wait(&m->cv, &m->mu);
            continue;
        }
        now = mg_time_monotonic_ns();
        if (now >= deadline) break;
        mg_cond_wait_ns(&m->cv, &m->mu, deadline - now);
    }
    park_leave(self, m);
    (void)here;
}

bool mg_dvm_monitor_wait(mg_jobj *o, i64 ms)
{
    monitor *m = (monitor *)MG_DVM_OBJ(o)->monitor;
    u32 me = mg_thread_self_id();
    int held;
    if (!m || m->owner != me) return false;
    held = m->count;
    m->count = 0;
    m->owner = 0;
    if (g_dvm.step_limit) {
        /*
         * Under a step limit nothing may wait: the wait ends at once, as Java allows any wait to (a spurious wakeup), and code
         * that waits in a loop then uses its steps up. Others get their turn at the monitor meanwhile.
         */
        mg_lock_release(&m->mu);
        mg_thread_yield();
        mg_lock_acquire(&m->mu);
    } else {
        /*
         * Until notified, or until the time is up by the clock: the host's wait may end early by itself, and on Windows a
         * timed one ends at a tick of the system timer, which can be most of the time asked for too soon. Java allows a
         * wait to end for no reason, but code that sleeps by waiting should get the time it asked for.
         */
        u32 seen = m->notified;
        u64 started = mg_time_monotonic_ns(), deadline = ms > 0 ? started + (u64)ms * 1000000ull : 0;
        mg_dvm_thread *self = mg_dvm_self();
        /*
         * Or until the thread is interrupted (Thread.interrupt), which Object.wait and Thread.sleep then throw for: at once
         * when it already was, as Java's do. The object is told before the flag is looked at, and Thread.interrupt sets the
         * flag before it looks for the object, each with the processor's writes settled between (the exchange): one of the
         * two sees what the other wrote, so no interrupt falls between this look and the wait (mg_dvm_monitor_interrupt).
         */
        self->waiting_cls = wait_class(o);
        self->waiting_caller = wait_caller(self);
        self->waiting_on = o;
        mg_atomic_xchg(&self->wait_sync, 1);
        park_wait(self, m, seen, deadline);
        self->waiting_on = NULL;
        self->woken_by = m->notified != seen ? m->notifier : 0;
        self->waited_ns += mg_time_monotonic_ns() - started;
    }
    m->owner = me;
    m->count = held;
    return true;
}

/*
 * Thread.interrupt for a thread that may be inside wait() on any object: the wait ends, and Object.wait finds the flag,
 * already set by the caller, and throws InterruptedException. ExoPlayer ends a released player's loading thread so
 * (Loader.release interrupts it), a thread that waits in ConditionVariable.block for the player to ask for more: left
 * waiting for good, it never closed its data source, and what that held -- the connection, the cache's span being
 * written -- was never let go.
 *
 * The waiter is woken through its monitor's condition, which has to be signalled with the monitor's lock held or by its
 * owner, or the signal can fall between the waiter's look at the flag and its wait. The lock is only tried: whoever owns
 * the monitor in Java may hold it for long, or be waiting for this very thread. When the try fails with an owner, the
 * waiter is past that look (it owned the lock until its wait let go of it) and the signal reaches it; with no owner, a
 * waiter is between the two, and a moment later it is not.
 */
void mg_dvm_monitor_interrupt(mg_dvm_thread *t)
{
    u32 me = mg_thread_self_id();
    int tries;
    mg_atomic_xchg(&t->wait_sync, 1);
    for (tries = 0; tries < 200; tries++) {
        mg_jobj *o = t->waiting_on;
        monitor *m = o ? (monitor *)MG_DVM_OBJ(o)->monitor : NULL;
        if (!m || !t->interrupted) return;
        if (m->owner == me) {
            mg_cond_broadcast(&m->cv);
            return;
        }
        if (mg_lock_try(&m->mu)) {
            mg_cond_broadcast(&m->cv);
            mg_lock_release(&m->mu);
            return;
        }
        if (m->owner) {
            mg_cond_broadcast(&m->cv);
            return;
        }
        mg_sleep_ns(100000);
    }
}

bool mg_dvm_monitor_notify(mg_jobj *o, bool all)
{
    monitor *m = (monitor *)MG_DVM_OBJ(o)->monitor;
    if (!m || m->owner != mg_thread_self_id()) return false;
    m->notified++;
    m->notifier = m->owner;
    if (all) mg_cond_broadcast(&m->cv);
    else mg_cond_signal(&m->cv);
    return true;
}

/* --------------------------------------------------------------- exceptions */

void mg_dvm_throw_object(mg_jobj *e)
{
    MG_ART_ROUTE_VOID(mg_artvm_throw_object(e));
    mg_dvm_self()->pending = e;
}
mg_jobj *mg_dvm_pending(void)
{
    MG_ART_ROUTE(mg_artvm_pending());
    return mg_dvm_self()->pending;
}
void mg_dvm_clear_pending(void)
{
    MG_ART_ROUTE_VOID(mg_artvm_clear_pending());
    mg_dvm_self()->pending = NULL;
}

bool mg_dvm_throw(const char *cls, const char *fmt, ...)
{
    mg_dvm_class *c;
    char msg[600];
#if MG_ARCH_ARM32
    if (mg_artvm_routed()) {
        va_list ap;
        bool r;
        va_start(ap, fmt);
        r = mg_artvm_throw_fmt(cls, fmt, ap);
        va_end(ap);
        return r;
    }
#endif
    msg[0] = 0;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
    }
    if (g_dvm.trace >= 1) mg_info("dvm: throw %s: %s", cls, msg);
    if (!mg_dvm_class_exists(cls)) {
        /* The boot class path has no such exception: say that instead, with what was meant. */
        if (!strcmp(cls, "java/lang/NoClassDefFoundError")) mg_fatal("dvm: the boot class path has no java.lang.NoClassDefFoundError to throw (%s)", msg);
        return mg_dvm_throw("java/lang/NoClassDefFoundError", "%s (to throw it: %s)", cls, msg);
    }
    mg_dvm_self()->pending = NULL;
    c = mg_dvm_find_class(cls);
    if (!c) return false;                                        /* what stopped it is pending instead */
    return mg_dvm_throw_class(c, fmt ? msg : NULL);
}

/*
 * An exception of this class, with this message (NULL: none), made as bytecode makes one. JNI's ThrowNew names its class by
 * the class itself, which may be a service's own (megler.ServiceClassLoader): by its name the app's scope has no such class.
 */
bool mg_dvm_throw_class(mg_dvm_class *c, const char *msg)
{
    mg_dvm_thread *t = mg_dvm_self();
    mg_dvm_method *ctor;
    mg_jobj *e;
    mg_jvalue arg, ignored;
    t->pending = NULL;
    if (!mg_dvm_ensure_init(c)) return false;                    /* what stopped it is pending instead */
    e = mg_dvm_alloc_object(c);
    if (!e) return false;
    arg.j = 0;
    ctor = mg_dvm_find_method(c, "<init>", "(Ljava/lang/String;)V", false);
    /*
     * Whatever happens from here on, something is pending when this returns: what stopped the constructor if it threw, and
     * otherwise the exception, even one whose constructor could not be run at all (the stack was full).
     */
    if (ctor) {
        arg.l = msg ? mg_dvm_new_string(msg) : NULL;
        if (!mg_dvm_invoke(ctor, e, &arg, &ignored) && t->pending) return false;
    } else {
        ctor = mg_dvm_find_method(c, "<init>", "()V", false);
        if (ctor && !mg_dvm_invoke(ctor, e, NULL, &ignored) && t->pending) return false;
        if (msg && g_dvm.f_message && mg_dvm_is_instance(e, g_dvm.c_throwable)) mg_dvm_slots(e)[g_dvm.f_message->slot].l = mg_dvm_new_string(msg);
    }
    t->pending = e;
    return false;
}

void mg_dvm_objects_start(void)
{
    mg_jvalue arg, ignored;
    mg_dvm_class *c = mg_dvm_class_exists("java/lang/OutOfMemoryError") ? mg_dvm_find_class("java/lang/OutOfMemoryError") : NULL;
    mg_dvm_method *ctor = c ? mg_dvm_find_method(c, "<init>", "(Ljava/lang/String;)V", false) : NULL;
    mg_jobj *e = c && mg_dvm_ensure_init(c) ? mg_dvm_alloc_object(c) : NULL;
    arg.j = 0;
    if (e && ctor) {
        arg.l = mg_dvm_new_string("the heap is exhausted");
        if (mg_dvm_invoke(ctor, e, &arg, &ignored)) g_out_of_memory = e;
    }
    mg_dvm_clear_pending();
}

static const char *message_of(mg_jobj *e)
{
    mg_jobj *m;
    if (!g_dvm.f_message || !mg_dvm_is_instance(e, g_dvm.c_throwable)) return NULL;
    m = mg_dvm_slots(e)[g_dvm.f_message->slot].l;
    return mg_dvm_string_utf8(m);
}

static size_t append(char *buf, size_t n, size_t k, const char *fmt, ...) MG_PRINTF(4, 5);
static size_t append(char *buf, size_t n, size_t k, const char *fmt, ...)
{
    va_list ap;
    int w;
    if (k + 1 >= n) return k;
    va_start(ap, fmt);
    w = vsnprintf(buf + k, n - k, fmt, ap);
    va_end(ap);
    if (w < 0) return k;
    return k + (size_t)w < n ? k + (size_t)w : n - 1;
}

static size_t append_dotted(char *buf, size_t n, size_t k, const char *name)
{
    size_t start = k;
    k = append(buf, n, k, "%s", name);
    for (; start < k; start++)
        if (buf[start] == '/') buf[start] = '.';
    return k;
}

/*
 * What getCause() would say: Throwable's cause, or where that is null the field of its own that one of the few keeps its
 * cause in -- InvocationTargetException's target (an exception out of a constructor or method called by reflection) and
 * ExceptionInInitializerError's exception (a static initializer's). Read without running Java or loading a class: it is
 * said while an exception is pending. (XDurak's stack stopped at the InvocationTargetException, before the Xposed
 * class's initialiser that had thrown.)
 */
static mg_jobj *cause_of(mg_jobj *e)
{
    static const char *const kept[][2] = { { "java/lang/reflect/InvocationTargetException", "target" },
                                           { "java/lang/ExceptionInInitializerError", "exception" } };
    mg_jobj *c = g_dvm.f_cause ? mg_dvm_slots(e)[g_dvm.f_cause->slot].l : NULL;
    mg_dvm_class *k;
    size_t i;
    if (c) return c == e ? NULL : c;
    for (k = mg_dvm_class_of(e); k; k = k->super)
        for (i = 0; i < MG_COUNT(kept); i++)
            if (!strcmp(k->name, kept[i][0])) {
                mg_dvm_field *f = mg_dvm_find_field(k, kept[i][1], false);
                return f ? mg_dvm_slots(e)[f->slot].l : NULL;
            }
    return NULL;
}

const char *mg_dvm_describe_pending(char *buf, size_t n)
{
    MG_ART_ROUTE(mg_artvm_describe_pending(buf, n));
    mg_jobj *e = mg_dvm_self()->pending;
    const char *msg;
    size_t k = 0;
    int depth;
    if (!e || !n) return NULL;
    buf[0] = 0;
    k = append_dotted(buf, n, k, mg_dvm_class_of(e)->name);
    msg = message_of(e);
    if (msg) k = append(buf, n, k, ": %s", msg);
    for (depth = 0; depth < 4 && mg_dvm_is_instance(e, g_dvm.c_throwable); depth++) {
        mg_jobj *cause = cause_of(e);
        if (!cause || cause == e || !mg_dvm_is_instance(cause, g_dvm.c_throwable)) break;
        k = append(buf, n, k, " | caused by ");
        k = append_dotted(buf, n, k, mg_dvm_class_of(cause)->name);
        msg = message_of(cause);
        if (msg) k = append(buf, n, k, ": %s", msg);
        e = cause;
    }
    return buf;
}

mg_jobj *mg_dvm_capture_stack(void)
{
    mg_dvm_thread *t = mg_dvm_self();
    mg_dvm_frame *f = t->top, *k;
    mg_dvm_class *longs;
    mg_jobj *a;
    i64 *out;
    i32 n = 0, i = 0;
    /* Not the frames that are the exception being made: its constructors and fillInStackTrace itself. */
    while (f && g_dvm.c_throwable && mg_dvm_assignable(f->m->cls, g_dvm.c_throwable)
           && (f->m->name[0] == '<' || !strcmp(f->m->name, "fillInStackTrace") || !strcmp(f->m->name, "nativeFillInStackTrace")))
        f = f->prev;
    for (k = f; k; k = k->prev) n++;
    if (n > 1024) n = 1024;
    longs = mg_dvm_find_class("[J");
    a = longs ? mg_dvm_alloc_array(longs, n * 2) : NULL;
    if (!a) return NULL;
    out = (i64 *)a->u.arr.data;
    for (k = f; k && i < n; k = k->prev, i++) {
        out[2 * i] = (i64)(mg_addr)k->m;
        out[2 * i + 1] = k->m->insns ? (i64)k->pc : -1;
    }
    return a;
}

/* A throwable's frames (its backtrace: method and pc in pairs), and how many; NULL for none. */
static const i64 *backtrace_of(mg_jobj *e, i32 *frames)
{
    mg_jobj *trace;
    *frames = 0;
    if (!e || !g_dvm.f_backtrace || !mg_dvm_is_instance(e, g_dvm.c_throwable)) return NULL;
    trace = mg_dvm_slots(e)[g_dvm.f_backtrace->slot].l;
    if (!trace || trace->kind != MG_J_PRIM_ARRAY || trace->u.arr.etype != 'J') return NULL;
    *frames = (i32)(trace->u.arr.len / 2);
    return (const i64 *)trace->u.arr.data;
}

static size_t append_frames(char *buf, size_t n, size_t k, const i64 *v, i32 frames)
{
    i32 i;
    for (i = 0; i < frames; i++) {
        const mg_dvm_method *m = (const mg_dvm_method *)(mg_addr)v[2 * i];
        const char *source = mg_dvm_dex_source(m->cls);
        int line = v[2 * i + 1] >= 0 ? mg_dvm_dex_line(m, (u32)v[2 * i + 1]) : -1;
        k = append(buf, n, k, "  at ");
        k = append_dotted(buf, n, k, m->cls->name);
        if (m->flags & DVM_ACC_NATIVE) k = append(buf, n, k, ".%s(native)\n", m->name);
        else if (line >= 0) k = append(buf, n, k, ".%s(%s:%d)\n", m->name, source ? source : "?", line);
        else k = append(buf, n, k, ".%s(pc %d)\n", m->name, (int)v[2 * i + 1]);
    }
    return k;
}

int mg_dvm_pending_stack(char *buf, size_t n)
{
    MG_ART_ROUTE((int)strlen(mg_artvm_describe_pending(buf, n)));
    const i64 *v;
    i32 frames;
    if (n) buf[0] = 0;
    if (!n || !(v = backtrace_of(mg_dvm_self()->pending, &frames))) return 0;
    append_frames(buf, n, 0, v, frames);
    return (int)frames;
}

size_t mg_dvm_pending_stacks(char *buf, size_t n)
{
    MG_ART_ROUTE(strlen(mg_artvm_describe_pending(buf, n)));
    mg_jobj *e = mg_dvm_self()->pending;
    const i64 *v;
    i32 frames, depth;
    size_t k = 0;
    if (n) buf[0] = 0;
    if (!n || !(v = backtrace_of(e, &frames))) return 0;
    k = append_frames(buf, n, k, v, frames);
    for (depth = 0; depth < 4; depth++) {
        mg_jobj *cause = cause_of(e);
        const i64 *outer = v;
        i32 outer_frames = frames, common = 0;
        const char *msg;
        if (!cause || cause == e || !mg_dvm_is_instance(cause, g_dvm.c_throwable)) break;
        k = append(buf, n, k, "Caused by: ");
        k = append_dotted(buf, n, k, mg_dvm_class_of(cause)->name);
        msg = message_of(cause);
        if (msg) k = append(buf, n, k, ": %s", msg);
        k = append(buf, n, k, "\n");
        e = cause;
        v = backtrace_of(cause, &frames);
        if (!v) continue;
        /* The frames at its bottom that the one it caused has too are said as Java says them: "... 12 more". */
        while (common < frames && common < outer_frames && v[2 * (frames - 1 - common)] == outer[2 * (outer_frames - 1 - common)] &&
               v[2 * (frames - 1 - common) + 1] == outer[2 * (outer_frames - 1 - common) + 1])
            common++;
        k = append_frames(buf, n, k, v, frames - common);
        if (common) k = append(buf, n, k, "  ... %d more\n", (int)common);
    }
    return k;
}
