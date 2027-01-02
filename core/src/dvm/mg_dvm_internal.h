/* The Dalvik runtime's own structures, shared between its files. */
#ifndef MG_DVM_INTERNAL_H
#define MG_DVM_INTERNAL_H

#include "../host/mg_host.h"
#include "mg_dvm.h"

#include <setjmp.h>

typedef struct mg_dvm_dex mg_dvm_dex;
typedef struct mg_dvm_class mg_dvm_class;
typedef struct mg_dvm_method mg_dvm_method;
typedef struct mg_dvm_field mg_dvm_field;
typedef struct mg_dvm_thread mg_dvm_thread;
typedef struct mg_dvm_frame mg_dvm_frame;

enum {
    DVM_ACC_PUBLIC = 0x1, DVM_ACC_PRIVATE = 0x2, DVM_ACC_PROTECTED = 0x4, DVM_ACC_STATIC = 0x8, DVM_ACC_FINAL = 0x10,
    DVM_ACC_SYNCHRONIZED = 0x20, DVM_ACC_NATIVE = 0x100, DVM_ACC_INTERFACE = 0x200, DVM_ACC_ABSTRACT = 0x400,
    DVM_ACC_CONSTRUCTOR = 0x10000,
};

/*
 * A register is one machine word.
 *
 * Dalvik's registers are 32 bits wide, and a long or a double takes two of
 * them: that is how the bytecode numbers them (v4 and v5 hold one long, the
 * next free register is v6). A reference here is a pointer, not ART's 32-bit
 * compressed one, so a register has to be as wide as a pointer: 32 bits on the
 * phone, 64 on a PC. What a register holds:
 *
 *   - an int, a float's bits, a boolean, byte, char or short: the low 32 bits,
 *     the rest zero. (Zero, so that if-eq and if-eqz compare whole registers
 *     whether the bytecode means ints or references.)
 *   - a reference: the pointer, NULL for null.
 *   - a long or a double: its low 32 bits in the first register of the pair
 *     and its high 32 bits in the second, on both hosts. On the phone that is
 *     Dalvik's own layout. On a 64-bit host each half sits in a word twice its
 *     size, which wastes room and buys this: the PC's tests take the same
 *     path through every wide instruction as the phone does.
 *
 * Between a call from C and the interpreter, and to native methods, values
 * travel as mg_jvalue, one per parameter.
 */
typedef uintptr_t mg_dvm_reg;

static inline i64 mg_dvm_get_wide(const mg_dvm_reg *r, u32 n) { return (i64)((u64)(u32)r[n] | (u64)(u32)r[n + 1] << 32); }
static inline void mg_dvm_put_wide(mg_dvm_reg *r, u32 n, i64 v)
{
    r[n] = (u32)(u64)v;
    r[n + 1] = (u32)((u64)v >> 32);
}

/*
 * An object: what the JNI layer and native code know as an mg_jobj, then what
 * the interpreter adds, then the contents in the same allocation -- instance
 * fields as mg_jvalue slots (the superclass's first), or an array's elements,
 * or a string's UTF-16. The mg_jobj's pointers (u.arr.data, u.oarr.v,
 * u.str.u16) point at those contents, so everything that reads an mg_jobj
 * finds what it always found. `j.permanent` is set: the JNI layer's reference
 * counts must not free what the interpreter may still reach.
 *
 * A Class object is an object of java.lang.Class whose `j.native` is the
 * mg_dvm_class it stands for.
 */
typedef struct mg_dvm_obj {
    mg_jobj j;
    mg_dvm_class *cls;                 /* never NULL; java.lang.Class for a Class object */
    void *volatile monitor;            /* made at the first monitor-enter */
    u32 size;                          /* of the whole allocation: what a collector will free */
} mg_dvm_obj;

#define MG_DVM_OBJ(o) ((mg_dvm_obj *)(o))
#define MG_DVM_HEADER MG_ALIGN_UP(sizeof(mg_dvm_obj), (size_t)8)

/*
 * The collector's flags of an object (mg_jobj.gc). The compaction (mg_dvm_gc.c, "the compaction") moves objects of sparse
 * arenas; these say what it must know of one.
 *  - HASHED: its identity hash was asked for while it was where it is: the hash is that address's.
 *  - HASH_KEPT: it was moved after that: its hash is kept in the collector's table (mg_dvm_gc_kept_hash).
 *  - FIXED: it never moves -- its address was handed out as a number (VMRuntime.addressOf, newNonMovableArray), its
 *    elements to a GL pointer, it is interned (the JIT puts a string constant's address in its code).
 */
#define MG_JOBJ_HASHED 0x01u
#define MG_JOBJ_HASH_KEPT 0x02u
#define MG_JOBJ_FIXED 0x04u
/* A flag set on a runtime object, by any thread at any time (an interlocked OR on the word the flags share). */
void mg_dvm_obj_flag(mg_jobj *o, u32 flag);
/* The object never moves from now on (MG_JOBJ_FIXED). */
static inline void mg_dvm_obj_fix(mg_jobj *o)
{
    if (o && o->dvm && !(o->gc & MG_JOBJ_FIXED)) mg_dvm_obj_flag(o, MG_JOBJ_FIXED);
}
static inline mg_jvalue *mg_dvm_slots(mg_jobj *o) { return (mg_jvalue *)(void *)((u8 *)o + MG_DVM_HEADER); }
static inline mg_dvm_class *mg_dvm_class_of(const mg_jobj *o) { return ((const mg_dvm_obj *)o)->cls; }

struct mg_dvm_dex {
    int scope; /* 0: existing app/boot path; >0: isolated package loader. */
    mg_jobj *loader; /* Defining loader for a DEX added through DexFile.openDexFileNative. */
    const u8 *b;
    size_t size;
    u32 nstr, ntype, nproto, nfield, nmeth, ncls;
    u32 str_off, type_off, proto_off, field_off, meth_off, cls_off;
    /*
     * What each index resolved to, filled as code first uses it. A slot is written once with a value that never changes. In
     * pages of DVM_CACHE_PAGE slots, each made when the first of its slots is filled: a table holds the pages' addresses (NULL
     * for one not made), read through mg_dvm_cached_* and filled through mg_dvm_cache_put. They were whole tables of a slot for
     * each string, type, prototype, field and method the file names, a megabyte for each of Facebook's thirty big DEX files
     * and some 36 MB of its process (0.1.0.881), while the code that runs names a sixth of them: its baseline profile's
     * methods, measured on its APK, fill pages of 4.9 MB of the 14.7 its tables were.
     */
    void *volatile *volatile *tcache;  /* classes */
    void *volatile *volatile *mcache;  /* methods */
    void *volatile *volatile *fcache;  /* fields */
    void *volatile *volatile *scache;  /* constant strings, interned */
    void *volatile *volatile *pcache;  /* each prototype as a signature, interned */
    char name[96];
    bool boot;                         /* part of the boot class path */
    bool app;                          /* added after mg_dvm_app_follows: the app's own, whose classes say they come from its class loader */
    bool process_scope_known;          /* mg_dvm_dex_process_scope has its answer in process_scope */
    u8 process_scope;
    /*
     * A DEX file registered by its classes' names alone (mg_dvm_add_dex_lazy): `b` and the caches are NULL until the first
     * of its classes is linked (mg_dvm_dex_ready), when the file is viewed from `map_path` at `map_at` and its checksum
     * checked. `names` holds its classes' descriptors, which the table of definitions points at.
     */
    bool lazy, lazy_failed;
    char *map_path;
    u64 map_at;
    size_t map_size;
    u32 checksum;
    /*
     * A file viewed without its code (mg_dvm_dex_ready; docs/JAVA.md, "The code left out of a DEX file's view"): offsets
     * [hole_lo, hole_hi) of it, inside its section of code items, are not mapped -- the addresses there are free -- and each
     * method's code item is a copy (mg_dvm_dex_code), made from `code_file` as its class is linked, in blocks of the file's
     * own [code_at, code_end). Both 0: viewed whole.
     */
    u32 hole_lo, hole_hi;
    struct mg_file *code_file;
    u8 *code_at, *code_end;
    char *names;
    size_t names_size;
    u32 cdef_first, cdef_end;          /* the entries of the table of definitions it added, [first, end) */
    /*
     * A package the file keeps to itself ("android/icu/number/", core-libart's), or NULL: its classes in it are registered
     * under megler/libart/ names, and what the file names in that package resolves to them (mg_dvm_own_desc).
     */
    const char *own;
    /*
     * The JIT's caches (mg_dvm_jit_cache.c): the file's methods' code that an earlier run compiled, found by the file's
     * header (its SHA-1, checksum and size) the first time one of its methods is linked; NULL when none has any. `jit_known`
     * 1 once looked for.
     */
    const struct mg_dvm_jit_cached_dex *volatile jit_cached;
    volatile i32 jit_known;
    /*
     * ART's art::DexFile of it, made the first time an app's code reads a cookie that holds it (mg_dvm_artdex.c), and the
     * file viewed whole for it where the runtime's view leaves its code out; NULL until then.
     */
    void *art_dexfile;
    const u8 *art_whole;
};

/* A DEX file's caches (above): pages of DVM_CACHE_PAGE slots. */
#define DVM_CACHE_SHIFT 5
#define DVM_CACHE_PAGE ((u32)1 << DVM_CACHE_SHIFT)
/* The slot `idx` of a cache of `n` slots: NULL where it is not filled, or idx is not below n. */
static inline void *mg_dvm_cache_at(void *volatile *volatile *table, u32 n, u32 idx)
{
    void *volatile *page;
    if (idx >= n) return NULL;
    page = table[idx >> DVM_CACHE_SHIFT];
    return page ? page[idx & (DVM_CACHE_PAGE - 1)] : NULL;
}
static inline mg_dvm_class *mg_dvm_cached_type(const mg_dvm_dex *d, u32 idx) { return (mg_dvm_class *)mg_dvm_cache_at(d->tcache, d->ntype, idx); }
static inline mg_dvm_method *mg_dvm_cached_method(const mg_dvm_dex *d, u32 idx) { return (mg_dvm_method *)mg_dvm_cache_at(d->mcache, d->nmeth, idx); }
static inline mg_dvm_field *mg_dvm_cached_field(const mg_dvm_dex *d, u32 idx) { return (mg_dvm_field *)mg_dvm_cache_at(d->fcache, d->nfield, idx); }
static inline mg_jobj *mg_dvm_cached_string(const mg_dvm_dex *d, u32 idx) { return (mg_jobj *)mg_dvm_cache_at(d->scache, d->nstr, idx); }
static inline const char *mg_dvm_cached_proto(const mg_dvm_dex *d, u32 idx) { return (const char *)mg_dvm_cache_at(d->pcache, d->nproto, idx); }
/* (mg_dvm_dex.c) Slot `idx` of a cache filled with `v`, its page made where it was not. */
void mg_dvm_cache_put(void *volatile *volatile *table, u32 idx, const void *v);
/* The bytes of the DEX files' caches, their tables and pages, of the DEX files' tables (mg_dvm_stats.meta_dex). */
u64 mg_dvm_dex_cache_bytes(void);

/*
 * Fields libcore declares and the runtime owns: they are not in an object's
 * slots but in what the runtime keeps of every object anyway. Object's
 * shadow$_klass_ is the object's class and shadow$_monitor_ a word that holds
 * its identity hash (ART keeps the lock there; the monitors here are
 * elsewhere); String's count is its length with the flag that says its
 * characters are 16 bits wide. A field numbered so has no slot; reading it
 * gives what it stands for, writing it is nothing.
 */
#define DVM_SLOT_KLASS 0xFFFFFFF1u
#define DVM_SLOT_MONITOR 0xFFFFFFF2u
#define DVM_SLOT_COUNT 0xFFFFFFF3u
/* What Object.hashCode() finds in shadow$_monitor_: "this word holds a hash", and 28 bits of it. */
#define DVM_HASH_WORD(o) ((i32)(0x80000000u | (mg_dvm_identity_hash(o) & 0x0FFFFFFFu)))
/* String.count: twice the length, plus one because the characters are not packed into bytes; zero for the empty string, as libcore checks it. */
#define DVM_STRING_COUNT(len) ((len) ? (i32)(((u32)(len) << 1) | 1u) : 0)

struct mg_dvm_field {
    mg_dvm_class *cls;
    const char *name;                  /* interned: equal names are the same pointer */
    const char *type;                  /* descriptor, interned */
    u32 flags;
    u32 slot;                          /* instance: index into the object's slots; static: into the class's statics */
    u32 idx;                           /* field_idx in its dex */
};

/*
 * A method's counts for the profile (mg_dvm_profile): counted only while it is on, and not exactly when two threads run the
 * same method. Apart from the method, made the first time the profile counts it: they were 40 bytes of each of the 128 a
 * method took, for every method of every class linked (Yandex Maps and Google Play services link some 400,000).
 */
typedef struct mg_dvm_method_prof {
    u64 self;                          /* instructions executed in the method itself */
    u64 incl;                          /* and in everything called from it, summed over its calls (a method that calls itself counts twice) */
    u64 ns;                            /* a native method: the time spent in it, what it called back included */
    u64 bytes;                         /* bytes of objects made while it was the innermost method */
    u32 calls, objects;
} mg_dvm_method_prof;

