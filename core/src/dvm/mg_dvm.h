/*
 * A Dalvik runtime: an interpreter for DEX bytecode, so that apps whose code is
 * Java or Kotlin can run. See docs/JAVA.md for the design and for what is and
 * is not here yet.
 *
 * Android's own runtime cannot be loaded as the app's native libraries are: it
 * wants the kernel's system calls, signals and memory layout. This one is
 * portable C over the host layer (core/src/host), like the rest of the core,
 * and runs the same on the phone (32-bit ARM), under qemu-arm, and on a PC.
 *
 * Its objects are the JNI layer's: every object here begins with an mg_jobj
 * (jni/mg_jni.h), so a pointer to one is a jobject as native code knows it,
 * and a native method written for the interpreter has the shape of a
 * driver's (mg_jhle, mg_jcall). Once the runtime is started the two are one
 * Java world: jni/mg_jni.c sends what native code asks about a class that a
 * DEX file defines here, makes its strings and arrays here, and a native
 * method of such a class that nothing registered below is looked for in the
 * app's libraries. A class no DEX file defines stays what it was, implemented
 * in C or not at all. Until it is started the runtime costs nothing.
 *
 * What makes up java.lang without libcore is in mg_dvm_boot.c: enough of
 * Object, Class, String, StringBuilder, Throwable, the exceptions the
 * interpreter raises, Enum and the boxes for bytecode to mean something. The
 * plan is libcore's own bytecode in its place (docs/JAVA.md).
 *
 * Nothing is collected yet: an object lives as long as the process.
 */
#ifndef MG_DVM_H
#define MG_DVM_H

#include "../mg_base.h"
#include "../jni/mg_jni.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ setup */

/*
 * Starts the runtime. `boot` lists .dex files that make up the boot class
 * path, searched in order before anything added later; with none, the built-in
 * java.lang of mg_dvm_boot.c is the boot class path. False when
 * java/lang/Object cannot be found in it. Call once. It starts the JNI layer
 * (mg_jni_init) if nothing has.
 */
bool mg_dvm_start(const char *const *boot, int nboot);
/*
 * Starts it on Android's own libcore: `root` is a folder laid out like
 * Android's /system, with the boot class path as DEX files in
 * `framework` (core-oj.dex, core-libart.dex and what else of conscrypt,
 * okhttp, bouncycastle and apache-xml is there), libcore's native libraries
 * in `lib`, ICU's data in `usr/icu` and the time zones in `usr/share/zoneinfo`.
 * java.lang is then libcore's, with what Android's runtime does for it done
 * in mg_dvm_art.c. The libraries are loaded where guest code can run
 * (mg_dvm_load_libcore_natives); without them libcore works as far as its
 * bytecode goes. False when the files are not there.
 */
bool mg_dvm_start_android(const char *root);
/*
 * What the JIT has done so far (mg_dvm_jit.c): methods compiled in this run, and those whose code it took from its caches
 * of earlier runs, the framework's and the app's (mg_dvm_jit_cache.c, docs/JIT.md "Kept between runs").
 */
void mg_dvm_jit_counts(u32 *compiled, u32 *from_framework, u32 *from_app);
/*
 * The framework's methods that are signatures alone (tools/list-stubs.py: "<class> <name> <descriptor>" a line, sorted),
 * read from `path` before the framework's classes are linked: each is marked as it is linked, and its first call is said
 * in the log ("api: ... is a stub here"), so that what an app needs of Android 14 that Megler does not do shows. False
 * when the file is not there (nothing is marked).
 */
bool mg_dvm_stubs_load(const char *path);
/*
 * Class loaders. There is one class path and no loading through a loader:
 * every class is found by name wherever it was added. But an app's classes
 * must say they come from the app's loader (Class.getClassLoader: resources
 * and services are found through it), and the system's that they come from
 * none. mg_dvm_app_follows marks the line: DEX files added after it are the
 * app's. mg_dvm_set_app_loader gives their classes the loader object, those
 * linked already and those linked later.
 */