struct mg_dvm_method {
    mg_dvm_class *cls;
    const char *name;                  /* interned */
    const char *sig;                   /* "(ILjava/lang/String;)V", interned */
    const char *shorty;                /* return kind first, then each parameter: V Z B S C I J F D L */
    u32 flags;
    u32 idx;                           /* method_idx in its dex */
    u16 regs, ins, outs, ntries;
    u32 ninsns;
    const u16 *insns;                  /* NULL: abstract or native; else 16 bytes into its code item (mg_dvm_code_item) */
    i32 vidx;                          /* vtable slot, or -1 */
    u16 nparams;
    /* One of the library's methods the interpreter does itself when it can (mg_dvm_interp.c, "intrinsics"): its number, or 0. */
    u8 intrinsic;
    /* 1: a framework method that is its signature alone (megler-stubs.txt, mg_dvm_stubs_load) whose first call is still to be said. */
    volatile u8 stub;
    /* A native method's binding and the meter of its calls (mg_dvm_native_of); NULL for one never bound, and for bytecode. */
    struct mg_dvm_native_info *volatile nat;
    mg_dvm_method_prof *volatile prof; /* the profile's counts of it, NULL until it counts it (mg_dvm_prof) */
    /*
     * The JIT (mg_dvm_jit.c, docs/JIT.md): jumps back taken and calls of it made in the interpreter, until it is compiled;
     * whether it was tried (1 compiled, 2 not to be, 3 compiled and its page not executable yet, 4 an earlier run's code for
     * it is in the JIT's caches, to be taken at its next call or jump back: mg_dvm_jit_cache.c); and its code, NULL until it
     * can run.
     */
    u16 jit_backs;
    volatile u8 jit_state;
    /*
     * 1: the app has hooked it (mg_dvm_hook.c, Xposed's XposedBridge): every call of it, however made, goes to the hook,
     * which runs the original body through a copy of the method if it will. Its own body is left as it is, for the frames
     * running it. (In the byte the struct had spare.)
     */
    volatile u8 hooked;
    struct mg_dvm_jit_code *volatile jit;
    /*
     * What the whole body is when it is one of the trivial shapes a call does in place (mg_dvm_interp.c, "trivial
     * methods"): 0 not looked at yet. One word, written once with all of it -- the shape, the instruction that does the
     * work, a constant -- so that another thread sees it whole; the field is written before it.
     */
    volatile u32 shape;
    mg_dvm_field *volatile shape_field;
};

/*
 * A method's code item, whose instructions are its insns: NULL for one without. (Not a field of its own: 4 bytes of each
 * of the some 420,000 methods of Facebook's process, 1.6 MB, 0.1.0.881.)
 */
static inline const u8 *mg_dvm_code_item(const mg_dvm_method *m) { return m->insns ? (const u8 *)(const void *)m->insns - 16 : NULL; }

/*
 * What only a native method needs, apart from the rest of its method so that every other method (most of them, some 450,000
 * in Yandex Maps' process, at 96 bytes each before) is 20 bytes smaller: made when it is first bound or registered.
 */
typedef struct mg_dvm_native_info {
    mg_jhle_fn native;                 /* its implementation in C, once bound */
    void *jni;                         /* or its function in a library of the app's: registered by it, or found by its JNI name */
    bool bound;                        /* which of the two it is to be has been settled */
    i8 critical;                       /* a library's function that takes its arguments alone (@CriticalNative): 1 yes, -1 no, 0 not looked at */
    /*
     * The meter's time of it (mg_dvm_thread_costs): its calls from bytecode, and what one of them takes on average, in the
     * host's ticks. A method whose calls are short is not timed every time (see invoke_native).
     */
    u32 meter_calls, meter_avg;
} mg_dvm_native_info;
/* mg_dvm_class.c: the method's native part, made the first time it is wanted (published with an interlocked exchange). */
mg_dvm_native_info *mg_dvm_native_of(mg_dvm_method *m);

/*
 * The shapes of a whole body that a call does in place (mg_dvm_interp.c, "trivial methods"; mg_dvm_jit.c, inline_call), and
 * the parts of a method's shape word: the shape, the instruction that does the work, a constant.
 */
enum { SHAPE_UNKNOWN, SHAPE_REGULAR, SHAPE_EMPTY, SHAPE_CONST, SHAPE_GETTER, SHAPE_SETTER, SHAPE_STATIC_GETTER, SHAPE_GUARDED_RETURN };
#define SHAPE_OF(w) ((w) & 0xFFu)
#define SHAPE_OP(w) (((w) >> 8) & 0xFFu)
#define SHAPE_VALUE(w) ((i32)(i16)((w) >> 16))

/* The library's methods the interpreter does itself (mg_dvm_interp.c, "intrinsics"), as m->intrinsic numbers them. */
enum {
    INTR_NONE, INTR_STRING_CHARAT, INTR_STRING_LENGTH, INTR_STRING_ISEMPTY, INTR_STRING_EQUALS, INTR_STRING_HASHCODE, INTR_ARRAYCOPY,
    INTR_MIN_I, INTR_MAX_I, INTR_ABS_I, INTR_MIN_J, INTR_MAX_J, INTR_ABS_J, INTR_SQRT, INTR_GETCLASS, INTR_CURRENT_THREAD,
    INTR_REFERENT, INTR_CLASS_ISINSTANCE, INTR_CLASS_ASSIGNABLE, INTR_OBJECT_HASHCODE, INTR_IDENTITY_HASHCODE,
    INTR_PEEK_BYTE, INTR_PEEK_SHORT, INTR_PEEK_INT, INTR_PEEK_LONG, INTR_PEEK_BYTES, INTR_POKE_BYTE, INTR_POKE_SHORT, INTR_POKE_INT,
    INTR_POKE_LONG, INTR_POKE_BYTES, INTR_RAW_BITS32, INTR_RAW_BITS64,
    INTR_INDEX_OF, INTR_INDEX_OF_FROM, INTR_STARTS_WITH, INTR_STARTS_WITH_AT, INTR_ENDS_WITH,
    INTR_FIND_STRING, INTR_FIND_STRING_FROM, INTR_ARRAY_EQUALS, INTR_ARRAY_FILL,
};
/* java.lang.ref.Reference's referent field's slot, for INTR_REFERENT (Reference.getReferent); ~0 when it has none. */
extern u32 g_dvm_referent_slot;

/* mg_dvm.c: a method's profile counts, made the first time they are wanted. */
mg_dvm_method_prof *mg_dvm_prof_make(mg_dvm_method *m);
static inline mg_dvm_method_prof *mg_dvm_prof(mg_dvm_method *m) { mg_dvm_method_prof *p = m->prof; return p ? p : mg_dvm_prof_make(m); }

enum { DVM_CS_FAILED = -1, DVM_CS_LINKED = 0, DVM_CS_INITIALIZING = 1, DVM_CS_INITIALIZED = 2 };

#define DVM_ICACHE 16

struct mg_dvm_class {
    int scope; /* Defining loader namespace; arrays inherit their component namespace. */
    const char *name;                  /* "java/lang/String", "[I", "int"; interned */
    u8 call_traced;                    /* the flags trace-calls-<prefix> and trace-calls-within-<prefix> (mg_dvm_interp.c): 0 not yet looked at; else 1, | 2 its calls said, | 4 those inside them */
    mg_dvm_dex *dex;                   /* NULL for array and primitive classes */
    u32 def;                           /* class_def index */
    u32 flags;
    mg_dvm_class *super;
    mg_dvm_class **ifaces;             /* as declared */
    int nifaces;
    mg_dvm_field *sfields, *ifields;
    int nsfields, nifields;
    /* Its static fields' values by slot: those of reference type first, nsrefs of them (what the collector reads). */
    mg_jvalue *statics;
    int nsrefs;
    u32 nslots;                        /* instance slots, the superclasses' included */
    mg_dvm_method *direct, *virt;      /* direct: static, private, constructors */
    int ndirect, nvirt;
    mg_dvm_method **vtab;              /* the superclass's, overridden and extended */
    int nvtab;
    /*
     * Where interface calls on objects of this class last went, by a hash of
     * the name and signature. One word an entry, so it is read and replaced
     * without a lock; whoever reads one checks its name and signature. The
     * DVM_ICACHE entries are made at the first such call (mg_dvm_icache_put),
     * NULL until then: they were 64 bytes of every class, most of which no
     * interface call reaches, some 3 MB of Facebook's 50,000 (0.1.0.881).
     */
    mg_dvm_method *volatile *volatile icache;
    volatile i32 state;
    u32 init_thread;
    mg_jobj *init_error;               /* DVM_CS_FAILED: what its initialisation threw the first time, the cause of every later NoClassDefFoundError */
    char elem;                         /* arrays: the element's kind, 'L' for objects and arrays */
    char prim;                         /* primitive classes: their letter */
    mg_dvm_class *component;           /* arrays: the element's class */
    mg_jobj *volatile mirror;          /* its java.lang.Class object, made when first asked for */
    mg_jclass *jc;                     /* the JNI layer's class of the same name */
    bool foreign;                      /* a class of the JNI layer's that no DEX file defines: a name under Object, with no members here */
    mg_dvm_class *next;                /* in its bucket of the table of linked classes */
    /* The instance slots that hold references, the superclasses' included: what the collector follows. Made at the first instance. */
    u32 *ref_slots;
    u32 nref_slots;
    volatile i32 ref_slots_ready;
    u8 gc_ref;                         /* a java.lang.ref class: 1 soft, 2 weak, 3 phantom (their referent is not followed); 0 none */
    bool finalizable;                  /* it overrides finalize() with a body: its objects are finalized before they are freed */
    /*
     * Its objects never move (the collector's compaction, mg_dvm_gc.c), and are made in the space of those that never do
     * (mg_dvm_heap_alloc_fixed): java.lang.Thread's, which C code hands about; reflection's members; class loaders.
     */
    bool gc_fixed;
    /*
     * The class of arrays of it, once asked for by Array.newInstance (Array_createObjectArray, mg_dvm_art.c): found by name
     * under the runtime's lock every time before, which a thread loading classes holds -- TikTok Lite's main thread waited
     * there 5 to 8 percent of its time (0.1.0.677).
     */
    mg_dvm_class *volatile array_of;
};

/* Where an interface call on objects of `c` went last, by its slot (mg_dvm_class.icache); NULL for none. And its slot filled. */
static inline mg_dvm_method *mg_dvm_icache_at(const mg_dvm_class *c, u32 slot)
{
    mg_dvm_method *volatile *ic = c->icache;
    return ic ? ic[slot] : NULL;
}
void mg_dvm_icache_put(mg_dvm_class *c, u32 slot, mg_dvm_method *m);

/*
 * A method being executed. Frames and their registers are carved from the
 * thread's own stack (mg_dvm_thread.stack), not from C's: a call from
 * bytecode to bytecode pushes one and stays in the same C function, so Java
 * recursion costs words of that stack and nothing of the host's.
 */
struct mg_dvm_frame {
    mg_dvm_frame *prev;
    mg_dvm_method *m;
    mg_dvm_reg *regs;                  /* m->regs of them; NULL for a native method */
    u32 pc;                            /* where it called out or threw: what a stack trace shows */
    u64 prof_start;                    /* the thread's count of instructions when the frame was made */
    bool entry;                        /* called from C: returning from it leaves the interpreter */
    mg_jobj *sync;                     /* the monitor a synchronized method holds */
};

/*
 * A frame stack is in segments, each reserved when the frames first need it: a thread's first is DVM_STACK_FIRST_WORDS,
 * each next one twice the one before, until together they hold the thread's whole (stack_max). A frame that does not fit in
 * the rest of a segment goes at the start of the next (stack_next); when the first frame of a segment returns, the thread is
 * back in the one below (stack_back), and the one it left is kept for the next time the frames come that deep. Each was
 * reserved whole: Yandex Maps' 202 threads held 76 MB of addresses in frame stacks of 384 KB, where most never used 64 KB,
 * with 15 MB of its 2 GB left in one piece (package 506).
 */
#define DVM_STACK_SEGS 12
/*
 * The words above a thread's top frame the collector reads too (mg_dvm_gc.c, scan_frames), for a frame being made. What
 * returned leaves its words there: a thread of native code's own, back in its code from its last call into Java, has them
 * cleared (mg_dvm_interp.c, invoke_here), or the objects of its last call would be kept for as long as it waits for its next.
 */
#define DVM_FRAME_MARGIN 64
/*
 * The host's stack, for Java called from native code (a native method calling back) deeper than a thread's own stack goes:
 * a stack of DVM_C_STACK_BYTES of its own, committed, with 64 KB below it never committed (so that running out of it is a
 * fault and not a write into whatever lies there), made when the call would have thrown StackOverflowError and let go when
 * it returns; at most DVM_C_STACKS on a thread at once (mg_dvm_interp.c, on_more_stack). Where the host has the stub that
 * moves a call to another stack (32-bit ARM, mg_stubs.S).
 */
#define DVM_C_STACKS 8
#define DVM_C_STACK_BYTES (512u * 1024u)
typedef struct mg_dvm_stack_seg {
    mg_dvm_reg *base;
    size_t words, committed;
    mg_dvm_reg *sp;                    /* a segment below the current one: where its frames end */
} mg_dvm_stack_seg;

/*
 * What a thread of the runtime's is doing, as it writes it itself (mg_dvm_thread.doing), for the processor's profile
 * (run/mg_cpu.c), which reads it without stopping the thread: bytecode interpreted (interpret) or compiled (mg_dvm_jit_run);
 * a call compiled code makes the general way (mg_dvm_jit_invoke); classes found, loaded, linked and initialised (the C of
 * it: a static initialiser's bytecode is bytecode); DEX files opened and viewed; an object made; a monitor another thread
 * holds waited for; a native method's call made (JNI) and the native method itself, the core's or a library's; the
 * collector; the JIT compiling; the shell's drawing (mg_java_gfx.c). NONE outside Java -- an attached thread in its own
 * native code. Each sets it and puts back what was, so nested work says the innermost. Class loading, DEX files, compiling
 * and the collector are rare enough to be timed exactly at each change (mg_dvm_doing_totals).
 */