void mg_dvm_app_follows(void);
void mg_dvm_set_app_loader(mg_jobj *loader);
/*
 * A string constant of the app's DEX files given to its code as another: `from_to` is "<old>=<new>", both of printable
 * ASCII, `why` what asks for it in the log ("the flag string-swap-...", a compatibility profile). A constant that is `old`
 * exactly, in a DEX file of the app's own (not the boot class path's or the framework's), is `new` from its first use on,
 * in Megler's runtime (mg_dvm_const_string) and in ART's class linker (artvm/mg_artvm.c, patch-art.py "swaphelpers"); the
 * APK and its DEX files are not touched. The first time each is given, the log says so. At most 4; false for one refused.
 * Before the app's code first runs (under ART, before ART starts).
 */
bool mg_dvm_string_swap_add(const char *from_to, const char *why);
/* The i-th swap so far (from 0): its old text, new text and why; false past the last. */
bool mg_dvm_string_swap_at(int i, const char **from, const char **to, const char **why);
/*
 * Says that a file whose classes are on the class path already is known to
 * the app under this (guest) path: when one of the app's class loaders opens
 * it (dalvik.system.DexFile), nothing is read again. A file the app opens
 * that was not named here is read then, and its classes join the path.
 */
void mg_dvm_dex_source_added(const char *guest_path);
/*
 * Says that a feature split of an app with android:isolatedSplits is known to the app under this (guest) path and is the
 * file at host_path: it is not on the app's class path, and a class loader that opens it (the split's, which the framework
 * makes over it with the loader of the split it uses or the base's as its parent) gets a class scope of its own, its parent's
 * classes first (mg_dvm_art.c, DexFile).
 */
void mg_dvm_isolated_split(const char *guest_path, const char *host_path);

/* Whether libcore's own native libraries are loaded (mg_dvm_start_android loads them where they are and can run). */
bool mg_dvm_libcore_natives(void);
/*
 * Loads one of the app's libraries of native methods by its file name
 * ("libfoo.so"; a path's last part is what is looked for in the APK) through
 * the layer's linker and runs its JNI_OnLoad: what System.loadLibrary comes
 * to for a class of the app's. False, the reason in the log, when it could
 * not be loaded, or on a host that cannot run it.
 */
bool mg_dvm_load_library(const char *name_or_path);
/*
 * The same, with no runtime needed, and the reason it could not be loaded, in ART's words, in `why` (as
 * Runtime.nativeLoad answers it, for the UnsatisfiedLinkError): what System.load and System.loadLibrary come to in the
 * Unity driver's JNI (jni/mg_jni_android.c), whose Java is the layer's own. A library whose JNI_OnLoad has run for one of
 * these is not given it again.
 */
bool mg_dvm_load_app_library(const char *name_or_path, char *why, size_t why_size);
bool mg_dvm_running(void);

/*
 * Adds a DEX file's classes after those already there: where a class is
 * defined twice, the first definition wins, as on Android's class path. The
 * bytes are used where they are, for good, and must be aligned to four bytes
 * (anything from malloc is). False when it is not a DEX file this runtime can
 * read; the log says why.
 */
bool mg_dvm_add_dex(const void *data, size_t size, const char *label);
/* The same for a .dex file read whole. */
bool mg_dvm_add_dex_file(const char *path);
/* The same for a shared library's .dex file the app has on its class path (android.test.base), which the class scopes of the
   app's other processes then have too (mg_dvm_add_app_libraries_scope). */
bool mg_dvm_add_app_library_file(const char *path);
/* While on, a DEX file added gives its interfaces the place of earlier ones of their names that declare no method (Megler's
   generated stand-ins), and its classes that are not abstract the place of earlier abstract ones with no instance field,
   where those are not linked yet: for an app of the platform's own, whose Android 9 framework's interfaces and hidden
   classes Megler's framework has empty (mg_dvm_class.c). */