enum {
    DVM_DOING_NONE, DVM_DOING_INTERP, DVM_DOING_COMPILED, DVM_DOING_CALL, DVM_DOING_CLASS, DVM_DOING_DEX, DVM_DOING_ALLOC,
    DVM_DOING_MONITOR, DVM_DOING_JNI, DVM_DOING_NATIVE, DVM_DOING_GC, DVM_DOING_JIT, DVM_DOING_GFX, DVM_DOING_COUNT
};
#define DVM_DOING_TIMED(s) ((s) == DVM_DOING_CLASS || (s) == DVM_DOING_DEX || (s) == DVM_DOING_GC || (s) == DVM_DOING_JIT)

/*
 * The kinds of JNI functions native code calls, for the main thread's census of its native methods (mg_java.c, hot_native):
 * mg_dvm_thread.jni_kind while one runs, and the calls of each counted (mg_jni.c, jni_in). Names in mg_dvm_jni_kind_name.
 */
enum {
    DVM_JNI_NONE, DVM_JNI_FIND_CLASS, DVM_JNI_IDS, DVM_JNI_CALL, DVM_JNI_NEW_OBJECT, DVM_JNI_FIELD, DVM_JNI_CLASS_OF, DVM_JNI_NEW_ARRAY,
    DVM_JNI_ARRAY, DVM_JNI_STRING, DVM_JNI_REF, DVM_JNI_EXCEPTION, DVM_JNI_MONITOR, DVM_JNI_OTHER, DVM_JNI_KINDS
};
const char *mg_dvm_jni_kind_name(int kind);

struct mg_dvm_thread {
    /*
     * The method the thread runs now, as it writes it itself at each call, return and native call: always a method, or
     * NULL outside Java. What the profile of the main thread samples (mg_java.c, "hot").
     */
    mg_dvm_method *volatile running;
    /* What it does now (DVM_DOING_*), and when it began the timed kind it is in, in the host's ticks. */
    volatile u8 doing;
    u64 doing_since;
    /* The method that made the thread's latest native call, written before `running` is: whose wait a wait is (the same). */
    mg_dvm_method *volatile running_from;
    mg_dvm_reg *stack, *stack_end;     /* the current segment of frames and registers; grows up */
    size_t stack_committed;            /* words of it backed by memory: reserved whole, committed as it grows (stack_grow) */
    size_t stack_words;                /* words of the current segment reserved */
    size_t stack_max;                  /* words the segments hold together at most: DVM_STACK_WORDS, DVM_STACK_ATTACHED_WORDS... */
    size_t stack_below;                /* words of the segments below the current one */
    size_t stack_peak;                 /* the most words its segments have held together */
    int nsegs;                         /* segments below the current one, in segs */
    mg_dvm_stack_seg segs[DVM_STACK_SEGS];
    mg_dvm_stack_seg spare;            /* the segment above the current one, kept when its frames returned; base NULL for none */
    mg_dvm_reg *sp;
    mg_dvm_frame *top;
    mg_jobj *pending;                  /* the exception being thrown */
    mg_jobj *traced;                   /* the last exception the flag trace-exceptions said (find_handler) */
    u32 id;
    int depth;                         /* frames */
    int call_within[8];                /* the depths of the frames of methods under trace-calls-within-<prefix> that run, the nearest last (mg_dvm_interp.c) */
    u32 ncall_within;
    int c_depth;                       /* calls from C into the interpreter, nested */
    mg_addr c_stack_low;               /* the host's stack must not be used below here; 0 when the host could not say */
    mg_addr c_stack_min;               /* the lowest the host's stack pointer has been (mg_dvm_invoke, invoke_native): its deepest use */
    bool overflowing;                  /* StackOverflowError is being made: its own calls may use the reserve */
    u64 steps_left;                    /* under a step limit: instructions this call from C may still execute; all ones once it is used up */
    mg_jvalue scratch;                 /* where a field with no slot of its own is read from and written to */
    mg_jobj *peer;                     /* its java.lang.Thread, with libcore: made when first asked for */
    volatile bool interrupted;         /* Thread.interrupt: Object.wait and Thread.sleep end for it and throw (mg_dvm_monitor_interrupt) */
    /*
     * While a library's JNI_OnLoad runs on this thread: the frame that was on
     * top when it was called, and whether the library is the app's. A
     * FindClass made there is made for the class loader the library is being
     * loaded for, as ART has it, and not for whoever called System.loadLibrary.
     */
    mg_dvm_frame *onload_frame;
    bool onload_running, onload_app;
    int onload_scope;
    int owner_scope;                   /* the class scope of the service whose code started this thread (Thread.start), else 0 */
    /* A HandlerThread from its run() to its first notify -- its looper's, which getLooper() waits for (mg_dvm_art.c, the census
       of thread starts): when run() began (0 once said), and what had held the thread up by then (mg_thread_held_up). */
    u64 looper_from, looper_waited, looper_stopped, looper_gc;
    u32 looper_stops;
    mg_dvm_thread *next;
    u64 prof_total;                    /* instructions this thread has executed while the profile was on */
    /*
     * Always counted (mg_dvm_thread_costs): instructions the interpreter has executed on this thread, as of its last call
     * of a native method or return to C, and the time it has spent waiting in Object.wait (and so in Thread.sleep).
     */
    volatile u64 executed;
    volatile u64 waited_ns;
    /*
     * And where the rest of its time goes (mg_dvm_thread_costs): native methods (the outermost of nested ones, what they
     * call back included), allocation made by bytecode, and waiting for a monitor another thread holds, from bytecode.
     * Times in the host's ticks (mg_time_ticks), which are read on every native call and allocation and are cheap to read;
     * mg_dvm_thread_costs gives them as nanoseconds.
     */
    int native_depth;
    volatile u64 native_ticks, natives, alloc_ticks, allocs, blocked_ticks;
    /*
     * The innermost native method's call on this thread while it runs (invoke_native): its receiver or class, and its
     * parameters as passed with the method's shorty -- the references it was handed, which JNI says are local whatever
     * else refers to the same objects (mg_jni.c, GetObjectRefType). NULL shorty outside of one.
     */
    mg_jobj *native_target;
    const mg_jvalue *native_params;
    const char *native_shorty;
    /*
     * The objects JNI last gave this thread a local reference to as an answer -- a call's result, a field or an element
     * read, a class found, NewLocalRef -- and that it has not deleted: slot (jni_local_at - 1) & 15 the newest. They too are
     * local whatever else refers to the objects (GetObjectRefType). A native method's go with it (invoke_native).
     */
    mg_jobj *jni_locals[16];
    u32 jni_local_at;
    /*
     * Every object JNI has handed this thread's native code -- an answer, a new object -- the last DVM_JNI_HELD of them, slot
     * (jni_held_at - 1) % DVM_JNI_HELD the newest: the collector's compaction does not move them (mg_dvm_gc.c), for native
     * code may keep a local reference in its own memory until its method returns -- on ART a local reference is a handle the
     * collector rewrites, here it is the address. A native method's go with it (invoke_native), DeleteLocalRef forgets the
     * newest of an object, and the array is made at the first (mg_jni.c, handed).
     */
    mg_jobj **jni_held;
    u32 jni_held_at;
    /* The monitor it waits to enter, published while it enters a contended one; read with this thread suspended and the VM
     * lock held (trace-monitors, and a report of the main thread standing in a wait). */
    mg_jobj *volatile waiting_monitor;
    volatile u64 monitor_wait_ns;
    /* The object whose wait() it is in (mg_dvm_monitor_wait), for a report of the main thread standing in one (mg_dvm_stuck_say). */
    mg_jobj *volatile waiting_on;
    volatile i32 wait_sync;            /* exchanged between setting and reading `waiting_on` and `interrupted`: see mg_dvm_monitor_wait */
    /*
     * 1 while a thread of native code's own waits in a wait of the app's (mg_gwait_as: its pthread conditions, mutexes,
     * semaphores, futexes) with nothing of Java's under way: no frame, no native method, no JNI function (mg_dvm_idle_native).
     * Its registers and C stack then hold only what its own code keeps, and that code can use no object but through its local
     * references (or global ones): a large primitive array a word of them points into is kept only when it is one of its
     * local references (mg_dvm_gc.c, loose_keeps), as ART's attached thread with no frame holds its local references and
     * nothing else. Rive's "Rive CmdServer" threads kept the int[] of their last ImageDecoder.decodeToBitmap in a callee-saved
     * register while they waited for the next command: Spotify's large objects grew to 251 MB of them (0.1.0.894).
     */
    volatile u8 idle_native;
    /*
     * Parked in a wait() (mg_dvm_monitor_wait, park_wait): 1 while it waits there, its frames and the C stack above
     * `park_sp` left as they are and its callee-saved registers in `park_regs` (setjmp's, never jumped to); 2 while a
     * collection's stop holds it so, instead of stopping it (mg_dvm_gc.c, stop_some); 0 otherwise. Leaving the wait, the
     * thread takes it from 1 to 0 itself, and waits while it is 2 (mg_dvm_park_gate). As ART does not wake a suspended
     * thread to stop it: Spotify's 215 threads, most of them idle in wait(), were each stopped by Windows (and had to get a
     * core for it) at both stops of every collection, 21 to 46 ms of each pause (0.1.0.886, HP Elite x3).
     */
    volatile i32 parked;
    mg_addr park_sp;
    jmp_buf park_regs;
    /*
     * Of its wait() or its wait to enter a monitor, as the thread writes them itself before it waits, for the main thread's
     * profile (mg_java.c, hot_main), which reads them without stopping it: the class of the object (classes stay), the Java
     * method that waits (the first frame that is not Object.wait's), the owner of the monitor when it began to wait to enter
     * it; and, as the wait() ends, the thread whose notify ended it (0: its time ran out, or it ended by itself).
     */
    mg_dvm_class *volatile waiting_cls;
    mg_dvm_method *volatile waiting_caller;
    volatile u32 waiting_holder;
    volatile u32 woken_by;
    /*
     * What it has made (mg_dvm_get_stats sums every thread's), and the bytes not yet counted toward the next collection:
     * counted by the thread alone, and handed to the collector a few kilobytes at a time (alloc_raw), so that an
     * allocation needs no atomic operation of its own.
     */
    u32 made_objects, gc_unsaid;
    u64 made_bytes;
    u64 made_at_gc;                    /* made_bytes at the last collection: what the thread made since, for its line */
    u32 made_sample;                   /* bytes made since its last sample of where objects are made (mg_dvm_made_say) */
    /* For the collector: the thread as the host knows it, to stop it; its C stack's limits, [stack_lo, stack_hi). */
    mg_thread *host;
    volatile mg_addr stack_lo, stack_hi;
    /*
     * The stacks it went on from, where Java called from native code ran out of the thread's own and went on in a stack of
     * its own (mg_dvm_invoke): for each below the current one, the part still in use, [outer_lo, outer_hi), for the
     * collector to scan too. stack_lo and stack_hi are then the current one's.
     */
    volatile mg_addr outer_lo[DVM_C_STACKS], outer_hi[DVM_C_STACKS];
    volatile int nouter;
    /*
     * A frame handed to the interpreter with an exception pending at its pc (mg_dvm_jit_fast: a callee with handlers whose
     * compiled code threw): the loop that takes it looks at its handlers first, as it does where code it entered threw.
     */
    mg_dvm_frame *throw_at;
    /*
     * Where a native method's time goes, for the main thread's census (mg_java.c, hot_native), which reads them without
     * stopping the thread: the kind of JNI function its native code is in now (DVM_JNI_*, 0 none: mg_jni.c, jni_in; a native
     * method called from inside one has its own, invoke_native), whether it is in the app's malloc, calloc, realloc or free
     * (bionic/mg_libc_mem.c), and the calls of each made so far, counted by the thread alone as it makes them.
     */
    volatile u8 jni_kind;
    volatile u8 in_malloc;
    volatile u32 jni_calls[DVM_JNI_KINDS];
    volatile u32 mallocs, frees;
    /* Its sched_yield calls (bionic's mg_g_sched_yield): a spin that yields between its looks is its own code to the census. */
    volatile u32 yields;
};

/* mg_dvm_object.c: a change of what the thread does that begins or ends a timed kind (DVM_DOING_TIMED): the clock read once. */
void mg_dvm_doing_switch(mg_dvm_thread *t, u8 was, u8 now);
/* The thread does `now` from here (DVM_DOING_*); what it did before, for it to put back when it is done. */
static inline u8 mg_dvm_doing(mg_dvm_thread *t, u8 now)
{
    u8 was = t->doing;
    if (was != now && (DVM_DOING_TIMED(was) || DVM_DOING_TIMED(now))) mg_dvm_doing_switch(t, was, now);
    t->doing = now;
    return was;
}
/* The time every thread has spent in each timed kind so far, ns (the others 0). */
void mg_dvm_doing_totals(u64 ns[DVM_DOING_COUNT]);

/*
 * How much of a thread's stack only the making of a StackOverflowError may use, in registers; and, while the stack is not
 * committed whole, how far below its committed end frames stop, so that nothing ever reaches past what is committed.
 */
#define DVM_STACK_RESERVE 2048
#define DVM_STACK_WORDS (192u * 1024u)
/*
 * A thread's first segment of it (64 KB), reserved and committed when the thread starts; a segment commits more as frames
 * need it, doubling. The stack was committed whole (768 KB) for every thread: Facebook's 170 threads held 130 MB of it,
 * nearly all never touched, and Windows counts it all against the app's limit.
 */
#define DVM_STACK_FIRST_WORDS (16u * 1024u)
/*
 * What is reserved for a thread the app's native code made and attached (AttachCurrentThread): 128 KB. Such a thread calls
 * into Java to be told something, or to tell, and comes back; the threads Java starts get the whole. Yandex Maps had 199
 * threads when its 2 GB of addresses ran out, 150 MB of them frame stacks reserved whole (package 489).
 */
#define DVM_STACK_ATTACHED_WORDS (32u * 1024u)
/*
 * And for a thread Java starts (Thread.start), unless it asked for a stack larger than 1 MB: 384 KB, some four thousand
 * frames, as many as ART's interpreter fits in an Android thread's 1 MB. The main thread keeps the whole. Yandex Maps had
 * 229 such threads, with Google Play services' in the same process, when its addresses ran out (package 493).
 */
#define DVM_STACK_JAVA_WORDS (96u * 1024u)
/* What a thread keeps of the objects JNI handed its native code (mg_dvm_thread.jni_held): twice what ART lets a frame hold. */
#define DVM_JNI_HELD 1024u
/* Calls from C into the interpreter that may be nested (a native method calling back, a static initialiser): each is real C recursion. */
#define DVM_MAX_C_DEPTH 200

/*
 * The JNI layer's half of the join (jni/mg_jni.c, mg_jni_dvm_join). `find` and
 * `call` are mg_jni_native and mg_jni_call_native: a native method nothing was
 * registered for here is looked for with one and called with the other, with
 * the object (or, for a static method, the class) as its second argument.
 * `class_for` gives the JNI layer's class for one linked here, and tells it
 * which class of the runtime's that is.
 */
typedef struct mg_dvm_jni {
    /* `app_class`: the method is of a class of the app's, and the app's libraries are looked in first; otherwise the runtime's are. */
    void *(*find)(const char *cls, const char *name, const char *sig, bool app_class);
    /* The names a library could have exported the method under, as ART lists them when none did: "Java_a_B_c and Java_a_B_c__I". */
    void (*tried)(const char *cls, const char *name, const char *sig, char *out, size_t n);
    mg_jvalue (*call)(void *fn, mg_jobj *self_or_class, const char *sig, const mg_jvalue *args);
    /* The same under a guard: *faulted when the native code faulted beyond repair, and the call was ended instead of the app. */
    mg_jvalue (*call_guarded)(void *fn, mg_jobj *self_or_class, const char *sig, const mg_jvalue *args, bool *faulted);
    /* The same for a method that is given its arguments alone, no JNIEnv and no class (@CriticalNative). */
    mg_jvalue (*call_bare)(void *fn, const char *sig, const mg_jvalue *args);
    mg_jclass *(*class_for)(const char *name, const char *super, mg_dvm_class *c);
} mg_dvm_jni;
void mg_jni_dvm_join(mg_dvm_jni *out);
/* Whether the thread's last guarded call (call_guarded) was ended by exit, _exit or exit_group, and its status (jni/mg_jni.c). */
bool mg_jni_guard_exited(int *status);
/* jni/mg_jni.c, for the collector: its lock of the references' table, and the JNI layer's objects that are roots. */
void mg_jni_gc_lock(bool take);
void mg_jni_gc_roots(void (*fn)(mg_jobj *o, void *user), void *user);

/* The few classes the runtime itself names. */
typedef struct mg_dvm_globals {
    mg_dvm_class *c_object, *c_class, *c_string, *c_throwable, *c_cloneable, *c_serializable;
    /*
     * With libcore as the boot class path (mg_dvm_art.c): set, and the two things the rest of the runtime does differently
     * then. A Class object has fields bytecode reads, which are filled when it is made; and `new String(...)` is a call of
     * the StringFactory method with the same parameters.
     */
    bool libcore;
    void (*fill_mirror)(mg_jobj *mirror, mg_dvm_class *c);
    bool conscrypt;                    /* conscrypt's native library is in the Android root: its providers can be made */
    void (*before_init)(mg_dvm_class *c);      /* on libcore: called before a class's static initialiser runs */
    bool app_follows;                  /* DEX files added from now on are the app's */
    mg_jobj *app_loader;               /* the class loader the app's classes name as theirs; NULL until the framework has made it */
    mg_dvm_class *c_string_factory;
    char *android_root;                /* the folder laid out like Android's /system that libcore's files are in */
    mg_dvm_field *f_message, *f_cause, *f_backtrace;       /* java.lang.Throwable's */
    mg_dvm_jni jni;
    bool running;
    volatile i32 trace;
    /* Not zero while every instruction must look up from its work: tracing at level 3, or a step limit. */
    volatile i32 slow;
    volatile i32 profiling;
    u64 step_limit;
    u64 steps;
    volatile i32 n_linked, n_initialised, n_interned;
    volatile i32 meta_units;           /* what the tables and classes take, in units of 16 bytes */
    volatile i32 meta_kind_units[8];   /* the same by kind (DVM_META_*) */
    u64 objects, object_bytes;
} mg_dvm_globals;
extern mg_dvm_globals g_dvm;

/* One lock for the tables everything shares: classes, interned names and strings, registered natives. The same thread may take it again. */
void mg_dvm_lock(void);
void mg_dvm_unlock(void);

/* ----------------------------------------------------------- mg_dvm_dex.c */

static inline u16 mg_dvm_rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static inline u32 mg_dvm_rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
u32 mg_dvm_uleb(const u8 **pp);
i32 mg_dvm_sleb(const u8 **pp);

/* Reads the header and checks every table lies inside the file. NULL (with a line in the log) when it does not. */
mg_dvm_dex *mg_dvm_dex_open(const u8 *b, size_t size, const char *label);
/* A string's bytes (modified UTF-8, NUL-terminated) and its length in UTF-16 units; "" for an index out of range. */
const char *mg_dvm_dex_string(const mg_dvm_dex *d, u32 idx, u32 *len16);
const char *mg_dvm_dex_type(const mg_dvm_dex *d, u32 idx);      /* a descriptor */
/* A prototype as a signature, "(ILjava/lang/String;)V", interned; and its shorty, the file's own string ("VIL"). */
const char *mg_dvm_dex_proto_sig(mg_dvm_dex *d, u32 proto);
const char *mg_dvm_dex_proto_shorty(const mg_dvm_dex *d, u32 proto);
/* "Ljava/lang/String;" -> "java/lang/String"; arrays and primitives as they are. False when it does not fit. */
bool mg_dvm_descriptor_name(const char *desc, char *out, size_t n);
/* The source line of a pc in a method, from its debug info; -1 without one. And the class's source file, or NULL. */
int mg_dvm_dex_line(const mg_dvm_method *m, u32 pc);
const char *mg_dvm_dex_source(const mg_dvm_class *c);
/* The length in code units of the instruction or payload at `pc`; 0 when the opcode is none, or it runs past the method. */
u32 mg_dvm_insn_units(const u16 *insns, u32 ninsns, u32 pc);
/* Whether a method carries an annotation of that type ("Ldalvik/annotation/optimization/CriticalNative;"), of any visibility. */
bool mg_dvm_method_annotated(const mg_dvm_method *m, const char *descriptor);
const char *mg_dvm_insn_name(u16 unit);

/* --------------------------------------------------------- mg_dvm_class.c */

/* The one copy of a name: equal strings give the same pointer, for good. */
const char *mg_dvm_intern(const char *s);

void mg_dvm_classes_add_dex(mg_dvm_dex *d);
/* A class by its JNI name, loaded and linked if need be. NULL with NoClassDefFoundError (or what linking threw) pending. */
mg_dvm_class *mg_dvm_find_class(const char *name);
mg_dvm_class *mg_dvm_find_class_scope(const char *name, int scope);
mg_dvm_class *mg_dvm_find_desc_scope(const char *desc, int scope);
bool mg_dvm_class_exists_scope(const char *name, int scope);
bool mg_dvm_add_dex_scope(const void *data, size_t size, const char *label, int scope);
int mg_dvm_add_apk_scope(const char *path, int scope);
/* The app's shared libraries (mg_dvm_add_app_library_file) added to a class scope of another of its processes: how many. */
int mg_dvm_add_app_libraries_scope(int scope);
int mg_dvm_loader_scope(mg_jobj *loader);
/* The service scope a dex's classes are of (mg_dvm_art.c): its own, else that of the first loader in its loader's parents that
   is a service's; 0 for the app's and the platform's. */
int mg_dvm_dex_process_scope(mg_dvm_dex *d);
/* A child scope's parent scope (0 the app's, -1 the boot path's alone) and whether its own files come first (mg_dvm_art.c). */
bool mg_dvm_scope_child(int scope, int *parent, bool *own_first);
/* The service scope a scope is under: itself for a service's, a child's parent's root, 0 for the app's. */
int mg_dvm_scope_root(int scope);
int mg_dvm_art_scope_of_loader(mg_jobj *loader);
/* The linker's scope for a class scope's native code: its own, an isolated split's that of the scope it is under (mg_dvm_art.c). */
int mg_dvm_library_scope(int scope);
mg_jobj *mg_dvm_scope_loader(int scope);
void mg_dvm_loader_roots(void (*fn)(mg_jobj *, void *), void *user);
mg_dvm_class *mg_dvm_find_class_desc(const char *descriptor);
/* Whether any DEX file defines it (or it is an array or primitive class), without loading it. */
bool mg_dvm_class_exists(const char *name);
/* Runs the static initialiser once, the superclass's first. False when it threw, or had thrown before. */
bool mg_dvm_ensure_init(mg_dvm_class *c);

/* What an index in a DEX file names, as the instruction using it needs. NULL with an exception pending. */
mg_dvm_class *mg_dvm_resolve_type(mg_dvm_dex *d, u32 idx);
/* A descriptor as the file `d` means it: one in the package it keeps to itself, as that class is registered (in `buf`). */
const char *mg_dvm_own_desc(const mg_dvm_dex *d, const char *desc, char *buf, size_t size);
enum { DVM_INVOKE_VIRTUAL, DVM_INVOKE_SUPER, DVM_INVOKE_DIRECT, DVM_INVOKE_STATIC, DVM_INVOKE_INTERFACE };
mg_dvm_method *mg_dvm_resolve_method(mg_dvm_dex *d, u32 idx, int kind);
mg_dvm_field *mg_dvm_resolve_field(mg_dvm_dex *d, u32 idx, bool is_static);

/* By name; `name` and `sig` need not be interned. No exception when there is none. */
mg_dvm_method *mg_dvm_find_method(mg_dvm_class *c, const char *name, const char *sig, bool is_static);
/* The method a virtual or interface call of that name runs on an object of class `receiver`. `name` and `sig` interned. */
mg_dvm_method *mg_dvm_find_virtual(mg_dvm_class *receiver, const char *name, const char *sig);
mg_dvm_field *mg_dvm_find_field(mg_dvm_class *c, const char *name, bool is_static);
mg_dvm_field *mg_dvm_find_field_typed(mg_dvm_class *c, const char *name, const char *type, bool is_static);
bool mg_dvm_assignable(mg_dvm_class *sub, mg_dvm_class *sup);
/* The method a call of `m` on `self` runs when it is not a call of exactly `m`: what invoke-virtual and invoke-interface find. */
mg_dvm_method *mg_dvm_virtual_target(mg_dvm_method *m, mg_jobj *self);
/*
 * A class of the JNI layer's that no DEX file defines, for as long as the
 * runtime runs: so that its objects are objects here (they can be locked,
 * stored in arrays, asked for their class) and its name means something to
 * bytecode. It has no methods or fields here; the JNI layer keeps those.
 */
mg_dvm_class *mg_dvm_foreign_class(const char *name, mg_jclass *jc);
/*
 * A class no DEX file defines, made for java.lang.reflect.Proxy: under `super`
 * (Proxy itself), implementing `ifaces`, with a constructor that is the C
 * function `construct` and one final method for each of `like` -- its name,
 * signature and parameters -- all of them the C function `invoke`, which
 * tells which it is being by the idx of the method in its frame (its place in
 * `like`). The class there already under that name is returned as it is.
 */
mg_dvm_class *mg_dvm_make_proxy_class(const char *name, mg_dvm_class *super, mg_dvm_class **ifaces, int nifaces, mg_dvm_method *const *like, int nmethods,
                                      mg_jhle_fn invoke, mg_jhle_fn construct, const char *construct_sig);
/* RegisterNatives: gives a native method the class itself declares its function. False when the class declares no such method. */
bool mg_dvm_native_registered(mg_dvm_class *c, const char *name, const char *sig, void *fn);
static inline bool mg_dvm_is_instance(mg_jobj *o, mg_dvm_class *c) { return o && (mg_dvm_class_of(o) == c || mg_dvm_assignable(mg_dvm_class_of(o), c)); }

/* Binds a native method to what was registered for it or to the app's library; false with UnsatisfiedLinkError pending. */
bool mg_dvm_bind_native(mg_dvm_method *m);

/* For the tests and for reports: every class any DEX file defines, in the order they were added. */
u32 mg_dvm_defined_count(void);
mg_jobj *mg_dvm_app_class_names(void);
u32 mg_dvm_dex_count(void);
/* Every class that is linked now, for what has to be done to all of them. Called with the runtime's lock not held; `fn` must not link anything. */
void mg_dvm_each_linked(void (*fn)(mg_dvm_class *c, void *user), void *user);
/* The same for the collector: with the runtime's lock held and the other threads stopped, so nothing is allocated. */
void mg_dvm_each_linked_locked(void (*fn)(mg_dvm_class *c, void *user), void *user);
/* The same for the buckets [from, to) of the class table, of mg_dvm_class_buckets (the collector's threads share them so). */
void mg_dvm_each_linked_part(u32 from, u32 to, void (*fn)(mg_dvm_class *c, void *user), void *user);
u32 mg_dvm_class_buckets(void);
mg_dvm_dex *mg_dvm_dex_at(u32 i);