void mg_dvm_fill_empty_interfaces(bool on);
/* Every classesN.dex of an APK or a jar (mg_dvm_apk.c; needs zip/mg_zip.c). Returns how many were added. */
int mg_dvm_add_apk(const char *path);

/*
 * Native methods implemented in C, by class, name and signature: a table
 * ended by an entry with cls == NULL, as mg_jni_register takes. sig NULL
 * matches any signature. Later tables win over earlier ones. A method is bound
 * when its class is linked, or at its first call if nothing was registered
 * for it by then.
 *
 * The function receives its parameters in declaration order, one mg_jvalue
 * each (a long or a double is one), and writes its result to the member of
 * `ret` for its return type. It reports failure by throwing (mg_dvm_throw)
 * and returning. An object it returns needs no reference counting.
 */
void mg_dvm_register(const mg_jhle *table);

/* ---------------------------------------------------------------- calling */

/*
 * Calls a static method by name (class as "java/lang/String", signature as
 * "(I)V"), initialising its class first. `args` holds one value per
 * parameter; `ret` may be NULL. False when it threw: the exception is then
 * pending on the calling thread (mg_dvm_describe_pending, mg_dvm_clear_pending).
 */
bool mg_dvm_call_static(const char *cls, const char *name, const char *sig, const mg_jvalue *args, mg_jvalue *ret);
/* Calls a method on an object as invoke-virtual would: the object's own class decides which. */
bool mg_dvm_call_virtual(mg_jobj *self, const char *name, const char *sig, const mg_jvalue *args, mg_jvalue *ret);
/* A new object, made with the constructor of that signature ("(I)V"); NULL when it threw. */
mg_jobj *mg_dvm_new(const char *cls, const char *ctor_sig, const mg_jvalue *args);

/* ---------------------------------------------------------------- objects */

/* The java.lang.Class object of a class, loading it if need be; NULL, with NoClassDefFoundError pending, when nothing defines it. */
mg_jobj *mg_dvm_class_object(const char *cls);
/* The class of an object as a JNI name ("java/lang/String", "[I"); "null" for NULL. */
const char *mg_dvm_class_name(const mg_jobj *o);
bool mg_dvm_instance_of(mg_jobj *o, const char *cls);

mg_jobj *mg_dvm_new_string(const char *utf8);
mg_jobj *mg_dvm_new_string_utf16(const u16 *chars, i32 len);
/* The string's text: UTF-16 as it is kept, or UTF-8 made on first asking and kept with the string. NULL for NULL or not a string. */
const u16 *mg_dvm_string_utf16(mg_jobj *s, i32 *len);
const char *mg_dvm_string_utf8(mg_jobj *s);
/* An array of `len` zeros or nulls; `array_class` is "[I", "[Ljava/lang/String;", "[[D". Its elements are at u.arr.data / u.oarr.v. */
mg_jobj *mg_dvm_new_array(const char *array_class, i32 len);

/* A static field's value; false (nothing pending) when the class has no such field. The class is initialised first. */
bool mg_dvm_get_static(const char *cls, const char *name, mg_jvalue *out);
bool mg_dvm_set_static(const char *cls, const char *name, mg_jvalue v);
/* An instance field's value, looked for by name in the object's class and above. */
bool mg_dvm_get_field(mg_jobj *o, const char *name, mg_jvalue *out);
bool mg_dvm_set_field(mg_jobj *o, const char *name, mg_jvalue v);

/* ------------------------------------------------------------- exceptions */

/* Makes an exception of that class with the message and leaves it pending on the calling thread. Always returns false. */
bool mg_dvm_throw(const char *cls, const char *fmt, ...) MG_PRINTF(2, 3);
mg_jobj *mg_dvm_pending(void);
void mg_dvm_clear_pending(void);
/*
 * The pending exception as text, for a log: "java.lang.Foo: message", then
 * " | caused by ..." for each cause. NULL when nothing is pending.
 */