/*
 * DexFile's cookie as Android 9's ART makes it (mg_dvm_artdex.c): a long[] of 1 + n, [0] no oat file, [1..n] the DEX files
 * of runtime indices `dex_index`, each an art::DexFile once an app's code reads the cookie (mg_dvm_cookie_seen, called
 * where JNI's GetObjectField and Field.get read a field that mg_dvm_cookie_field says is mCookie or mInternalCookie).
 */
mg_jobj *mg_dvm_cookie_new(const u32 *dex_index, u32 n);
void mg_dvm_cookie_fields_known(void);
bool mg_dvm_cookie_field(const mg_dvm_field *f);
void mg_dvm_cookie_seen(mg_jobj *dexfile, mg_jobj *cookie);
/* The runtime's DEX file in a cookie's `slot` (1 for its first), whether the slot holds its index or its art::DexFile. */
mg_dvm_dex *mg_dvm_cookie_dex(mg_jobj *cookie, i32 slot);
/* A DEX file the app opens while it runs, opened through libart.so's art::DexFileLoader::OpenCommon as ART opens it: the
   art::DexFile it handed back (mg_dvm_artdex.c), whose bytes (mg_dvm_art_dexfile_bytes) the runtime loads; NULL for none. */
void *mg_dvm_art_open(const u8 *base, size_t size, const char *location, u32 checksum);
/* The core's functions libart.so's imports __megler_<name> are bound to (ld/mg_ld.c): "art_open_common", OpenCommon's work. */
void *mg_dvm_art_private(const char *name);
const u8 *mg_dvm_art_dexfile_bytes(const void *art, size_t *size);
/* The runtime's DEX file of `index` made from `art` (its cookie's art::DexFile is that one). */
void mg_dvm_dex_set_art(u32 index, void *art);
const char *mg_dvm_defined_name(u32 i, mg_dvm_dex **dex);

/* -------------------------------------------------------- mg_dvm_object.c */

/*
 * mg_dvm_dex.c: a DEX file whose bytes are at `b` for now (a view the caller unmaps once its classes are registered), opened
 * for its tables and classes' names alone: no checksum, no caches. mg_dvm_dex_ready views it again from `map_path` at
 * `map_at` when the first of its classes is linked, checks it, and makes its caches. With the runtime's lock held.
 */
mg_dvm_dex *mg_dvm_dex_open_lazy(const u8 *b, size_t size, const char *label, const char *map_path, u64 map_at);
/*
 * The descriptors of a DEX file's classes in the order of its definitions, end to end, each ended by a zero: the pool a file
 * registered by its classes' names keeps (`names`), made in one pass over its tables; DVM_META_POOL memory of `*pool_size`
 * bytes. NULL when the bytes are not a DEX file.
 */
char *mg_dvm_dex_names(const u8 *b, size_t size, size_t *pool_size);
bool mg_dvm_dex_ready(mg_dvm_dex *d);
/* Whether a DEX file of these bytes of that file is the runtime's already (registered, viewed or not). */
bool mg_dvm_dex_known(const char *map_path, u64 map_at, size_t size);
/*
 * Another registered DEX file of the same bytes of the same file as lazy `d`, whose classes' names are at hand: in its pool
 * (`names`) or in its view, which stays. NULL when there is none. With the runtime's lock held.
 */
mg_dvm_dex *mg_dvm_dex_twin(const mg_dvm_dex *d);
/*
 * mg_dvm.c: such a file added to the class path, of the app or of a scope (`scope` > 0). `names`, when not NULL, is its pool
 * (mg_dvm_dex_names), which the file takes when it is added; else the names are read from the file.
 */
bool mg_dvm_add_dex_lazy(const void *data, size_t size, const char *label, int scope, const char *map_path, u64 map_at, char *names, size_t names_size);
/* A file of the data folder's dex (the APK's deflated DEX inflated, mg_dvm_apk.c) found damaged, and let go of by its views:
   inflated again from its APK in its place; false where its source is not known or it cannot be made. */
bool mg_dvm_apk_dex_again(const char *cache, u64 size);
/* Whether a file is such a copy (made or found by this process's registration of its APK). */
bool mg_dvm_apk_dex_is_copy(const char *path);
/* mg_dvm_apk.c: bytes of DEX files viewed now, for the memory line. */
void mg_dvm_dex_viewed(u64 bytes);
/*
 * mg_dvm_dex.c, the code left out of a DEX file's view (docs/JAVA.md): the code item at `off` of `d` as a copy of the file's,
 * which lasts as long as the process, 4-byte aligned, the item whole -- its instructions, tries and handlers -- and its
 * length in the word before it (mg_dvm_code_end); NULL, with the reason in `why`, where it cannot be read or does not fit
 * the file. For a file viewed without its code (d->hole_hi); with the runtime's lock held, as linking holds it.
 */
const u8 *mg_dvm_dex_code(mg_dvm_dex *d, u32 off, char *why, size_t n);
/* Where method m's code item ends, for what reads its tries and handlers: its copy's end, else its file's. */
const u8 *mg_dvm_code_end(const mg_dvm_method *m);
/* Whether `off` of `d` lies where its view leaves the code out: nothing but code items may be read there. */
static inline bool mg_dvm_dex_in_hole(const mg_dvm_dex *d, u32 off) { return off >= d->hole_lo && off < d->hole_hi; }

mg_dvm_thread *mg_dvm_self(void);
/* The host thread of a java.lang.Thread that runs (its nativePeer), else NULL: one not started yet or ended has none. */
mg_thread *mg_dvm_host_of_peer(mg_jobj *peer);
/* The calling thread's record where it has one already, else NULL: nothing is made. */
mg_dvm_thread *mg_dvm_self_existing(void);
/*
 * A wait of the app's begins (mg_gwait_as): the calling thread marked idle in its own native code (mg_dvm_thread.idle_native)
 * where it is one of the runtime's with nothing of Java's under way; the thread so marked, or NULL. mg_dvm_idle_native_end
 * takes the mark back after the wait.
 */
static inline mg_dvm_thread *mg_dvm_idle_native(void)
{
    mg_dvm_thread *t = mg_dvm_self_existing();
    if (!t || t->c_depth || t->top || t->native_depth || t->jni_kind != DVM_JNI_NONE || t->doing != DVM_DOING_NONE) return NULL;
    t->idle_native = 1;
    return t;
}
static inline void mg_dvm_idle_native_end(mg_dvm_thread *t)
{
    if (t) t->idle_native = 0;
}
/*
 * mg_dvm_doing for the calling thread, where it is one of the runtime's (a thread that is not has nothing done): what it
 * did, or 0xFF for none; mg_dvm_done_self puts that back.
 */
static inline u8 mg_dvm_doing_self(u8 now)
{
    mg_dvm_thread *t = mg_dvm_self_existing();
    return t ? mg_dvm_doing(t, now) : (u8)0xFF;
}
static inline void mg_dvm_done_self(u8 was)
{
    mg_dvm_thread *t;
    if (was != 0xFF && (t = mg_dvm_self_existing()) != NULL) mg_dvm_doing(t, was);
}
/* The same for a thread of the app's own that attaches: made, if it is not yet, with the smaller frame stack. */
mg_dvm_thread *mg_dvm_self_attached(void);
/* The same for a thread Java starts, with a frame stack of `words` (DVM_STACK_JAVA_WORDS, or more for a stack asked for). */
mg_dvm_thread *mg_dvm_self_sized(size_t words);
/* The runtime's threads now: how many, how many of them attached by native code, and the frame stacks' reserved bytes. */
/* The thread's Java frames for a fault's report (mg_core.c's fault detail): made nothing, locked nothing. */
void mg_dvm_fault_frames(char *out, size_t cap);
/* Whether [p, p + size) is within the committed part of one of the thread's segments of frames (mg_dvm_stack_seg). */
bool mg_dvm_in_frames(const mg_dvm_thread *t, const void *p, size_t size);
void mg_dvm_monitor_trace_start(void);
void mg_dvm_stacks_trace_start(void);
/* Every Java thread's stack now, once, in the log: its top 32 frames, the monitor it waits to enter, the object it waits on
   (megler_say_stacks: asked for while the app runs, where trace-stacks is read at its start). */
void mg_dvm_stacks_say(void);
/* The main thread standing in a wait for `seconds`: its stack said, with what it waits on, and those of the threads that wait
   to enter a monitor (mg_dvm_object.c); true when said. False when the wait is its looper's, for its next message: then
   `idle_on` is the queue it waits on. From the main thread's sampler (mg_java.c, hot_main), never from the main thread. */
bool mg_dvm_stuck_say(mg_dvm_thread *main_thread, double seconds, const void **idle_on);
/* The Java name of the runtime's thread whose host thread id is `id` (mg_dvm_thread.id), into out; false when none is known. */
bool mg_dvm_thread_name_of(u32 id, char *out, size_t cap);
/*
 * A parked thread (mg_dvm_thread.parked) held by a collection's stop (1 to 2: true) or not (it is not parked: stop it);
 * let go again (2 to 1, and the threads at the gate told). And the gate: a thread leaving its wait while held waits here.
 */
bool mg_dvm_park_hold(mg_dvm_thread *t);
void mg_dvm_park_release(mg_dvm_thread *t);
/* The same for the runtime's thread on host thread `h` (compared, never read), with its id; false for none. */
bool mg_dvm_thread_name_of_host(const mg_thread *h, char *out, size_t cap, u32 *id);
/* Whether `waiter` stands waiting to enter a monitor that the thread `holder` (its id) holds, or one whose holder waits to
   enter one of `holder`'s (four monitors on at most): it goes nowhere until `holder` lets its monitor go. Not for `waiter`
   itself to ask, nor a thread it waits for but `holder` (they are stopped to be read). */
bool mg_dvm_waits_for(mg_dvm_thread *waiter, u32 holder);
/* A thread as a report names it: its java.lang.Thread's name in quotes (ASCII; another character a ?), or "thread N". */
void mg_dvm_thread_label(const mg_dvm_thread *t, char *out, size_t n);
void mg_dvm_call_trace_add(const char *prefix);
void mg_dvm_call_trace_within_add(const char *prefix);
/* mg_dvm_class.c: whether a framework method is one of the signatures alone of megler-stubs.txt (mg_dvm_stubs_load). */
bool mg_dvm_stub_listed(const char *cls, const char *name, const char *sig);
/* mg_dvm_interp.c: the first call of a method marked a stub, said in the log with its caller (NULL: called from C). */
void mg_dvm_stub_called(const mg_dvm_method *caller, mg_dvm_method *m);

/*
 * mg_dvm_jit.c (docs/JIT.md): the method compiled to machine code once its jumps back pass the threshold, and run from
 * `pc`, a branch target, on the frame's registers until it hands the frame back: true with *next the pc the interpreter
 * goes on at; false when there is no code to run there (nothing done). Only where the JIT has a back end (MG_DVM_JIT):
 * elsewhere always false.
 */
/* (x86-64 and x86 where the core's convention is Android's, System V's and i386's: not MSVC's build of the tests.) */
#define MG_DVM_JIT (MG_ARCH_ARM32 || MG_ARCH_ARM64 || ((MG_ARCH_X86_64 || MG_ARCH_X86) && MG_GUEST_CODE))
/*
 * Where a call compiled code makes of a method whose body runs in an interpreter loop of its own (mg_dvm_jit.c, dear_call:
 * one with handlers, refused by the JIT, compiled without a start) costs more than the interpreter's own call, which goes
 * on in the loop it is in: how many other instructions a loop must have for each such call to be entered compiled
 * (worth_entering); 0 where every loop is. On x86 and x86-64 the benchmark's loop around a call of a method that throws
 * (refused: its throw is an exit) was 14% and 31% slower compiled than interpreted, and is as fast as interpreted with the
 * measure, every other item as it was (the least of three alternating runs; docs/JIT.md). The ARM processors keep every
 * loop: under qemu-aarch64 that one was not slower, and their speed is the phones' to say. The JIT goes by
 * g_dvm_jit_call_work, which the tests set to 0 to have such loops compiled too.
 */
#define MG_DVM_JIT_CALL_WORK ((MG_ARCH_X86 || MG_ARCH_X86_64) ? 8u : 0u)
extern u32 g_dvm_jit_call_work;
typedef struct mg_dvm_jit_code mg_dvm_jit_code;
/*
 * What compiled code is run with (a register holds it): the frame's registers, the flag that says instructions are
 * watched, the pc it hands the frame back at, the thread and the frame for the calls it makes (mg_dvm_jit_invoke), and the
 * result of the last call, which move-result reads. Its layout is the code's (each back end's JIT_CTX_*).
 */
typedef struct mg_dvm_jit_ctx {
    mg_dvm_reg *regs;
    const volatile i32 *slow;
    u32 pc;
    mg_dvm_thread *t;
    mg_dvm_frame *f;
    const mg_addr *table;              /* the code's table (mg_dvm_jit_code's), which a register holds while it runs */
    mg_jvalue result;
} mg_dvm_jit_ctx;
/*
 * What an entry of a method's code's table is (mg_dvm_jit.c, "the table"; docs/JIT.md, "Kept between runs"). The code
 * holds no address of the process's: what it reaches that is not the frame's -- the runtime's functions it calls, a
 * method, a class, a string, a static field's slot, a field's slot number -- it loads from its table, whose entries the
 * JIT fills as it compiles and again, from these records, when a later run takes the code from its caches. Each is what
 * an instruction of the method names (`idx`: a string's, a type's or a field's index in the method's DEX file, or the pc
 * of an invoke, whose method and plan are worked out again from the bytecode), and what it must still be for the code
 * to use it (`want`: a field's slot, a call's kind and registers, a hash of an in-place call's plan). An entry that cannot
 * be had yet holds what makes the code hand the frame back there, or go the general way: 0, or ~0 for a slot.
 */
typedef struct mg_dvm_jit_ref {
    u8 kind;                           /* JIT_REF_* (mg_dvm_jit.c) */
    u8 use;                            /* an in-place call's: its method, its field's slot, or its static field's address */
    u16 spare;
    u32 idx;
    u32 want;
} mg_dvm_jit_ref;
struct mg_dvm_jit_code {
    u8 *pages;                         /* the code, read and run: on pages of its own, or among other methods', or in a cache's view */
    size_t size;
    /* 0: handed back at ctx->pc; 1: an exception is pending, thrown at ctx->pc; 2: returned, its value in ctx->result */
    int (*run)(mg_dvm_jit_ctx *ctx, const void *entry);
    /*
     * The method's start, entered as `run`'s entry, for the calls compiled code makes the quick way (mg_dvm_jit_fast): set
     * when the code has an entry there and a call of the method needs nothing of the general way's (mg_dvm_jit_invoke) --
     * not synchronized (the runtime's monitor: a native method's alone in DEX files), no intrinsic. A method with handlers
     * has it too: what its code throws, the interpreter's loop then catches or passes on. NULL: calls of it go the general way.
     */
    const void *fast;
    /* Calls it does in place (inline_call): code forgotten once an app hooks methods, which such a call compiled before does not look at. */
    u32 in_place;
    /*
     * Its table and what each entry is (nrefs of each); how many entries are still to be had (mg_dvm_jit_rebind: looked at
     * again after `rebind_at` entries into the code, twice as many each time); where the code came from (MG_DVM_JIT_*).
     */
    mg_dvm_method *m;
    mg_addr *table;
    const mg_dvm_jit_ref *refs;
    u16 nrefs;
    volatile u16 unbound;
    u32 entered, rebind_at;
    u8 origin;
    bool hook_checks;                  /* its calls done in place look at their method's hook first (compiled once an app hooked) */
    /*
     * Where the code is entered, in the order of their pcs: the heads of the loops compiled whole and the method's start,
     * each with its unit in the code +1. (A table by pc took four bytes for every instruction of the method, for the
     * one to three entries most have.)
     */
    u32 nentries;
    struct mg_dvm_jit_entry {
        u32 pc, at;
    } entries[];
};
/* Where a method's code came from: compiled in this run, or taken from the framework's cache or the app's (mg_dvm_jit_cache.c). */
enum { MG_DVM_JIT_COMPILED, MG_DVM_JIT_FROM_FRAMEWORK, MG_DVM_JIT_FROM_APP };
/* The entries of c's table still to be had looked for again, as they may be by now (mg_dvm_jit.c); every so many entries into the code. */
void mg_dvm_jit_rebind(mg_dvm_jit_code *c);
/*
 * Where the code of an entry is (`at`: its unit in the code +1, mg_dvm_jit_entry): a Thumb-2 halfword's address, with bit 0
 * set (Thumb); an A64 word's; an x86 byte's.
 */
#if MG_ARCH_ARM32
#define MG_DVM_JIT_AT(c, at) ((const void *)((c)->pages + (size_t)((at) - 1) * 2 + 1))
#elif MG_ARCH_ARM64
#define MG_DVM_JIT_AT(c, at) ((const void *)((c)->pages + (size_t)((at) - 1) * 4))
#else
#define MG_DVM_JIT_AT(c, at) ((const void *)((c)->pages + (size_t)((at) - 1)))
#endif
/* The code's entry at `pc`, as its unit +1; 0 for none. */
static inline u32 mg_dvm_jit_entry(const mg_dvm_jit_code *c, u32 pc)
{
    u32 lo = 0, hi = c->nentries;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (c->entries[mid].pc < pc) lo = mid + 1;
        else if (c->entries[mid].pc > pc) hi = mid;
        else return c->entries[mid].at;
    }
    return 0;
}
extern u32 g_dvm_jit_threshold;      /* jumps back before a method is compiled; 0 off (the flag no-jit, or no JIT on this host) */
extern u32 g_dvm_jit_in_place;       /* calls of trivial methods compiled to be done in the code (inline_call), for the tests */
void mg_dvm_jit_start(bool on, u32 threshold, bool trace);
/*
 * An app hooks methods (mg_dvm_hook.c): from now on a call compiled to be done in place (inline_call) looks first at whether
 * its method is hooked, and the code compiled before, whose calls do not, is forgotten -- its methods interpreted until they
 * are hot again. The first call does it; the others nothing. And all compiled code forgotten so (a class made inheritable:
 * a call compiled as of a method nothing could override may have an override now). How many methods' code it was.
 */
u32 mg_dvm_jit_hooks_on(void);
u32 mg_dvm_jit_forget_all(void);
/*
 * What the JIT has made so far, for the log: methods with code (and of them waiting for their page), refused, its code and
 * the pages it is on; of the methods, those whose code came from the framework's cache and the app's, and those compiled,
 * with the time compiling took and the time taking code from the caches took; and of the tables' entries of code taken,
 * those that could not be had as it was taken, and those had since.
 */
typedef struct mg_dvm_jit_stats {
    u32 methods, waiting, refused;
    u64 code_bytes, page_bytes;
    u64 calls_fast, calls_declined, calls_general; /* calls compiled code made: g_dvm_calls_* */
    u64 declined_why[4];                           /* the declined by why (DVM_DECLINE_*): g_dvm_calls_declined_why */
    u32 from_framework, from_app, compiled; /* methods whose code came from the framework's cache, the app's, compiled here */
    u32 compiles;                           /* methods compiled or refused so far, and what that took, ns: in all and the longest */
    u64 compile_ns, compile_longest_ns;
    u64 take_ns;                            /* what taking code from the caches took, ns */
    u32 unbound_taken, rebound;             /* table entries not had as code was taken; had since (mg_dvm_jit_rebind) */
} mg_dvm_jit_stats;
/*
 * For the processor's profile (run/mg_cpu.c): whether `pc` is in compiled code; and why a method that runs interpreted does --
 * not hot yet, refused (too large, or what it hands back, and that no loop is compiled whole), compiled but entered at none
 * of the loops it runs, waiting for its page -- in words, into `out`. No lock held by the caller; the JIT's is taken.
 */
bool mg_dvm_jit_holds(mg_addr pc);
void mg_dvm_jit_explain(mg_dvm_method *m, char *out, size_t size);
/*
 * A method's code as a cache keeps it (mg_dvm_jit_cache.c), for mg_dvm_jit_install: its bytes, its entries, its table's
 * records, its calls done in place and whether they look at hooks; `view`: the bytes are in an executable view of the cache
 * file, run from there as they are (else copied to the JIT's own pages); `origin` MG_DVM_JIT_FROM_*.
 */
typedef struct mg_dvm_jit_image {
    const u8 *code;
    u32 size;
    const struct mg_dvm_jit_entry *entries;
    u32 nentries;
    const mg_dvm_jit_ref *refs;
    u32 nrefs;
    u32 in_place;
    bool hook_checks, view;
    u8 origin;
} mg_dvm_jit_image;
/* mg_dvm_jit.c, under its lock (from mg_dvm_jit_cache_take): the code given to m, its table filled; false when refused. */
bool mg_dvm_jit_install(mg_dvm_method *m, const mg_dvm_jit_image *img);
/* Whether code is as this back end compiles it: its way in first, no long run of zeros (a cache's record that is not is refused). */
bool mg_dvm_jit_code_looks_compiled(const void *code, size_t size);
/* mg_dvm_jit.c: every method that has code now, with it (a copy of the list, malloc'd; the codes are never freed). */
u32 mg_dvm_jit_list(mg_dvm_method ***methods, mg_dvm_jit_code ***codes);
/* mg_dvm_jit.c: what the code is made for -- its instruction set (1 Thumb-2, 2 A64, 3 x86-64, 4 x86; 0 none) and the
   processor's features and the flags that change it -- which a cache must have been made for too. */
u32 mg_dvm_jit_isa(void);
u32 mg_dvm_jit_features(void);
/*
 * mg_dvm_jit_cache.c (docs/JIT.md, "Kept between runs"): the code compiled for the framework's DEX files -- the boot class
 * path and Megler's framework, those added before mg_dvm_app_follows -- kept in a file in the folder `framework`, and the
 * app's in one in `app`; NULL leaves one out. Set before mg_dvm_start; the files are read at mg_dvm_jit_start, unless the
 * flag no-jit-cache says no.
 */
void mg_dvm_jit_cache_dirs(const char *framework, const char *app);
/* Read now (the tests: after mg_dvm_jit_start); what was read before is let go of, its code staying where it runs. */
void mg_dvm_jit_cache_load(void);
/*
 * The caches written now (`why` for the log): the code of every method that has some, compiled here or taken from them, and
 * what of the files' other methods is still worth keeping. False when nothing could be written.
 */
bool mg_dvm_jit_cache_save(const char *why);
/* The same where methods were compiled since the last write (as the app goes to the background, is suspended, ends). */
bool mg_dvm_jit_cache_save_new(const char *why);
/* From the app's watcher, every ten seconds or so: the caches written when it is time to (mg_dvm_jit_cache.c, "when"). */
void mg_dvm_jit_cache_tick(void);
/* The app has drawn its first frame, `ns` after its start: the log says what the caches gave by then. */
void mg_dvm_jit_cache_first_frame(u64 ns);
/* mg_dvm_class.c, as a method with code is linked: marked (jit_state 4) where the caches have code for it. */
void mg_dvm_jit_cache_note(mg_dvm_method *m);
/* mg_dvm_jit.c, under its lock: m's code taken from the caches and published; false where there is none, or it is refused. */
bool mg_dvm_jit_cache_take(mg_dvm_method *m);
/*
 * For the tests: what the caches have done so far -- methods taken, refused (a damaged record, code not for this method),
 * files refused; and methods whose code, run where a file's view had it, was found changed as the caches were written.
 */
typedef struct mg_dvm_jit_cache_stats {
    u32 files, methods_read, taken, refused, files_refused, written, changed;
    char last_refusal[160];
} mg_dvm_jit_cache_stats;
void mg_dvm_jit_cache_stats_get(mg_dvm_jit_cache_stats *out);
/* For the tests: the key of the build a cache is written for and must be read by (0: this build's own). */
void mg_dvm_jit_cache_test_build(u64 key);
/* For the tests: code taken from a cache copied into the JIT's pages instead of run in the file's view. */
void mg_dvm_jit_cache_test_copy(bool copy);
/* Calls compiled code made (mg_dvm_interp.c): the quick way, those the quick way left to the general way, and the general
   way's own; counted without a lock, near enough for the log. */
extern volatile u64 g_dvm_calls_fast, g_dvm_calls_declined, g_dvm_calls_general;
/*
 * Why the quick way (or the direct way) left a call to the general way: a null object (which throws there); a callee not
 * compiled at its start (not hot yet, refused, no entry there, an intrinsic); its look-up by the object's class (a vtable's
 * range, an interface's method not in the class's cache); anything else (a hooked method or a stub, another shape,
 * instructions watched, the profile or the call trace, too little stack, an intrinsic that leaves the call to the method).
 */
enum { DVM_DECLINE_NULL, DVM_DECLINE_NO_CODE, DVM_DECLINE_LOOKUP, DVM_DECLINE_OTHER, DVM_DECLINES };
extern volatile u64 g_dvm_calls_declined_why[DVM_DECLINES];
void mg_dvm_jit_census(mg_dvm_jit_stats *out);
/* mg_dvm_interp.c: an invoke done for compiled code; 0 done, 1 thrown, 2 the interpreter's to do (nothing done). */
int mg_dvm_jit_invoke(mg_dvm_thread *t, mg_dvm_frame *f, u32 pc, mg_jvalue *res);
/*
 * What a call site of compiled code tells mg_dvm_jit_fast of its call (mg_dvm_jit.c, fast_invoke): the kind of call in bits
 * 28-29 (DVM_FAST_*); then, for a range, its first register in bits 0-15 and its count in 16-23, with DVM_FAST_RANGE; else up
 * to five registers' numbers a nibble each in bits 0-19, the first first, and their count in bits 20-23.
 */
#define DVM_FAST_RANGE 0x80000000u
enum { DVM_FAST_STATIC, DVM_FAST_DIRECT, DVM_FAST_VIRTUAL, DVM_FAST_INTERFACE };
/*
 * mg_dvm_interp.c: a call compiled code makes the quick way -- into a method with compiled code at its start (its code's
 * `fast`), a frame pushed and the code run with no more than that -- `m` the method itself (static, direct, final) or the
 * one the invoke names (virtual, interface: the object's class says which). 0 done, the value in ctx->result; 1 thrown
 * (pending); 3 not done, nothing having happened: the call goes the general way (mg_dvm_jit_invoke).
 */