const char *mg_dvm_describe_pending(char *buf, size_t n);
/*
 * Where the pending exception was made: one line per frame, innermost first,
 * "  at some.Class.method(File.java:12)" (or "(pc 7)" where the DEX has no
 * line numbers, "(native)" for a native method). Returns the number of frames.
 */
int mg_dvm_pending_stack(char *buf, size_t n);
/*
 * The same, and then its causes' as Java's printStackTrace has them: "Caused by: some.Exception: its message" and that
 * one's frames, those at its bottom that the one it caused has too said as "  ... 12 more". Four causes at most. Returns
 * the length written.
 */
size_t mg_dvm_pending_stacks(char *buf, size_t n);

/* ----------------------------------------------------------- the collector */

/* A C variable that keeps an object across calls (a driver's): the collector keeps what it points to, whatever it is then. */
void mg_dvm_add_root(mg_jobj **slot);
typedef struct mg_dvm_gc_result {
    u64 objects, live_objects, live_bytes;   /* in the heap; reachable, and their bytes */
    u64 conservative, conservative_bytes;    /* reached first through a conservative root: a stack or a frame's register */
    u64 freed_objects, freed_bytes;
    u32 cleared, enqueued, to_finalize;      /* references cleared, of them enqueued; objects found to finalize */
    u32 threads_stopped;
    u32 threads_held;                  /* of them, held where they wait in wait(), not woken (mg_dvm_thread.parked) */
    u32 markers, sweepers;                   /* threads that marked at once, at the most; that swept */
    u64 stop_ns, mark_ns, sweep_ns;
    u64 locks_ns;                            /* before the stop, the wait for the runtime's locks (the app running) */
    u64 frozen_ns;                           /* of the time stopped, what Windows kept the app suspended (mg_dvm_gc_app_frozen) */
    u64 roots_ns, stacks_ns;                 /* of the mark: the exact roots, and the conservative scan of the stacks */
    u64 classes_ns, strings_ns, jni_ns;      /* of the exact roots: the classes', the interned strings', the JNI layer's */
    u32 classes, strings, jni_roots;         /* how many of each were read */
    bool roots_shared;                       /* the classes and strings read by all the marking threads: classes_ns their time with what they hold */
    u32 mark_peak, mark_room;                /* the most the mark stack held at once, and its entries (the collector's own, kept) */
    bool mark_overflowed;                    /* it ran out, and the heap was walked for marked objects to follow */
    u32 arenas_released;                     /* the heap's arenas left empty and given back to the host after the sweep */
    char makers[200];                        /* the threads that made the most since the last collection, and what: "\"GLThread 1\" 30.1 MB, ..." */
    char not_collected[120];                 /* why, when nothing was collected */
    char compacted[600];                     /* the line of the compaction that followed it, if one did ("" none) */
} mg_dvm_gc_result;
/* A collection that marks only: what is reachable, counted, nothing freed. False when not every thread could be stopped. */
bool mg_dvm_gc_census(mg_dvm_gc_result *out);
/* Whether the last census found the object reachable (for the tests). */
bool mg_dvm_gc_marked(const mg_jobj *o);
/* A collection: what is not reachable is freed, and a line in the log says what it took and found. `out` may be NULL. */
bool mg_dvm_gc(const char *reason, mg_dvm_gc_result *out);
/* Collections as allocation calls for them: off until the runtime's start has turned them on (mg_dvm_start*). */
void mg_dvm_gc_enable(bool on);
/* For the tests: freed memory filled with 0xDB and never used again, so that an object freed too early shows; and a smaller budget. */
void mg_dvm_gc_set_poison(bool on);
void mg_dvm_gc_set_min_budget(u64 bytes);
/* For the tests: what may be made before the next collection, as the last one left it. */
u64 mg_dvm_gc_budget(void);
/* What lived through the last collection as it traced it: the base of the budget (what one alongside the app found reachable). */
u64 mg_dvm_gc_live(void);
/*
 * For the tests: the process's free addresses in bytes, as a probe says them (NULL: as the host says them, on a 32-bit host
 * only), by which the budget is bounded and below which collections due to allocation stop the app while they mark.
 */
void mg_dvm_gc_set_address_probe(u64 (*free_bytes)(void));
/*
 * For the tests: a marker at the lowest priority, marking alongside the app, follows `pace` objects and then sleeps a
 * millisecond, as a phone's busy cores leave it (0: not so). A collection that falls behind takes its markers off it.
 */
void mg_dvm_gc_set_marker_pace(u32 pace);
/*
 * For the tests, the stops of a collection (mg_dvm_gc.c, "the stop's watch"): a call made by each helper thread woken for
 * a round before it joins it, and one made by the collecting thread with the threads stopped (`stop`: 0 a collection that
 * stops the app while it marks, 1 and 2 the stops of one alongside the app) -- where a test takes a lock that a stopped
 * thread holds; after how many looks of the watch that find nothing moved a stop is given up (0: as built, 20 looks,
 * 5 s); and how many stops have been given up so far.
 */
void mg_dvm_gc_set_helper_wakes(void (*fn)(void));
void mg_dvm_gc_set_in_stop(void (*fn)(int stop));
void mg_dvm_gc_set_stop_watch(u32 ticks);
u32 mg_dvm_gc_stops_given_up(void);
/*
 * Windows suspends the app (frozen: true) or resumes it (false), as the shell tells the core (mg_api.c): a stop's clock goes
 * on meanwhile, and the collector says that time apart and does not count it as its own.
 */
void mg_dvm_gc_app_frozen(bool frozen);
/* Native memory an object keeps alive (VMRuntime.registerNativeAllocation, a bitmap's pixels): it counts toward the next collection. */
void mg_dvm_gc_native(i64 bytes);
#ifdef MG_WP81
void mg_dvm_gc_pixels(u64 live);
#endif
/* Collections made so far and the time they took, for the frame meter. */
void mg_dvm_gc_totals(u64 *collections, u64 *pause_ns);
/* The collections that marked alongside the app so far (tests). */
u64 mg_dvm_gc_alongside_count(void);
/* Whether a collection is under way now (the world stopped, or the heap being swept): for the main thread's sampler. */
bool mg_dvm_gc_busy(void);
/*
 * Collections due to allocation marked alongside the app (mg_dvm_gc.c, "marking alongside the app"): on by itself where the
 * heap's pages are watched for writes; this turns it on or off (the tests, on a host that does not watch, where every
 * marked object is looked at again). And a wait for the one under way, if any, to end.
 */
void mg_dvm_gc_set_alongside(bool on);
void mg_dvm_gc_alongside_wait(void);
/*
 * What the stops of the collections alongside the app took, part by part, summed over every one since the start (the
 * collection's line in the log says them for each): for the tests' measurements, which take the difference of two reads.
 */
typedef struct mg_dvm_gc_stops {
    u32 collections;
    u64 first_ns, second_ns;                 /* the two stops (what Windows froze of them not counted) */
    u64 first_most_ns, second_most_ns;       /* the longest of each since the last call (not summed) */
    u64 first_roots_ns, second_roots_ns;     /* the classes' statics and the interned strings at the first, the classes' at the second */
    u64 stacks_ns;                           /* the stacks' scans at both */
    u64 written_ns, written_pages;           /* at the second: the marked objects on the pages written meanwhile, and the pages */
    u64 references_ns;                       /* at the second: the references decided about */
    u64 alongside_roots_ns;                  /* between them, the app running: the classes and strings read (and what they reach marked) */
    u64 precleaned_pages, preclean_ns;       /* the written pages looked at again before the second stop, the app running */
    u32 preclean_passes;
    u64 references_ahead;                    /* references decided about before the second stop, the app running */
} mg_dvm_gc_stops;
void mg_dvm_gc_stops_sum(mg_dvm_gc_stops *out);
/*
 * For the tests: whether the classes' statics and the interned strings are read alongside the app instead of at the first
 * stop, and whether the pages written while it marks are looked at again, and the references found decided about, before
 * the second stop (-1 as the flags gc-roots-at-stop and no-gc-preclean say, 0 not, 1 so).
 */