int mg_dvm_jit_fast(mg_dvm_jit_ctx *ctx, mg_dvm_method *m, u32 desc, u32 pc);
/* mg_dvm_interp.c: the same for a native method or an intrinsic the call site names, done or called at once; the same answers. */
int mg_dvm_jit_direct(mg_dvm_jit_ctx *ctx, mg_dvm_method *m, u32 desc, u32 pc);
/* mg_dvm_interp.c: const-class, the monitors, check-cast, instance-of, new-instance, new-array, aput-object for compiled code; the same answers. */
int mg_dvm_jit_op(mg_dvm_thread *t, mg_dvm_frame *f, u32 pc);
int mg_dvm_jit_enter(mg_dvm_thread *t, mg_dvm_frame *f, mg_dvm_method *m, mg_dvm_reg *regs, u32 pc, u32 *next, mg_jvalue *res);
/*
 * At a jump back, or at a method's start: 0 nothing run; 1 run, the interpreter goes on at *next; 2 run, and an exception
 * is pending, thrown at *next; 3 run to a return, the method's value in *res.
 */
static inline int mg_dvm_jit_run(mg_dvm_thread *t, mg_dvm_frame *f, mg_dvm_jit_code *c, mg_dvm_reg *regs, u32 at, u32 *next, mg_jvalue *res)
{
    mg_dvm_jit_ctx ctx;
    int r;
    u8 was;
    ctx.regs = regs;
    ctx.slow = &g_dvm.slow;
    ctx.pc = 0;
    ctx.result.j = 0;
    ctx.t = t;
    ctx.f = f;
    ctx.table = c->table;
    if (c->unbound && ++c->entered >= c->rebind_at) mg_dvm_jit_rebind(c);
    was = mg_dvm_doing(t, DVM_DOING_COMPILED);
    r = c->run(&ctx, MG_DVM_JIT_AT(c, at));
    mg_dvm_doing(t, was);
    *next = ctx.pc;
    if (r == 2) {
        *res = ctx.result;
        return 3;
    }
    return r ? 2 : 1;
}
/*
 * What a call of a method counts toward its threshold, where a jump back counts 1 (mg_dvm_jit_back, `pc` 0: a call's start,
 * or the rare jump back to a method's first instruction). perf-1129 found most of what starts interpret to be methods
 * without loops on their way to the threshold by calls -- BufferedInputStream.read at 491 of 1000, View.drawFromParent at
 * 493, Choreographer.doFrame at 930 -- so a method is compiled after 250 calls, as many jumps back as before. Never at
 * its very first call, though low a threshold is (MEGLER_JIT_THRESHOLD=1, the tests): a method compiled before it ran
 * once had none of its calls resolved, so that none was done in place (inline_call) and every one went the general way
 * until the table had it; it is compiled at its first jump back or its next call.
 */
#define DVM_JIT_CALL_WEIGHT 4u
static inline int mg_dvm_jit_back(mg_dvm_thread *t, mg_dvm_frame *f, mg_dvm_method *m, mg_dvm_reg *regs, u32 pc, u32 *next, mg_jvalue *res)
{
    mg_dvm_jit_code *c = m->jit;
    if (c) {
        u32 at = mg_dvm_jit_entry(c, pc);
        return at ? mg_dvm_jit_run(t, f, c, regs, at, next, res) : 0;
    }
    {
        /* (Code an earlier run compiled, in the JIT's caches, is taken at once: 4.) */
        const u8 state = m->jit_state;
        if (!g_dvm_jit_threshold || state == 1 || state == 2) return 0;
        if (state != 4) {
            const u32 was = m->jit_backs;
            if ((m->jit_backs = (u16)(was + (pc ? 1u : DVM_JIT_CALL_WEIGHT))) < g_dvm_jit_threshold || (!pc && !was)) return 0;
        }
    }
    return mg_dvm_jit_enter(t, f, m, regs, pc, next, res);
}
/* For the collector, with the runtime's lock held: every thread there is, and every interned string. */
void mg_dvm_threads_each(void (*fn)(mg_dvm_thread *t, void *user), void *user);
void mg_dvm_interned_each(void (*fn)(mg_jobj *s, void *user), void *user);
/* The same for the slots [from, to) of the interned strings' table, of mg_dvm_interned_slots. */
void mg_dvm_interned_part(u32 from, u32 to, void (*fn)(mg_jobj *s, void *user), void *user);
u32 mg_dvm_interned_slots(void);
/*
 * The table held as it is now, for a collection alongside the app to read while the app runs (with the runtime's lock held,
 * at its first stop): its slots; the same walk as mg_dvm_interned_part over the slots [from, to) of the held table, without
 * the lock; and the hold ended (a table the strings outgrew meanwhile freed then).
 */
u32 mg_dvm_interned_hold(void);
void mg_dvm_interned_held_part(u32 from, u32 to, void (*fn)(mg_jobj *s, void *user), void *user);
void mg_dvm_interned_release(void);
/* The objects the C side of the runtime keeps: the preallocated OutOfMemoryError, the app's class loader. */
void mg_dvm_object_roots(void (*fn)(mg_jobj *o, void *user), void *user);
/* mg_dvm_art_reflect.c: the Method[] kept beside each proxy class. */
void mg_dvm_proxy_roots(void (*fn)(mg_jobj *o, void *user), void *user);
/* Once the boot class path is in place: what has to exist before it is needed (the OutOfMemoryError to throw when nothing more can be made). */
void mg_dvm_objects_start(void);

/* A new object with every field zero; no constructor is run. NULL with an exception pending (an interface, an abstract class). */
mg_jobj *mg_dvm_alloc_object(mg_dvm_class *c);
mg_jobj *mg_dvm_alloc_array(mg_dvm_class *array_class, i32 len);
mg_jobj *mg_dvm_alloc_string(const u16 *chars, i32 len);        /* chars NULL: `len` zeros, to be filled */
/* The one string with these contents (String.intern). */
mg_jobj *mg_dvm_intern_string(mg_jobj *s);
mg_jobj *mg_dvm_const_string(mg_dvm_dex *d, u32 idx);
mg_jobj *mg_dvm_mirror(mg_dvm_class *c);
static inline mg_dvm_class *mg_dvm_mirror_class(mg_jobj *mirror) { return (mg_dvm_class *)mirror->native; }
static inline i32 mg_dvm_array_length(const mg_jobj *a) { return (i32)(a->kind == MG_J_OBJ_ARRAY ? a->u.oarr.len : a->u.arr.len); }
u32 mg_dvm_identity_hash(const mg_jobj *o);

/* System.arraycopy, with every check Java makes. False when it threw. */
bool mg_dvm_arraycopy(mg_jobj *src, i32 sp, mg_jobj *dst, i32 dp, i32 n);
void mg_dvm_monitor_enter(mg_jobj *o);
/* False when the calling thread does not hold it. */
bool mg_dvm_monitor_exit(mg_jobj *o);
bool mg_dvm_monitor_wait(mg_jobj *o, i64 ms);
bool mg_dvm_monitor_notify(mg_jobj *o, bool all);
void mg_dvm_monitor_interrupt(mg_dvm_thread *t);

/* Leaves an existing object pending. */
void mg_dvm_throw_object(mg_jobj *e);
/* An exception of the class itself, with its message (NULL: none), constructed as bytecode constructs one. */
bool mg_dvm_throw_class(mg_dvm_class *c, const char *msg);
/* The frames of the calling thread as (method, pc) pairs in a long[], for Throwable.fillInStackTrace. */
mg_jobj *mg_dvm_capture_stack(void);
/* A fallback: a native method registered here is used only when neither mg_dvm_register nor a library has one. */
void mg_dvm_register_fallback(const mg_jhle *table);

/* -------------------------------------------------------- mg_dvm_interp.c */

/* Runs a method, bytecode or native, from C. `params` holds one value per parameter. False when it threw. */
bool mg_dvm_invoke(mg_dvm_method *m, mg_jobj *self, const mg_jvalue *params, mg_jvalue *ret);
/* On libcore, once its classes are there: marks the methods the interpreter does itself when it can (intrinsics). */
void mg_dvm_intrinsics_start(void);

/* ------------------------------------------------------------ mg_dvm_gc.c */

/* The class's reference slots (mg_dvm_class.ref_slots), made when it is first needed: before the first instance is made. */
void mg_dvm_gc_class_ready(mg_dvm_class *c);
/* What a thread's end hands the collector: the thread is no longer to be stopped or scanned. */
void mg_dvm_gc_thread_gone(mg_dvm_thread *t);
/* A new object of a class that is finalizable or a reference: the collector keeps account of it (alloc_raw). */
void mg_dvm_gc_born(mg_jobj *o);
/* A reference object freed by the sweep (mg_dvm_object_dying): one fewer for the collector to have room for. */
void mg_dvm_gc_reference_gone(void);
/*
 * The compaction's identity hashes (mg_dvm_gc.c): the hash of an object moved after it was asked for (MG_JOBJ_HASH_KEPT),
 * and the object freed (the sweep: mg_dvm_object_dying), its entry with it.
 */
u32 mg_dvm_gc_kept_hash(const mg_jobj *o);
void mg_dvm_gc_hash_gone(const mg_jobj *o);
/* The hash an object's address gives (what mg_dvm_identity_hash answers for one never moved). */
static inline u32 mg_dvm_address_hash(const void *o)
{
    u64 a = (u64)(mg_addr)o >> 3;
    return (u32)((a ^ (a >> 29)) * 2654435761u);
}
/*
 * Native code holds an array's or a string's own storage (Get<Type>ArrayElements, GetPrimitiveArrayCritical,
 * GetStringChars, GetStringCritical, mg_jni.c) until it lets go of it (Release...): the object does not move meanwhile.
 * Counted, so that nested holds work.
 */
void mg_dvm_gc_pin(mg_jobj *o);
void mg_dvm_gc_unpin(mg_jobj *o);

/* ---------------------------------------------------------- mg_dvm_heap.c */

/* Where objects live (mg_dvm_heap.c says how). Memory zeroed, or NULL when the host has none. */
void *mg_dvm_heap_alloc(size_t size);
/* The same in the space of objects that never move (the compaction's): arenas of their own. */
void *mg_dvm_heap_alloc_fixed(size_t size);
/* The start of the object an address points into, or NULL: what the collector's conservative scan asks. With the heap's lock held. */
void *mg_dvm_heap_find(mg_addr p);
#if defined(MG_WP81) && UINTPTR_MAX == 0xffffffffu
/* One bit per 64 KiB. Valid only for the current stop, with the heap locked. */
typedef struct { u32 bits[2048]; } mg_heap_regions;
void mg_dvm_heap_regions(mg_heap_regions *out);
static inline bool mg_heap_candidate(const mg_heap_regions *map, mg_addr p)
{
    return (map->bits[p >> 21] & (1u << ((p >> 16) & 31))) != 0;
}
#endif
void mg_dvm_heap_lock(void);
void mg_dvm_heap_unlock(void);
typedef struct mg_dvm_heap_info {
    u64 small_bytes, large_bytes, reserved;   /* in cells in use; in large objects; the host's memory the blocks take (committed) */
    u64 addresses;                            /* the addresses the arenas take, committed or not */
    u32 arenas, released;                     /* arenas the heap has; arenas given back to the host so far (mg_dvm_heap_trim) */
    u32 fitted;                               /* of the arenas, those in the smaller free stretches (mg_mem_alloc_fit) */
    u32 large_objects, objects;
} mg_dvm_heap_info;
void mg_dvm_heap_stats(mg_dvm_heap_info *out);
/* Whether `p` is the start of one of the heap's arenas (the census of the addresses asks whose an allocation is). */
bool mg_dvm_heap_arena_at(const void *p);
/* Whether `p` lies in a block in use, found as the collector's threads find it while the app runs: without the heap's lock (the tests'). */
bool mg_dvm_heap_in_block(const void *p);
/* Whether a thread's frame stack, or a segment of one, starts in [base, base + size) (the same census asks). */
bool mg_dvm_frames_in(const void *base, size_t size);
/*
 * After a sweep, with the heap's lock held: arenas left empty given back to the host whole, the highest first, past the
 * spare blocks `keep` bytes and a few more take (the next collection's budget); how many.
 */
u32 mg_dvm_heap_trim(u64 keep);
/* Bytes of objects made marked (mg_dvm_heap_alloc_black) since it was last turned on: what a collection alongside the app keeps of what was made while it marked. */
u64 mg_dvm_heap_black_made(void);
/* The large objects' bytes by class, the most first, when they take more than 32 MB (mg_dvm_heap.c); with the heap's lock held. */
bool mg_dvm_heap_large_report(char *out, size_t cap, int top);
/* What the objects in use are, all of them, by class: just after a sweep, the live ones; false below `min_bytes` (mg_dvm_heap.c). */
bool mg_dvm_heap_class_report(char *out, size_t cap, int top, u64 min_bytes);
/* The bytes of the apps' DEX files (mg_dvm_apk.c): read into the process's memory, and views of the APKs that store them. */
void mg_dvm_dex_memory(u64 *read, u64 *viewed);
/* mg_dvm_dex.c: the code left out of DEX files' views so far (bytes not mapped), of how many files, and the copies of it made for the methods linked. */
void mg_dvm_dex_code_out(u64 *left_out, u64 *copied, u32 *files);
/*
 * Whether a DEX file viewed from now on leaves its code out (docs/JAVA.md): -1 as the host is -- a 32-bit one whose memory
 * limit, if it has one, is 1.5 GB or more, for files whose code is 1 MB or more -- 0 never, 1 wherever the host can leave a
 * stretch of the code out (the tests). The flags dex-whole-views and dex-code-out say 0 and 1 to an app.
 */