void mg_dvm_gc_set_stop_ways(int roots_alongside, int preclean);
/* How long the calling thread has waited so far for collections alongside the app to end (an allocation that made too much). */
u64 mg_dvm_gc_waited_self(void);
/* The calling thread is the app's main thread (megler.Native.mainStarted): it waits for a collection alongside the app later. */
void mg_dvm_gc_main_thread(void);
/* Where objects were made since the last call, sampled every 256 KB each thread makes: a line in the log, and the samples forgotten. */
void mg_dvm_made_say(void);
/*
 * The threads Java started since the last call (Thread.start): how many, how long from start() to their run(), and the
 * slowest's steps and what held it up -- a line in the log ("threads: ... started by Java"), nothing when none started.
 */
void mg_dvm_thread_starts_say(void);
/* Bytes of the objects in the heap now (live since the last collection, and what was made after it). */
u64 mg_dvm_live_bytes(void);
/* Returns once the objects found to finalize so far have been finalized (Runtime.runFinalization), or after ten seconds. */
void mg_dvm_gc_run_finalization(void);
/*
 * The compaction after a collection's sweep (mg_dvm_gc.c, "the compaction"): 0 never; 1 where it pays (arenas less than
 * half in use, four or more of them, at most every 10 s; more readily short of addresses); 2 after every collection, every
 * arena below 95% in use (the tests); 3 as 1 but only short of addresses (a 32-bit process with under 256 MB of them free:
 * the default). Until set, MEGLER_GC_COMPACT (0 to 3), else the flags compact-gc (1) and no-compact-gc (0), else the
 * default. And what the last one did.
 */
void mg_dvm_gc_set_compact(int mode);
int mg_dvm_gc_compact_mode(void);
typedef struct mg_dvm_gc_compaction {
    u32 count;                               /* compactions so far that moved anything */
    u64 objects, bytes;                      /* the last one's: moved */
    u32 arenas, blocks;                      /* arenas chosen to be emptied; blocks objects moved out of */
    u32 pinned_blocks, kept;                 /* blocks that stayed (something held an object of theirs), objects that stayed */
    u32 hashes;                              /* identity hashes kept for moved objects, in all */
    u32 arenas_before, arenas_after, released;
    u64 stop_ns, references_ns;              /* the world stopped; of it, the references rewritten */
} mg_dvm_gc_compaction;
void mg_dvm_gc_last_compaction(mg_dvm_gc_compaction *out);
/* How many compactions have moved anything, and the bytes they moved in all: for the memory line, read without a lock. */
void mg_dvm_gc_compacted(u32 *count, u64 *bytes);

/* ------------------------------------------------------------ diagnostics */

/*
 * For a frame meter, counted always: the instructions executed by every thread there has been, those that have ended
 * included; and the calling thread's
 * instructions executed, time spent waiting (Object.wait, Thread.sleep), time in native methods (the outermost of nested
 * ones, what they called back included) and how many it called, time allocating objects for bytecode's own instructions
 * (allocations inside native methods are in those) and how many objects it made in all, and time waiting to enter a
 * monitor another thread held, from bytecode. Native calls and allocations are timed now and then and counted at their
 * average (mg_dvm_interp.c, invoke_native; mg_dvm_object.c, alloc_raw). The instruction
 * counts move at each call of a native method and each return to C, so a thread in a long stretch of bytecode is a little
 * behind.
 */
u64 mg_dvm_executed_all(void);
/*
 * The runtime's threads: how many, how many native code attached, the bytes their frame stacks reserve, the bytes their
 * host (C) stacks reserve -- committed whole for Android code (mg_thread_whole_stack), so this is memory, not only
 * address -- and the most any one thread's host stack has been seen to use.
 */
void mg_dvm_thread_census(u32 *threads, u32 *attached, u64 *frame_bytes, u64 *c_reserved, u64 *c_peak);
/*
 * Each of the runtime's threads by its name (its java.lang.Thread's, quoted, or "thread <id>"), and whether native code
 * attached it: `fn` is called under the runtime's lock, and must take no lock of its own nor call the runtime.
 */
void mg_dvm_thread_names(void (*fn)(const char *name, bool attached, void *user), void *user);
/* The runtime's frame stacks: the bytes their segments reserve, the bytes of it committed, and the most any thread's frames take now. */
void mg_dvm_frame_census(u64 *reserved, u64 *committed, u64 *deepest);
typedef struct mg_dvm_costs {
    u64 executed, waited_ns, native_ns, natives, alloc_ns, allocs, blocked_ns;
} mg_dvm_costs;
void mg_dvm_thread_costs(mg_dvm_costs *out);
/*
 * For the processor's profile (run/mg_cpu.c): the calling thread, where it is one of the runtime's, is in the shell's drawing
 * from mg_dvm_drawing_begins to mg_dvm_drawing_ends (drivers/mg_java_gfx.c), which puts back what it did before.
 */
int mg_dvm_drawing_begins(void);
void mg_dvm_drawing_ends(int was);

/* 0: quiet. 1: classes linked and initialised, natives bound, exceptions thrown. 2: every call. 3: every instruction. */
void mg_dvm_set_trace(int level);
/*
 * A limit on the instructions one call from C may execute, for running code
 * that is not trusted to end: when it is used up, java.lang.InternalError is
 * thrown where execution stands, and nothing in the code can catch it. While
 * a limit is set, Object.wait() returns at once (Java lets any wait end
 * early), so that code which waits cannot outlast it either. 0: no limit.
 */
void mg_dvm_set_step_limit(u64 instructions);
/* Has every instruction counted (mg_dvm_stats.instructions) without limiting any: for measuring. It slows the interpreter by the counting. */
void mg_dvm_count_instructions(bool on);
/*
 * A profile, for finding where a slow step spends itself. While it is on,
 * every method counts the instructions executed in it, those executed under
 * it (from each call of it to its return), its calls, and the objects made
 * while it was the innermost method; a native method counts the time spent
 * in it. Turning it on clears the counts. The report gives the totals and
 * the first `top` methods by each of the four, a line at a time. It costs
 * what counting instructions costs, and the counts of two threads in one
 * method at the same moment can lose a few.
 */
void mg_dvm_profile(bool on);
void mg_dvm_profile_report(int top, void (*line)(const char *text, void *user), void *user);

typedef struct mg_dvm_stats {
    u32 dex_files, classes_defined;    /* what the DEX files hold */
    u32 classes_linked, classes_initialised;
    u64 objects, object_bytes;         /* allocated; nothing is freed yet */
    u64 instructions;                  /* executed, counted only while a step limit or tracing is on */
    u64 meta_bytes;                    /* what the runtime keeps of DEX files and linked classes (not the files themselves) */
    /* Of it: the classes themselves (and their interfaces' lists), their methods, their fields (and static values), their
       vtables, the DEX files' own tables (each index's cache), and names (interned, and the lazily viewed files' pools). */
    u64 meta_classes, meta_methods, meta_fields, meta_vtables, meta_dex, meta_names;
    u64 meta_pools;                    /* the class names of DEX files registered and not viewed yet, copied */
    u64 meta_dex_caches;               /* of meta_dex, the caches of what each index resolved to (their tables and pages) */
    u32 meta_chunks, meta_chunks_fitted; /* the runtime's own chunks of 1 MB its tables are laid in (mg_dvm_dex.c), and those in the smaller free stretches */
    u32 strings_interned;
} mg_dvm_stats;
void mg_dvm_get_stats(mg_dvm_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* MG_DVM_H */