void mg_dvm_dex_set_code_out(int on);
/* The addresses of the boot class path's DEX files viewed whole where they lie (mg_dvm.c, add_boot_file). */
u64 mg_dvm_boot_viewed(void);
/* The collector's, with the heap's lock held: objects in it; an object's mark set (true when it was not set before), read, all cleared. */
u32 mg_dvm_heap_objects(void);
bool mg_dvm_heap_set_mark(void *o);
/* The same with an interlocked compare-and-swap, for threads that mark at once (mg_dvm_gc.c): one of them sets it. */
bool mg_dvm_heap_set_mark_shared(void *o);
bool mg_dvm_heap_is_marked(const void *o);
void mg_dvm_heap_clear_marks(void);
void mg_dvm_heap_each_marked(void (*fn)(void *o));
/*
 * Marking alongside the app (mg_dvm_gc.c): objects made while `on` are made marked; whether the arenas' pages are watched
 * for writes; the watch started again (before the first stop, the app running); and, the world stopped, `fn` for every
 * marked object on a page written since then -- every marked one where not watched -- and every marked large object: how
 * many pages that was.
 */
void mg_dvm_heap_alloc_black(bool on);
bool mg_dvm_heap_black(void);
/* Whether this thread holds the runtime's lock (mg_dvm_lock). */
bool mg_dvm_lock_mine(void);
/*
 * mg_dvm_gc.c: an object given fields by name (the JNI layer's, mg_jni.c), which the collector follows apart from its slots
 * when it marks alongside the app; and one whose fields are freed.
 */
void mg_dvm_gc_has_fields(mg_jobj *o);
void mg_dvm_gc_fields_gone(mg_jobj *o);
bool mg_dvm_heap_watched(void);
void mg_dvm_heap_watch_restart(void);
/* The watch let go until it is next started again, every page taken for written: before a sweep (mg_mem_watch_open). With the heap's lock held. */
void mg_dvm_heap_watch_open(void);
u32 mg_dvm_heap_each_written(void (*fn)(void *o));
/* The same an arena at a time, for the collector's threads to share (mg_dvm_heap.c); how many pages. */
u32 mg_dvm_heap_arenas(void);
u32 mg_dvm_heap_written_in(u32 arena, void (*fn)(void *o, void *user), void *user);
/*
 * For the written pages looked at again while the app runs (mg_dvm_gc.c, "the written pages before the second stop"): the
 * pages of every watched arena written since its watch was last started again, the watch started again for them, into
 * `*pages` (grown as needed; `*cap` its room): how many, 0 where none could be listed. And the marked objects any of whose
 * bytes lie on one of those pages, into `out` (room for `max`): how many -- read under the heap's lock, which the blocks'
 * lists are the app's to change under, so that a block given a class meanwhile, or a cell being made, is read whole.
 */
u32 mg_dvm_heap_written_reset(void ***pages, u32 *cap);
u32 mg_dvm_heap_marked_on_page(void *page, void **out, u32 max);
/* Every page taken for written at the second stop, as where nothing is watched, until the watch is next started again (mg_dvm_heap_watch_restart). */
void mg_dvm_heap_all_written(bool on);
bool mg_dvm_heap_marked_large_batch(u32 batch, void (*fn)(void *o, void *user), void *user);
/* ...and the sweep, shared among the collector's threads (mg_dvm_gc_share); how many there were. */
u32 mg_dvm_heap_sweep(void (*dying)(void *o), bool poison, u64 *freed_objects, u64 *freed_bytes);
/*
 * The compaction's half in the heap (mg_dvm_heap.c, "the compaction"; mg_dvm_gc.c drives it), with the heap's lock held.
 *  - The plan, after a sweep, the world going on: the arenas less than `occupancy` percent in use, the least first, as many
 *    as the others have room for what they hold (`max_bytes` of it at most, 0 no limit), none unless `min_arenas` of them
 *    hold anything; their blocks taken off the lists. How many blocks with objects that is (0: nothing planned).
 *  - With the world stopped: a block of theirs pinned (`o` anything; what is not an object of theirs is passed over), and
 *    each pinned whose objects any of `fixed` says why may not move; the objects of the others copied, those `may` lets go
 *    (`moved` told of each, the old place's first word then the new address); every object in use outside them, and those
 *    left in them, handed to `fix` (shared among the collector's threads), which rewrites its references with
 *    mg_dvm_heap_moved: a reference's new place, or the reference as it is.
 *  - The world going on again: the old places freed and the lists made again (done), or the plan dropped before anything
 *    moved (drop). mg_dvm_heap_trim then gives back arenas left empty.
 * mg_dvm_evac_lo and mg_dvm_evac_span: the stretch of addresses of the arenas being emptied, for a quick look first.
 */
typedef struct mg_dvm_compact_plan {
    u32 occupancy, min_arenas;          /* in */
    u64 max_bytes;                      /* in */
    bool poison;                        /* in: freed cells are never handed out again (mg_dvm_heap_sweep) */
    int (*fixed)(void *o);              /* in, or NULL: an arena with an object it says never moves is passed over */
    u32 arenas, arenas_empty, blocks;   /* out: arenas chosen with objects and without; their blocks with objects */
    u32 arenas_fixed;                   /* out: arenas passed over for an object that never moves */
    u64 objects, bytes, hashed;         /* out: their objects, the bytes of their cells, those with an identity hash */
} mg_dvm_compact_plan;
typedef struct mg_dvm_compact_moved {
    u64 objects, bytes;                 /* moved */
    u32 blocks;                         /* blocks objects moved out of */
    u32 pinned_blocks, pinned_by[8];    /* blocks that stayed, by why (the pin's `why`) */
    u32 kept;                           /* objects `may` kept where they were */
    bool full;                          /* the room ran out before the end */
} mg_dvm_compact_moved;
extern mg_addr mg_dvm_evac_lo, mg_dvm_evac_span;
u32 mg_dvm_heap_compact_plan(mg_dvm_compact_plan *p);
void mg_dvm_heap_compact_pin(const void *o, int why);
void mg_dvm_heap_compact_kinds(int (*fixed)(void *o));
bool mg_dvm_heap_evacuate(bool (*may)(void *o), void (*moved)(void *from, void *to), mg_dvm_compact_moved *out);
void *mg_dvm_heap_moved(void *p);
u32 mg_dvm_heap_fixup(void (*fix)(void *o));
void mg_dvm_heap_compact_done(bool poison);
void mg_dvm_heap_compact_drop(bool poison);
/*
 * mg_dvm_gc.c: `fn` run at once by the collecting thread (worker 0) and each of the collector's helper threads (1 on)
 * that wakes while it does, until each of those has returned; with its lock held, while the helpers have nothing else to
 * do. The work is to be claimed piece by piece: any number of them, and any of them, may take part. How many ran it.
 */
#define MG_DVM_GC_WORKERS 4
int mg_dvm_gc_share(void (*fn)(void *arg, int worker), void *arg);
/* mg_dvm_object.c: what an object the collector frees owns besides itself (its monitor, a string's UTF-8, JNI fields), freed. */
void mg_dvm_object_dying(void *o);
/* An allocation of `bytes` is counted toward the next collection: true when one is due now (the caller then runs mg_dvm_gc). */
bool mg_dvm_gc_counted(size_t bytes);

/* ---------------------------------------------------------- mg_dvm_boot.c */

/* The built-in java.lang: its DEX file and its natives. */
bool mg_dvm_boot_add(void);
/* What `new String(...)` means there: the string a constructor of that signature makes from its arguments. False when it threw. */
bool mg_dvm_boot_string_init(const char *sig, const mg_jvalue *args, mg_jobj **out);

/* ----------------------------------------------------------- mg_dvm_art.c */

/* With libcore's own classes on the boot class path: what Android's runtime implements of them inside itself. */
bool mg_dvm_art_start(void);
/* mg_dvm_art_reflect.c: java.lang.reflect and what of java.lang.Class is about members. */
void mg_dvm_art_reflect_start(void);
/* Megler's natives for libcore's classes that an app's process needs under ART too (mg_dvm_art.c, k_art_on_art). */
void mg_dvm_art_register_on_art(void);
/* mg_dvm_art_host.c: the few natives of libcore's own libraries that are done here, for where those libraries cannot run. */
void mg_dvm_art_host_start(void);

/* mg_dvm_art_reflect.c: a value in its box (a reference as it is); the Method or Constructor object of a method. */
mg_jobj *mg_dvm_reflect_box(char kind, mg_jvalue v);
mg_jobj *mg_dvm_reflect_method(mg_dvm_method *m);
mg_jobj *mg_dvm_reflect_field(mg_dvm_field *f);
/* The other way: the runtime's method or field of a Method, Constructor or Field object; NULL for anything else. */
mg_dvm_method *mg_dvm_reflected_method(mg_jobj *o);
mg_dvm_field *mg_dvm_reflected_field(mg_jobj *o);
/* What a box holds as a primitive of kind `kind`, widened as Java widens it; false for null, an object that is no box, a box that does not widen to it. */
bool mg_dvm_reflect_unbox(mg_jobj *o, char kind, mg_jvalue *out);
/*
 * The arguments of a call of `m` given as objects (an Object[], or null for none), unboxed as Method.invoke unboxes them:
 * one value per parameter into `params` (room for `cap`). False with IllegalArgumentException pending when they do not fit.
 */
bool mg_dvm_reflect_args(const mg_dvm_method *m, mg_jobj *args, mg_jvalue *params, u32 cap);
/*
 * The Method object of a hook's backup (mg_dvm_hook.c): a Method even for a constructor's copy, as LSPlant hands one back,
 * so that Method.invoke runs its body on the object it is given (Constructor.newInstance would make another).
 */
mg_jobj *mg_dvm_reflect_backup(mg_dvm_method *m);
/*
 * mg_dvm_art.c: a thread that native code made and attaches (JNI's
 * AttachCurrentThread) gets its java.lang.Thread now, with the name and group
 * it asked for, a daemon or not; one that detaches is ended as Java ends a
 * thread -- its group forgets it and whoever waits in join() is told. Both do
 * nothing where libcore is not what runs.
 */
bool mg_dvm_thread_attach(const char *name, mg_jobj *group, bool daemon);
void mg_dvm_thread_detach(void);
/* Whether a class is one of the app's own: from a DEX file added after mg_dvm_app_follows. */
bool mg_dvm_class_is_app(const mg_dvm_class *c);
/* mg_dvm_art_annot.c: annotations as reflection reads them. */
void mg_dvm_art_annot_start(void);
/* mg_dvm_jvm.c: libjavacore.so and libopenjdk.so from <root>/lib, where guest code can run; and libopenjdkjvm.so's functions for them. */
bool mg_dvm_load_libcore_natives(const char *root);

/* ----------------------------------------------------------- mg_dvm_hook.c */

/*
 * Methods an app hooks, as Xposed's XposedBridge hooks them (Aliucord's Aliuhook, which does it with LSPlant on ART): every
 * call of a hooked method -- from bytecode, from compiled code, through reflection, through JNI -- calls the hook's callback
 * with the arguments boxed, and a copy of the method runs the original. mg_dvm_hook_call is that call, made where a call
 * finds the method hooked: `argv` the call's registers as an invoke has them (the object first), or `params` one value per
 * parameter as a call from C has them, the object in `self`. The method's value in *result as the interpreter keeps one;
 * false with the exception pending.
 */
bool mg_dvm_hook_call(mg_dvm_thread *t, mg_dvm_method *m, mg_jobj *self, const mg_dvm_reg *argv, const mg_jvalue *params, mg_jvalue *result);
/* On libcore: XposedBridge's natives, the runtime's own. */
void mg_dvm_hook_start(void);
/* For the collector: what the hooks keep, each hook's context and its backup's Method. Read without a lock (the world is stopped). */
void mg_dvm_hook_roots(void (*fn)(mg_jobj *o, void *user), void *user);

/* What a piece of the runtime's own memory is for, in mg_dvm_stats. */
enum { DVM_META_OTHER, DVM_META_CLASS, DVM_META_METHOD, DVM_META_FIELD, DVM_META_VTABLE, DVM_META_DEX, DVM_META_NAME, DVM_META_POOL };
/* mg_dvm_dex.c: memory kept for good, of a kind (DVM_META_*), counted (mg_dvm_stats.meta_bytes). What is freed again is not this. */
void *mg_dvm_meta_alloc_kind(size_t size, int kind);
/* The same given back (a DEX file's pool of class names once the file is viewed): not for the small names, which are kept. */
void mg_dvm_meta_free_kind(void *p, size_t size, int kind);
/* mg_dvm_class.c: a lazily registered DEX file viewed now: its classes' entries point at the file's own names again, and its pool goes. */
void mg_dvm_classes_viewed(mg_dvm_dex *d);
/* mg_dvm_dex.c: memory for what is kept of DEX files and classes, counted (mg_dvm_stats.meta_bytes). */
void *mg_dvm_meta_alloc(size_t size);
/* Memory of those given back uncounted (a class that failed to link): the heap's freed, a chunk's left as it is. NULL is nothing. */
void mg_dvm_meta_release(void *p);
/* Whether `p` is in one of the runtime's own chunks its tables are laid in (the census names them); how many there are, and of them in the smaller free stretches. */
bool mg_dvm_meta_chunk_at(const void *p);
u32 mg_dvm_meta_chunks(u32 *fitted);

/* ---------------------------------------------------------------- mg_dvm.c */

/* What `new String(...)` means, whichever java.lang there is. False when it threw. */
bool mg_dvm_string_init(const char *sig, const mg_jvalue *args, mg_jobj **out);

#endif /* MG_DVM_INTERNAL_H */
