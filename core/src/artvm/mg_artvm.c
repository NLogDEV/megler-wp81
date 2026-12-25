/*
 * Megler's Java API over Android's ART: handles for ART's objects, and ART's calls of Megler's C natives (mg_artvm.h).
 */
#include "../run/mg_run.h"
#include "mg_artvm.h"
#include "../../include/megler.h"

#include <stdlib.h>
#include <string.h>

#include <stdio.h>

#include "../bionic/mg_bionic.h"
#include "../bionic/mg_fd.h"
#include "../mg_core.h"
#include "../host/mg_host.h"
#include "../ld/mg_ld.h"
#include "../zip/mg_zip.h"
#include "../apk/mg_apk.h"
#include "mg_aot.h"

/* mg_libc_mem.c: the boot image's addresses held again after dex2oat's runtime (compile_app). */
void mg_mmap_hold_for_art_again(void);
/* mg_libc_mem.c: the boot image's addresses given back where ART is not chosen (mg_artvm_set_root). */
void mg_mmap_hold_for_art_drop(void);

#if MG_ARCH_ARM32

/* ---------------------------------------------------------------- JNI, by index (libnativehelper/include_jni/jni.h) */

typedef void *jref;

enum {
    J_FindClass = 6, J_GetSuperclass = 10, J_Throw = 13, J_ThrowNew = 14, J_ExceptionOccurred = 15, J_ExceptionDescribe = 16,
    J_ExceptionClear = 17, J_PushLocalFrame = 19, J_PopLocalFrame = 20, J_NewGlobalRef = 21, J_DeleteGlobalRef = 22,
    J_DeleteLocalRef = 23, J_IsSameObject = 24, J_NewLocalRef = 25, J_AllocObject = 27, J_NewObjectA = 30, J_GetObjectClass = 31,
    J_IsInstanceOf = 32, J_GetMethodID = 33, J_CallMethodA0 = 36, J_GetFieldID = 94, J_GetField0 = 95, J_SetField0 = 104,
    J_GetStaticMethodID = 113, J_CallStaticMethodA0 = 116, J_GetStaticFieldID = 144, J_GetStaticField0 = 145,
    J_SetStaticField0 = 154, J_NewString = 163, J_GetStringLength = 164, J_NewStringUTF = 167,
    J_GetStringUTFLength = 168, J_GetArrayLength = 171, J_NewObjectArray = 172, J_GetObjectArrayElement = 173,
    J_SetObjectArrayElement = 174, J_NewPrimArray0 = 175, J_GetPrimArrayRegion0 = 199, J_SetPrimArrayRegion0 = 207,
    J_RegisterNatives = 215, J_GetStringRegion = 220, J_GetStringUTFRegion = 221,
    J_GetPrimitiveArrayCritical = 222, J_ReleasePrimitiveArrayCritical = 223, J_NewWeakGlobalRef = 226, J_DeleteWeakGlobalRef = 227, J_ExceptionCheck = 228,
    J_NewDirectByteBuffer = 229, J_GetDirectBufferAddress = 230, J_GetDirectBufferCapacity = 231,
};
/* JNIInvokeInterface: the JavaVM's. */
enum { V_AttachCurrentThread = 4, V_DetachCurrentThread = 5, V_GetEnv = 6, V_AttachCurrentThreadAsDaemon = 7 };

/* The order JNI's typed families follow: Object, Boolean, Byte, Char, Short, Int, Long, Float, Double, Void. */
static int type_index(char t)
{
    switch (t) {
    case 'L': case '[': return 0;
    case 'Z': return 1; case 'B': return 2; case 'C': return 3; case 'S': return 4; case 'I': return 5;
    case 'J': return 6; case 'F': return 7; case 'D': return 8; default: return 9;
    }
}
static const char k_prims[] = "ZBCSIJFD";                 /* a primitive's index in the array families */
static int prim_index(char t) { const char *p = strchr(k_prims, t); return p && t ? (int)(p - k_prims) : -1; }
static int prim_size(char t)
{
    switch (t) { case 'Z': case 'B': return 1; case 'C': case 'S': return 2; case 'J': case 'D': return 8; default: return 4; }
}

#define FN(env, i) (((mg_addr *)*(mg_addr *)(env))[i])
#define VMFN(vm, i) (((mg_addr *)*(mg_addr *)(vm))[i])
/* Floats and doubles cross as their bits (softfp): every function below takes and returns words. */
typedef u32 (*f_w_e)(void *);
typedef jref (*f_r_es)(void *, const char *);
typedef jref (*f_r_er)(void *, jref);
typedef void (*f_v_pp)(void *, void *);
typedef void (*f_v_ii)(int, int);
typedef void (*f_v_er)(void *, jref);
typedef u32 (*f_w_err)(void *, jref, jref);
typedef jref (*f_r_errs)(void *, jref, const char *, const char *);
typedef u32 (*f_w_errs)(void *, jref, const char *);
typedef u32 (*f_w_erra)(void *, jref, jref, const void *);
typedef u64 (*f_d_erra)(void *, jref, jref, const void *);
typedef void (*f_v_erra)(void *, jref, jref, const void *);
typedef u32 (*f_w_err0)(void *, jref, jref);
typedef u64 (*f_d_err0)(void *, jref, jref);
typedef void (*f_v_errw)(void *, jref, jref, u32);
typedef void (*f_v_errd)(void *, jref, jref, u64);
typedef jref (*f_r_ew)(void *, u32);
typedef jref (*f_r_ewrr)(void *, u32, jref, jref);
typedef jref (*f_r_erra)(void *, jref, jref, const void *);
typedef jref (*f_r_erw)(void *, jref, u32);
typedef void (*f_v_erwr)(void *, jref, u32, jref);
typedef void (*f_v_erwwp)(void *, jref, u32, u32, void *);
typedef jref (*f_r_epw)(void *, const u16 *, u32);
typedef u32 (*f_w_erpw)(void *, jref, const void *, u32);
typedef u32 (*f_w_vpp)(void *, void **, void *);
typedef u32 (*f_w_vpw)(void *, void **, u32);
typedef jref (*f_r_epd)(void *, void *, u64);
typedef void *(*f_p_er)(void *, jref);
typedef u64 (*f_d_er)(void *, jref);
typedef void *(*f_p_erp)(void *, jref, u8 *);
typedef void (*f_v_erpw)(void *, jref, void *, u32);

/* ---------------------------------------------------------------- the layer's state */

/*
 * A handle's life: made with a global reference (strong), it keeps its object while it is used. A sweep (sweep(), when
 * many are strong) lets go of the strong reference of each not used for two sweeps and not in a root C keeps
 * (mg_artvm_add_root), keeping a weak one; used again, it is strong again; when ART has collected the object (the weak
 * reference cleared), the handle is freed. As the dvm collected what C held without a root, so does this.
 */
typedef struct art_obj {
    mg_jobj o;                     /* first: an mg_jobj * is an art_obj * */
    jref ref;                      /* the reference JNI calls are given: `strong` or `weak` */
    jref strong, weak;             /* a global reference while used; a weak global one once let go of */
    u32 used;                      /* the sweep count when last used */
    i32 hash;                      /* System.identityHashCode */
    struct art_obj *next;          /* in its bucket */
    char etype;                    /* an array's element type ('L' for objects), 0 otherwise */
    bool dirty;                    /* in the thread's list of arrays to write back */
    volatile i32 pins;             /* native calls running that used it (each thread's outermost call, once) */
} art_obj;

typedef struct art_native {
    mg_jhle_fn fn;
    char *cls, *name, *sig;
    char shorty[64];               /* return type first, then each parameter's ('L' for any reference) */
    bool is_static;
    mg_jclass *jc;
} art_native;

#define MG_ART_SLOTS 2048
#define BUCKETS 4096

static struct {
    bool on;
    void *vm;
    mg_lock lock;
    art_obj *buckets[BUCKETS];
    const mg_jhle **tables;
    int ntables;
    art_native natives[MG_ART_SLOTS];
    int nnatives;
    jref c_system, c_class, c_object;
    u32 sweeps;                              /* how many sweeps so far: a handle's `used` */
    int nstrong, nhandles, nweak;            /* handles holding a strong reference; all; those holding a weak one */
    u32 released_live;                       /* handles of live strings and arrays let go of, unused (sweep) */
    int sweep_handles;                       /* all handles past which the next sweep is made */
    bool sweeping;
    mg_jobj ***roots;                        /* slots C keeps objects in (mg_artvm_add_root) */
    int nroots;
    jref app_loader, m_load_class;           /* the app's PathClassLoader (AppRunner's), ClassLoader.loadClass */
    mg_addr set_app_loader;                  /* libart's MeglerSetAppLoader (tools/android9-art/patch-art.py), or 0 */
    mg_addr gc_totals;                       /* and its MeglerGcTotals, or 0 */
    mg_addr object_address;                  /* and its MeglerObjectAddress, or 0 */
    mg_addr throwable_loader;                /* and its MeglerThrowableLoader, or 0 */
    jref m_identity, m_get_name, m_get_declared_field, m_field_get_type, m_get_superclass_reflect;
    jref runtime, vmruntime, c_vmruntime, m_gc, m_run_finalization, m_register_native;  /* the collector asked (mg_artvm_gc) */
    jref m_get_declared_methods, m_method_name, m_method_modifiers, m_method_params, m_method_return, m_is_static_field;
} A = { .lock = MG_LOCK_NAMED("ART's handles lock") };

/* The app's shared libraries ahead of its APK on its class loader (mg_artvm_add_app_library): their guest paths joined by
   ':', as the class loader has them, and their host paths, one a line. */
static char *g_app_libraries, *g_app_library_hosts;

/* The driver's start, put off until ART is needed (mg_artvm_prepare). */
static struct {
    bool routed, starting, failed, app;
    char *apk;                         /* the app's APK, the first the driver adds once the app follows (its host path) */
    char *root;
    char **paths;                  /* guest paths of the class path, in order */
    int npaths;
    char *split_hosts[32], *split_names[32];   /* the app's splits on its class loader after its base (mg_artvm_note_split) */
    int nsplits;
} P;

static bool create_vm(void);

static MG_THREAD_LOCAL void *t_env;
static MG_THREAD_LOCAL art_obj **t_dirty;
static MG_THREAD_LOCAL int t_ndirty, t_dirty_cap;
/*
 * The handles the thread's native calls have used, pinned (strong) until its outermost call returns, when each no other
 * call has pinned and no root holds is let go of (weak): what C holds of an object is the call's, as the dvm's natives
 * held theirs, and an object only Java keeps is collected as Java lets go of it. A thread not in a native call (a
 * driver's) pins nothing: what it uses is let go of by a sweep, two sweeps after its last use.
 */
static MG_THREAD_LOCAL art_obj **t_pins;
static MG_THREAD_LOCAL int t_npins, t_pins_cap, t_depth;
static void pin(art_obj *a);

bool mg_artvm_on(void) { return A.on; }

/*
 * The thread's JNIEnv as ART has it now, NULL when ART has no thread here. t_env is only a hint:
 * native code may detach a thread from ART itself (DetachCurrentThread, or a Java thread's end)
 * and attach it again later, and ART then frees the old env, its local reference table with it.
 * TikTok Lite's native thread pools do just that; a t_env kept past it wrote into freed memory
 * (IndirectReferenceTable::Add). ART's GetEnv is a read of the thread's slot, cheap enough to ask
 * each time.
 */
static void *live_env(void)
{
    void *env = NULL;
    if (!A.vm) return t_env;
    if (MG_GFN(f_w_vpw, VMFN(A.vm, V_GetEnv))(A.vm, &env, 0x00010006) != 0) env = NULL;
    t_env = env;
    return env;
}

void *mg_artvm_env(void)
{
    void *env = NULL;
    if (live_env()) return t_env;
    if (!A.vm && P.routed && !P.starting && !P.failed) create_vm();
    if (live_env()) return t_env;
    if (!A.vm) return NULL;
    if (MG_GFN(f_w_vpw, VMFN(A.vm, V_GetEnv))(A.vm, &env, 0x00010006) != 0 || !env) {
        env = NULL;
        if (MG_GFN(f_w_vpp, VMFN(A.vm, V_AttachCurrentThread))(A.vm, &env, NULL) != 0) return NULL;
    }
    t_env = env;
    return env;
}

/* ---------------------------------------------------------------- small JNI helpers */

static bool exc(void *env) { return (MG_GFN(f_w_e, FN(env, J_ExceptionCheck))(env) & 0xFF) != 0; }
static void exc_clear(void *env) { MG_GFN(f_w_e, FN(env, J_ExceptionClear))(env); }
static void del_local(void *env, jref r) { if (r) MG_GFN(f_v_er, FN(env, J_DeleteLocalRef))(env, r); }
static jref new_global(void *env, jref r) { return r ? MG_GFN(f_r_er, FN(env, J_NewGlobalRef))(env, r) : NULL; }
static jref new_local(void *env, jref r) { return r ? MG_GFN(f_r_er, FN(env, J_NewLocalRef))(env, r) : NULL; }
static bool same(void *env, jref a, jref b) { return (MG_GFN(f_w_err, FN(env, J_IsSameObject))(env, a, b) & 0xFF) != 0; }

/* A class by its JNI name ("java/lang/String"), a local reference; NULL (nothing pending) when there is none. */
static u64 call_a(void *env, jref self, jref method, char ret, const void *args, bool is_static);

/*
 * A class by its name (a/b/C): FindClass, which from C finds the boot and system class loaders' (libcore, the framework),
 * then the app's loader (mg_artvm_set_app_loader), as Megler's runtime has one namespace for all.
 */
static jref find_class(void *env, const char *name)
{
    jref c = MG_GFN(f_r_es, FN(env, J_FindClass))(env, name);
    if (exc(env)) exc_clear(env);
    if (c || !A.app_loader || !A.m_load_class || name[0] == '[') return c;
    {
        char *dots = mg_strdup(name), *d;
        jref s;
        u64 arg;
        for (d = dots; *d; d++) if (*d == '/') *d = '.';
        s = MG_GFN(f_r_es, FN(env, J_NewStringUTF))(env, dots);
        free(dots);
        arg = (u64)(mg_addr)s;
        c = (jref)(mg_addr)call_a(env, A.app_loader, A.m_load_class, 'L', &arg, false);
        del_local(env, s);
        if (exc(env)) { exc_clear(env); c = NULL; }
    }
    return c;
}

static u64 call_a(void *env, jref self, jref method, char ret, const void *args, bool is_static)
{
    int base = is_static ? J_CallStaticMethodA0 : J_CallMethodA0, i = base + 3 * type_index(ret);
    switch (ret) {
    case 'V': MG_GFN(f_v_erra, FN(env, i))(env, self, method, args); return 0;
    case 'J': case 'D': return MG_GFN(f_d_erra, FN(env, i))(env, self, method, args);
    default: return MG_GFN(f_w_erra, FN(env, i))(env, self, method, args);
    }
}

/* A Java string's modified UTF-8, malloc'd. */
static char *string_chars(void *env, jref s)
{
    u32 len = MG_GFN(f_w_err0, FN(env, J_GetStringLength))(env, s, NULL);
    u32 bytes = MG_GFN(f_w_err0, FN(env, J_GetStringUTFLength))(env, s, NULL);
    char *out = (char *)malloc(bytes + 1);
    MG_GFN(f_v_erwwp, FN(env, J_GetStringUTFRegion))(env, s, 0, len, out);
    out[bytes] = 0;
    return out;
}

/* A class's JNI name ("java/lang/String", "[I", "[Ljava/lang/String;"), malloc'd. */
static char *class_name_of(void *env, jref cls)
{
    jref s = (jref)(mg_addr)call_a(env, cls, A.m_get_name, 'L', NULL, false);
    char *n, *p;
    if (!s) { exc_clear(env); return mg_strdup("?"); }
    n = string_chars(env, s);
    del_local(env, s);
    for (p = n; *p; p++) if (*p == '.') *p = '/';
    return n;
}

/* A java.lang.Class's descriptor ("I", "Ljava/lang/String;", "[I"), malloc'd. */
static char *descriptor_of(void *env, jref cls)
{
    char *n = class_name_of(env, cls), *d;
    static const char *const prims[][2] = { { "int", "I" }, { "long", "J" }, { "boolean", "Z" }, { "byte", "B" }, { "char", "C" },
                                            { "short", "S" }, { "float", "F" }, { "double", "D" }, { "void", "V" } };
    size_t i;
    for (i = 0; i < MG_COUNT(prims); i++) if (!strcmp(n, prims[i][0])) { free(n); return mg_strdup(prims[i][1]); }
    if (n[0] == '[') return n;
    d = mg_sprintf("L%s;", n);
    free(n);
    return d;
}

/* ---------------------------------------------------------------- handles */

static void dirty(art_obj *a)
{
    if (a->dirty) return;
    if (t_ndirty == t_dirty_cap) {
        t_dirty_cap = t_dirty_cap ? t_dirty_cap * 2 : 64;
        t_dirty = (art_obj **)realloc(t_dirty, sizeof(*t_dirty) * (size_t)t_dirty_cap);
    }
    a->dirty = true;
    t_dirty[t_ndirty++] = a;
}

/* The array's elements read into its handle's copy, and the handle marked to be written back. */
/*
 * A Java array's copy for a native that found no memory: the copy left empty, counted and said (t_copy_fails, t_copy_failed),
 * and bridge throws OutOfMemoryError to the caller as the native returns -- the native not run at all where an argument's
 * copy failed -- as an Android app's runtime does where it cannot get an array for JNI. Not thrown here: the JNI calls that
 * follow (the next arguments' handles, a sweep, the write-backs) may not run with an exception pending.
 * Before, the copy's NULL went to GetPrimitiveArrayRegion as its buffer and ART ended the app: "JNI DETECTED ERROR IN
 * APPLICATION: buf == null ... from int megler.Audio.trackWriteBytes" (Facebook's ExoPlayer on 0.1.0.951, its addresses
 * short: the largest free stretch 8-35 MB for ten minutes).
 */
static MG_THREAD_LOCAL u32 t_copy_fails;
static MG_THREAD_LOCAL char t_copy_failed[160];

static void array_copy_failed(art_obj *a, u32 len, int esz)
{
    static volatile i32 said;
    snprintf(t_copy_failed, sizeof(t_copy_failed), "Megler could not copy a Java array of %u elements (%u KB) for a native method: out of memory",
             (unsigned)len, (unsigned)(((u64)len * (u64)esz) >> 10));
    t_copy_fails++;
    if (mg_atomic_add(&said, 1) <= 10) mg_warn("art: %s; OutOfMemoryError thrown to its caller", t_copy_failed);
    if (a->etype == 'L') {
        free(a->o.u.oarr.v);
        a->o.u.oarr.v = NULL;
        a->o.u.oarr.len = 0;
    } else {
        free(a->o.u.arr.data);
        a->o.u.arr.data = NULL;
        a->o.u.arr.len = 0;
    }
}

static void array_read(void *env, art_obj *a)
{
    u32 len = MG_GFN(f_w_err0, FN(env, J_GetArrayLength))(env, a->ref, NULL), i;
    if (a->etype == 'L') {
        if (a->o.u.oarr.len != len || !a->o.u.oarr.v) {
            mg_jobj **v = (mg_jobj **)realloc(a->o.u.oarr.v, sizeof(mg_jobj *) * (len ? len : 1));
            if (!v) {
                array_copy_failed(a, len, (int)sizeof(mg_jobj *));
                return;
            }
            a->o.u.oarr.v = v;
            a->o.u.oarr.len = len;
        }
        for (i = 0; i < len; i++) {
            jref e = MG_GFN(f_r_erw, FN(env, J_GetObjectArrayElement))(env, a->ref, i);
            a->o.u.oarr.v[i] = mg_artvm_handle(e);
            del_local(env, e);
        }
    } else {
        int esz = prim_size(a->etype);
        if (a->o.u.arr.len != len || !a->o.u.arr.data) {
            void *data = calloc(len ? len : 1, (size_t)esz);
            if (!data) {
                array_copy_failed(a, len, esz);
                return;
            }
            free(a->o.u.arr.data);
            a->o.u.arr.data = data;
            a->o.u.arr.len = len;
        }
        a->o.u.arr.esz = (u8)esz;
        a->o.u.arr.etype = a->etype;
        if (len) MG_GFN(f_v_erwwp, FN(env, J_GetPrimArrayRegion0 + prim_index(a->etype)))(env, a->ref, 0, len, a->o.u.arr.data);
    }
    dirty(a);
}

static void array_write(void *env, art_obj *a)
{
    u32 i;
    if (a->etype == 'L') {
        for (i = 0; i < a->o.u.oarr.len; i++)
            MG_GFN(f_v_erwr, FN(env, J_SetObjectArrayElement))(env, a->ref, i, a->o.u.oarr.v[i] ? ((art_obj *)a->o.u.oarr.v[i])->ref : NULL);
    } else if (a->o.u.arr.len) {
        MG_GFN(f_v_erwwp, FN(env, J_SetPrimArrayRegion0 + prim_index(a->etype)))(env, a->ref, 0, a->o.u.arr.len, a->o.u.arr.data);
    }
}

/* Written back, and kept in the list: what C called may change them, and they are read again after (reread). */
void mg_artvm_flush(void)
{
    void *env = mg_artvm_env();
    int i;
    if (!env) return;
    for (i = 0; i < t_ndirty; i++) array_write(env, t_dirty[i]);
}

/* Written back and out of the list: a native's end. */
static void flush_and_forget(void *env)
{
    int i;
    for (i = 0; i < t_ndirty; i++) {
        array_write(env, t_dirty[i]);
        t_dirty[i]->dirty = false;
    }
    t_ndirty = 0;
}

/* After C called into Java, which may have changed them: the arrays C is looking at read again. */
static void reread(void *env)
{
    int n = t_ndirty, i;
    art_obj **list;
    if (!n) return;
    list = (art_obj **)malloc(sizeof(*list) * (size_t)n);
    memcpy(list, t_dirty, sizeof(*list) * (size_t)n);
    for (i = 0; i < n; i++) list[i]->dirty = false;
    t_ndirty = 0;
    for (i = 0; i < n; i++) array_read(env, list[i]);
    free(list);
}

static i32 identity(void *env, jref r)
{
    const u64 arg = (u64)(mg_addr)r;
    return (i32)call_a(env, A.c_system, A.m_identity, 'I', &arg, true);
}

#define SWEEP_AT 4096           /* strong handles past which a sweep is made (ART allows 51200 global references) */
#define WEAK_BUDGET 16384       /* handles past which a sweep is made at the latest (ART allows 51200 weak global references) */

/*
 * The handle used, the lock held: pinned, and strong again if it had been let go of (its object still there). The pin and
 * the look at `strong` are one step under the lock, as the sweep's and unpin_all's look at `pins` and their letting go
 * are. Pinned first and looked at outside the lock, a handle another thread's native let go of as it ended -- its pin
 * counted down to none just before this one's, its global reference deleted after this thread had read `strong` as still
 * set -- went on with the deleted reference, and ART ended the app over the next JNI call with it: "JNI ERROR (app bug):
 * accessed deleted Global" (Facebook on 0.1.0.949, after five minutes, megler.Native.threadNiceGet of a Thread that
 * Process.getThreadPriority is asked about from Facebook's pool threads). (Outside a native -- a thread of Megler's own --
 * nothing is pinned, as before.)
 */
static void touch_locked(void *env, art_obj *a)
{
    a->used = A.sweeps;
    pin(a);
    if (!a->strong && a->weak) {
        jref r = new_global(env, a->weak);       /* NULL where the object is gone */
        if (r) {
            a->strong = a->ref = r;
            A.nstrong++;
        }
    }
}

static void touch(void *env, art_obj *a)
{
    mg_lock_acquire(&A.lock);
    touch_locked(env, a);
    mg_lock_release(&A.lock);
}

/* A handle let go of (weak), the lock held: what readers outside it take is the weak reference before the strong one goes. */
static void let_go_locked(void *env, art_obj *a)
{
    jref strong = a->strong;
    if (!a->weak && (a->weak = MG_GFN(f_r_er, FN(env, J_NewWeakGlobalRef))(env, strong)) != NULL) A.nweak++;
    a->strong = NULL;
    a->ref = a->weak;
    MG_GFN(f_v_er, FN(env, J_DeleteGlobalRef))(env, strong);
    A.nstrong--;
}

static void pin(art_obj *a)
{
    int i, from;
    if (!t_depth) return;
    /* (Once a call: the last few looked at, where a native's repeated uses of one object are.) */
    from = t_npins > 8 ? t_npins - 8 : 0;
    for (i = t_npins - 1; i >= from; i--) if (t_pins[i] == a) return;
    if (t_npins == t_pins_cap) {
        t_pins_cap = t_pins_cap ? t_pins_cap * 2 : 64;
        t_pins = (art_obj **)realloc(t_pins, sizeof(*t_pins) * (size_t)t_pins_cap);
    }
    t_pins[t_npins++] = a;
    mg_atomic_add(&a->pins, 1);
}

static bool in_root(const art_obj *a);

/* The outermost native call's end: its handles let go of (weak), save those another call pinned or a root holds. */
static void unpin_all(void *env)
{
    int i;
    if (!t_npins) return;
    mg_lock_acquire(&A.lock);
    for (i = 0; i < t_npins; i++) {
        art_obj *a = t_pins[i];
        if (mg_atomic_add(&a->pins, -1) > 0 || !a->strong || a->dirty || in_root(a)) continue;
        let_go_locked(env, a);
    }
    mg_lock_release(&A.lock);
    t_npins = 0;
}

static void free_handle(art_obj *a)
{
    if (a->o.kind == MG_J_STRING) { free(a->o.u.str.utf8); free(a->o.u.str.u16); }
    else if (a->etype == 'L') free(a->o.u.oarr.v);
    else if (a->etype) free(a->o.u.arr.data);
    free(a);
}

static bool in_root(const art_obj *a)
{
    int i;
    for (i = 0; i < A.nroots; i++) if (*A.roots[i] == &a->o) return true;
    return false;
}

/*
 * Lets go of the strong references of the handles not used for two sweeps (each keeps a weak one) and frees those whose
 * object ART has collected. On the thread that made a handle past SWEEP_AT; handles any thread is using now were used
 * this sweep or the last, and are kept.
 *
 * And frees the handles of strings and arrays not used for RELEASE_SWEEPS sweeps though their objects live: a handle
 * holds a weak global reference while its object lives, ART allows 51200 of them, and the strings a text's natives
 * measured once, the arrays a drawing call was handed once, stay alive in the app's views for as long as it shows them.
 * Spotify on 0.1.0.937 ended in "weak global reference table overflow (max=51200)" after five minutes of playback, 14965
 * of them strings and 7209 arrays. A string's or an array's handle holds copies of what it read, and is made again (read
 * again) when the object comes to a native again; a plain object's handle is kept, as C code may hold it unreferenced
 * (jni/mg_jni.c, mg_jni_unref), and so is anything a root holds or a running native uses.
 */
#define RELEASE_SWEEPS 4

static void sweep(void *env)
{
    int b, demoted = 0, freed = 0, released = 0;
    mg_lock_acquire(&A.lock);
    if (A.sweeping) { mg_lock_release(&A.lock); return; }
    A.sweeping = true;
    A.sweeps++;
    for (b = 0; b < BUCKETS; b++) {
        art_obj **link = &A.buckets[b], *a;
        while ((a = *link) != NULL) {
            if (a->strong && !a->pins && A.sweeps - a->used >= 2 && !a->dirty && !in_root(a)) {
                let_go_locked(env, a);
                demoted++;
            } else if (!a->strong && !a->pins && a->weak &&
                       (same(env, a->weak, NULL) ||
                        (A.sweeps - a->used >= RELEASE_SWEEPS && !a->dirty &&
                         (a->o.kind == MG_J_STRING || a->o.kind == MG_J_PRIM_ARRAY || a->o.kind == MG_J_OBJ_ARRAY) && !in_root(a)))) {
                if (A.sweeps - a->used >= RELEASE_SWEEPS && !same(env, a->weak, NULL)) released++;
                else freed++;
                MG_GFN(f_v_er, FN(env, J_DeleteWeakGlobalRef))(env, a->weak);
                A.nweak--;
                *link = a->next;
                A.nhandles--;
                free_handle(a);
                continue;
            }
            link = &a->next;
        }
    }
    A.sweeping = false;
    mg_lock_release(&A.lock);
    A.released_live += (u32)released;
    {
        /* (The first sweeps said, and the first that let unused ones go, then one in fifty: the handles' count is what ART's weak global table holds.) */
        static u32 said, said_released;
        if (said++ < 4 || said % 50 == 0 || (released && said_released++ < 4))
            mg_info("art: handles swept (%u): %d let go of, %d freed (objects collected), %d unused strings and arrays freed; %d of %d strong, "
                    "%d weak global references", (unsigned)A.sweeps, demoted, freed, released, A.nstrong, A.nhandles, A.nweak);
    }
}

void mg_artvm_add_root(mg_jobj **slot)
{
    mg_lock_acquire(&A.lock);
    A.roots = (mg_jobj ***)realloc(A.roots, sizeof(*A.roots) * (size_t)(A.nroots + 1));
    A.roots[A.nroots++] = slot;
    mg_lock_release(&A.lock);
}

/*
 * What a Java thread's stack gets beyond what it asks for: 768 KB, not ART's 1 MB (create_vm). The deepest of Facebook's,
 * TikTok Lite's and Spotify's Java threads went 100 KB on 0.1.0.939; the natives test's deep-callbacks -- native code and
 * Java calling each other 150 levels deep, as Meta's FlexLayout measures a layout -- takes 3008 bytes a level under ART
 * (ART's own frames: the interpreter's, JNI's), 451 KB, and ended in StackOverflowError at 384 KB ("stack size 412KB").
 * 768 KB is that and two thirds again. The flag art-stack-kb-<N> (64 to 1024), or art-stack-1m.
 */
#define STACK_EXTRA_KB 768u
static void stack_kb_flag(const char *rest, void *user)
{
    const int n = atoi(rest);
    if (n >= 64 && n <= 1024) *(u32 *)user = (u32)n;
}

mg_jobj *mg_artvm_handle(void *ref)
{
    void *env = mg_artvm_env();
    art_obj *a;
    jref cls;
    char *name;
    i32 h;
    if (!ref || !env) return NULL;
    h = identity(env, ref);
    mg_lock_acquire(&A.lock);
    for (a = A.buckets[(u32)h % BUCKETS]; a; a = a->next)
        if (a->hash == h && same(env, a->ref, ref)) break;
    /* (Found and pinned in one step: a sweep between the two could free it, or let it go.) */
    if (a) touch_locked(env, a);
    mg_lock_release(&A.lock);
    if (a) {
        if (a->etype) array_read(env, a);
        return &a->o;
    }
    a = (art_obj *)calloc(1, sizeof(*a));
    a->ref = a->strong = new_global(env, ref);
    a->used = A.sweeps;
    a->hash = h;
    pin(a);
    a->o.refs = 1;
    a->o.permanent = true;
    cls = MG_GFN(f_r_er, FN(env, J_GetObjectClass))(env, ref);
    name = class_name_of(env, cls);
    del_local(env, cls);
    if (!strcmp(name, "java/lang/Class")) {
        char *own = class_name_of(env, ref);
        a->o.kind = MG_J_CLASS;
        a->o.u.klass.jc = mg_jni_class(own, NULL);
        free(own);
    } else if (!strcmp(name, "java/lang/String")) {
        u32 len = MG_GFN(f_w_err0, FN(env, J_GetStringLength))(env, ref, NULL);
        a->o.kind = MG_J_STRING;
        a->o.u.str.utf8 = string_chars(env, ref);
        a->o.u.str.u16 = (u16 *)malloc(sizeof(u16) * (len + 1));
        MG_GFN(f_v_erwwp, FN(env, J_GetStringRegion))(env, ref, 0, len, a->o.u.str.u16);
        a->o.u.str.u16[len] = 0;
        a->o.u.str.len16 = (i32)len;
    } else if (name[0] == '[') {
        a->etype = name[1] == 'L' || name[1] == '[' ? 'L' : name[1];
        a->o.kind = a->etype == 'L' ? MG_J_OBJ_ARRAY : MG_J_PRIM_ARRAY;
    } else {
        a->o.kind = MG_J_OBJECT;
    }
    a->o.cls = mg_jni_class(name, NULL);
    free(name);
    mg_lock_acquire(&A.lock);
    a->next = A.buckets[(u32)h % BUCKETS];
    A.buckets[(u32)h % BUCKETS] = a;
    A.nstrong++;
    A.nhandles++;
    mg_lock_release(&A.lock);
    if (a->etype) array_read(env, a);
    if ((A.nstrong > SWEEP_AT || A.nhandles > A.sweep_handles) && !A.sweeping) {
        sweep(env);
        /*
         * Next when the handles have doubled, weak ones too: each holds a weak global reference, of which ART allows 51200 --
         * but never past WEAK_BUDGET (then a thousand more at a time): doubled from 25000, the next sweep came at 50000 and
         * the table filled before it (Spotify, 0.1.0.937), most of it the weak references of objects ART had collected.
         */
        A.sweep_handles = A.nhandles * 2 > SWEEP_AT ? A.nhandles * 2 : SWEEP_AT;
        if (A.sweep_handles > WEAK_BUDGET) A.sweep_handles = A.nhandles + 1024 > WEAK_BUDGET ? A.nhandles + 1024 : WEAK_BUDGET;
    }
    return &a->o;
}

void *mg_artvm_ref(const mg_jobj *o)
{
    art_obj *a = (art_obj *)o;
    void *env;
    if (!a) return NULL;
    if (!a->strong && (env = mg_artvm_env()) != NULL) touch(env, a);
    else a->used = A.sweeps;
    return a->ref;
}

/* A local reference's handle, the local reference let go of. */
static mg_jobj *handle_local(void *env, jref r)
{
    mg_jobj *o = mg_artvm_handle(r);
    del_local(env, r);
    return o;
}

/* ---------------------------------------------------------------- values */

static u64 to_jvalue(char t, mg_jvalue v)
{
    switch (t) {
    case 'Z': return v.z; case 'B': return (u64)(i64)v.b; case 'C': return v.c; case 'S': return (u64)(i64)v.s;
    case 'I': return (u64)(i64)v.i; case 'J': return (u64)v.j;
    case 'F': { u32 b; memcpy(&b, &v.f, 4); return b; }
    case 'D': { u64 b; memcpy(&b, &v.d, 8); return b; }
    default: return (u64)(mg_addr)mg_artvm_ref(v.l);
    }
}

static mg_jvalue from_word(void *env, char t, u64 w, bool local)
{
    mg_jvalue v;
    memset(&v, 0, sizeof(v));
    switch (t) {
    case 'Z': v.z = (u8)w; break; case 'B': v.b = (i8)w; break; case 'C': v.c = (u16)w; break; case 'S': v.s = (i16)w; break;
    case 'I': v.i = (i32)w; break; case 'J': v.j = (i64)w; break;
    case 'F': { u32 b = (u32)w; memcpy(&v.f, &b, 4); break; }
    case 'D': memcpy(&v.d, &w, 8); break;
    case 'V': break;
    default: v.l = local ? handle_local(env, (jref)(mg_addr)w) : mg_artvm_handle((jref)(mg_addr)w); break;
    }
    return v;
}

/* A method signature's parameter types and return type, as shorty characters; false when it is not one. */
static bool shorty_of(const char *sig, char *out, size_t n)
{
    const char *p = sig;
    size_t k = 1;
    if (!p || *p++ != '(') return false;
    while (*p && *p != ')') {
        char t = *p;
        if (k + 1 >= n) return false;
        while (*p == '[') p++;
        if (*p == 'L') { p = strchr(p, ';'); if (!p) return false; }
        p++;
        out[k++] = t == '[' ? 'L' : t;
    }
    if (*p != ')') return false;
    out[0] = p[1] == '[' ? 'L' : p[1];
    out[k] = 0;
    return true;
}

static u64 *args_of(const char *sig, const mg_jvalue *args, u64 *buf, int cap)
{
    char sh[64];
    int i;
    if (!shorty_of(sig, sh, sizeof(sh))) return buf;
    for (i = 1; sh[i] && i - 1 < cap; i++) buf[i - 1] = to_jvalue(sh[i], args[i - 1]);
    return buf;
}

/* ---------------------------------------------------------------- calls from C */

static bool after_call(void *env)
{
    reread(env);
    return !exc(env);
}

bool mg_artvm_call_static(const char *cls, const char *name, const char *sig, const mg_jvalue *args, mg_jvalue *ret)
{
    void *env = mg_artvm_env();
    jref c, m;
    u64 buf[32], w;
    char sh[64];
    if (!env || !shorty_of(sig, sh, sizeof(sh))) return false;
    if (!(c = find_class(env, cls))) return mg_artvm_throw_msg("java/lang/NoClassDefFoundError", cls), false;
    m = MG_GFN(f_r_errs, FN(env, J_GetStaticMethodID))(env, c, name, sig);
    if (!m) { del_local(env, c); return false; }
    mg_artvm_flush();
    w = call_a(env, c, m, sh[0], args_of(sig, args, buf, 32), true);
    del_local(env, c);
    if (!after_call(env)) return false;
    if (ret) *ret = from_word(env, sh[0], w, true);
    return true;
}

bool mg_artvm_call_virtual(mg_jobj *self, const char *name, const char *sig, const mg_jvalue *args, mg_jvalue *ret)
{
    void *env = mg_artvm_env();
    jref c, m;
    u64 buf[32], w;
    char sh[64];
    if (!env || !self || !shorty_of(sig, sh, sizeof(sh))) return false;
    c = MG_GFN(f_r_er, FN(env, J_GetObjectClass))(env, mg_artvm_ref(self));
    m = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c, name, sig);
    del_local(env, c);
    if (!m) return false;
    mg_artvm_flush();
    w = call_a(env, mg_artvm_ref(self), m, sh[0], args_of(sig, args, buf, 32), false);
    if (!after_call(env)) return false;
    if (ret) *ret = from_word(env, sh[0], w, true);
    return true;
}

mg_jobj *mg_artvm_new(const char *cls, const char *ctor_sig, const mg_jvalue *args)
{
    void *env = mg_artvm_env();
    jref c, m, o;
    u64 buf[32];
    if (!env || !(c = find_class(env, cls))) return NULL;
    m = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c, "<init>", ctor_sig ? ctor_sig : "()V");
    if (!m) { del_local(env, c); return NULL; }
    mg_artvm_flush();
    o = MG_GFN(f_r_erra, FN(env, J_NewObjectA))(env, c, m, args_of(ctor_sig ? ctor_sig : "()V", args, buf, 32));
    del_local(env, c);
    if (!after_call(env)) return NULL;
    return handle_local(env, o);
}

mg_jobj *mg_artvm_class_object(const char *cls)
{
    void *env = mg_artvm_env();
    jref c;
    if (!env || !(c = find_class(env, cls))) return NULL;
    return handle_local(env, c);
}

const char *mg_artvm_class_name(const mg_jobj *o) { return mg_jni_class_name(o); }

bool mg_artvm_instance_of(mg_jobj *o, const char *cls)
{
    void *env = mg_artvm_env();
    jref c;
    bool r;
    if (!env || !o || !(c = find_class(env, cls))) return false;
    r = (MG_GFN(f_w_err, FN(env, J_IsInstanceOf))(env, mg_artvm_ref(o), c) & 0xFF) != 0;
    del_local(env, c);
    return r;
}

mg_jobj *mg_artvm_new_string(const char *utf8)
{
    void *env = mg_artvm_env();
    if (!env || !utf8) return NULL;
    return handle_local(env, MG_GFN(f_r_es, FN(env, J_NewStringUTF))(env, utf8));
}

mg_jobj *mg_artvm_new_string_utf16(const u16 *chars, i32 len)
{
    void *env = mg_artvm_env();
    if (!env) return NULL;
    return handle_local(env, MG_GFN(f_r_epw, FN(env, J_NewString))(env, chars, (u32)len));
}

const u16 *mg_artvm_string_utf16(mg_jobj *s, i32 *len)
{
    if (!s || s->kind != MG_J_STRING) { if (len) *len = 0; return NULL; }
    if (len) *len = s->u.str.len16;
    return s->u.str.u16;
}

const char *mg_artvm_string_utf8(mg_jobj *s) { return s && s->kind == MG_J_STRING ? s->u.str.utf8 : NULL; }

void *mg_artvm_vm(void) { return A.vm; }

/* A thread of the host's (a driver's render thread) as one of the app's, named, a daemon or not (JavaVMAttachArgs). */
bool mg_artvm_attach(const char *name, bool daemon)
{
    struct { i32 version; const char *name; jref group; } args;
    void *env = NULL;
    if (live_env()) return true;
    if (!A.vm && P.routed && !P.starting && !P.failed) create_vm();
    if (!A.vm) return false;
    if (live_env()) return true;
    args.version = 0x00010006;
    args.name = name;
    args.group = NULL;
    if (MG_GFN(f_w_vpp, VMFN(A.vm, daemon ? V_AttachCurrentThreadAsDaemon : V_AttachCurrentThread))(A.vm, &env, &args) != 0 || !env) return false;
    t_env = env;
    return true;
}

/* The thread's end as one of the app's: what it threw and nothing caught said, as the dvm's detach does, then detached. */
void mg_artvm_detach(void)
{
    void *env = live_env();
    if (!env || !A.vm) return;
    if (exc(env)) MG_GFN(f_w_e, FN(env, J_ExceptionDescribe))(env);
    MG_GFN(f_w_e, FN(env, J_ExceptionClear))(env);
    unpin_all(env);
    MG_GFN(u32 (*)(void *), VMFN(A.vm, V_DetachCurrentThread))(A.vm);
    t_env = NULL;
}

/* ART's own counts of its collections and the time they took (VMDebug.getRuntimeStat, milliseconds there). */
/*
 * Around ART's opening of a class loader's native library (OpenNativeLibrary, tools/android9-art/stubs.cc): the linker's
 * scope of the process that loader is of (megler.Processes; a loader the scope's code made below its own is that
 * scope's too), so that another of the app's processes has copies of its libraries of its own, as Megler's runtime has
 * them (Runtime.nativeLoad, dvm/mg_dvm_jvm.c). Called by guest code: pointers and ints alone.
 */
int mg_dvm_loader_scope(mg_jobj *loader);
int mg_dvm_library_scope(int scope);
static int library_scope_enter(void *env, void *loader)
{
    mg_jobj *o = loader ? mg_artvm_handle(loader) : NULL;
    int scope = 0, depth;
    (void)env;
    for (depth = 0; o && depth < 8; depth++) {
        mg_jvalue r;
        if ((scope = mg_dvm_library_scope(mg_dvm_loader_scope(o))) > 0) break;
        r.l = NULL;
        if (!mg_artvm_call_virtual(o, "getParent", "()Ljava/lang/ClassLoader;", NULL, &r)) {
            mg_artvm_clear_pending();
            break;
        }
        o = r.l;
    }
    return mg_ld_set_scope(scope > 0 ? scope : 0);
}
static void library_scope_leave(int previous) { mg_ld_set_scope(previous); }

/*
 * The linker's scope around every native method's call (ART's JniMethodStart and its end: tools/android9-art/patch-art.py,
 * "jniscope"), by the loader of the method's class, as Megler's runtime sets it (dvm/mg_dvm_interp.c): a scope loader's
 * object (its address; the collector never moves one) is known from openApk under ART (mg_artvm_note_scope_loader), any
 * other is the app's own, scope 0. The scope before is kept on a stack of the thread's own for the call's end.
 */
#define SCOPED_LOADERS 32
static void *g_scope_loader[SCOPED_LOADERS];  /* by scope: its loader's object, as ART has it */
static MG_THREAD_LOCAL int t_scope_stack[64];
static MG_THREAD_LOCAL int t_scope_depth;
/* The loader of the outermost frame of an exception's backtrace that is an app's or a service's code (MeglerThrowableLoader),
   or NULL: none such, or libcore has dropped the backtrace. */
mg_jobj *mg_artvm_throwable_loader(mg_jobj *t)
{
    void *env = mg_artvm_env();
    if (!env || !t || !A.throwable_loader) return NULL;
    return mg_artvm_handle(MG_GFN(f_r_er, A.throwable_loader)(env, mg_artvm_ref(t)));
}

void mg_artvm_note_scope_loader(mg_jobj *loader, int scope)
{
    void *env = mg_artvm_env();
    if (scope <= 0 || scope >= SCOPED_LOADERS || !env || !A.object_address || !loader) return;
    g_scope_loader[scope] = MG_GFN(f_p_er, A.object_address)(env, mg_artvm_ref(loader));
}
static void native_scope_enter(void *loader)
{
    int scope = 0, i, previous;
    if (loader)
        for (i = 1; i < SCOPED_LOADERS; i++)
            if (g_scope_loader[i] == loader) { scope = i; break; }
    previous = mg_ld_set_scope(scope);
    if (t_scope_depth < (int)MG_COUNT(t_scope_stack)) t_scope_stack[t_scope_depth] = previous;
    t_scope_depth++;
}
static void native_scope_leave(void)
{
    if (t_scope_depth <= 0) return;
    t_scope_depth--;
    if (t_scope_depth < (int)MG_COUNT(t_scope_stack)) mg_ld_set_scope(t_scope_stack[t_scope_depth]);
}

/*
 * What Megler's natives ask of a collector, asked of ART's when it runs the app (dvm/mg_dvm_gc.c routes here): a
 * collection (Runtime.gc), finalization (VMRuntime.runFinalization), and native memory made that counts toward the next
 * collection (VMRuntime.registerNativeAllocation, as a Bitmap's NativeAllocationRegistry tells Android's). Megler's own
 * collector was asked before, which does not run under ART: Facebook on 0.1.0.937 had 113 bitmaps of 46 MB when one more
 * found no room, "not collected: the runtime is not running" twenty times, and ended out of memory at 1485 MB.
 *
 * Only on a thread ART has (attached): a thread of the layer's own that ART does not know is not attached for it (one
 * attached and ended without a detach is ART's abort). Native memory counted on such a thread waits for the next count
 * on one of ART's, and is said to ART a megabyte at a time: its watermark is 16 MB (-XX:HeapMaxFree).
 */
static volatile i32 g_native_pending;

static bool collector_ready(void *env)
{
    jref c, o;
    if (A.m_gc && A.m_register_native && A.m_run_finalization) return true;
    mg_lock_acquire(&A.lock);
    if (!A.m_gc) {
        c = find_class(env, "java/lang/Runtime");
        if (c) {
            jref get = MG_GFN(f_r_errs, FN(env, J_GetStaticMethodID))(env, c, "getRuntime", "()Ljava/lang/Runtime;");
            o = get ? (jref)(mg_addr)call_a(env, c, get, 'L', NULL, true) : NULL;
            if (exc(env)) { exc_clear(env); o = NULL; }
            A.runtime = new_global(env, o);
            del_local(env, o);
            A.m_gc = A.runtime ? MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c, "gc", "()V") : NULL;
            del_local(env, c);
        }
        c = find_class(env, "dalvik/system/VMRuntime");
        if (c) {
            jref get = MG_GFN(f_r_errs, FN(env, J_GetStaticMethodID))(env, c, "getRuntime", "()Ldalvik/system/VMRuntime;");
            o = get ? (jref)(mg_addr)call_a(env, c, get, 'L', NULL, true) : NULL;
            if (exc(env)) { exc_clear(env); o = NULL; }
            A.vmruntime = new_global(env, o);
            A.c_vmruntime = new_global(env, c);
            del_local(env, o);
            A.m_run_finalization = MG_GFN(f_r_errs, FN(env, J_GetStaticMethodID))(env, c, "runFinalization", "(J)V");
            A.m_register_native = A.vmruntime ? MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c, "registerNativeAllocation", "(I)V") : NULL;
            del_local(env, c);
        }
        if (exc(env)) exc_clear(env);
    }
    mg_lock_release(&A.lock);
    return A.m_gc && A.m_register_native && A.m_run_finalization;
}

void mg_artvm_handle_counts(u32 *handles, u32 *strong, u32 *weak, u32 *released)
{
    mg_lock_acquire(&A.lock);
    if (handles) *handles = (u32)A.nhandles;
    if (strong) *strong = (u32)A.nstrong;
    if (weak) *weak = (u32)A.nweak;
    if (released) *released = A.released_live;
    mg_lock_release(&A.lock);
}

bool mg_artvm_gc(const char *reason)
{
    void *env = live_env();
    u64 t0;
    if (!env || !A.on || !collector_ready(env)) return false;
    t0 = mg_time_monotonic_ns();
    call_a(env, A.runtime, A.m_gc, 'V', NULL, false);
    if (exc(env)) exc_clear(env);
    {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 20)
            mg_info("art: collected for Megler (%s): %.1f ms", reason ? reason : "asked", (double)(mg_time_monotonic_ns() - t0) / 1e6);
    }
    return true;
}

void mg_artvm_run_finalization(void)
{
    void *env = live_env();
    u64 ms = 10000;
    if (!env || !A.on || !collector_ready(env)) return;
    call_a(env, A.c_vmruntime, A.m_run_finalization, 'V', &ms, true);
    if (exc(env)) exc_clear(env);
}

void mg_artvm_native_allocation(i64 bytes)
{
    void *env;
    i32 pending;
    /* (What is freed is not said: as Megler's collector counts it, only what grows counts toward the next collection.) */
    if (bytes <= 0) return;
    if (bytes > 0x40000000) bytes = 0x40000000;
    pending = mg_atomic_add(&g_native_pending, (i32)bytes) + (i32)bytes;
    if (pending < (1 << 20) || !(env = live_env()) || !A.on || !collector_ready(env)) return;
    pending = mg_atomic_xchg(&g_native_pending, 0);
    if (pending > 0) {
        u64 arg = (u64)(u32)pending;
        call_a(env, A.vmruntime, A.m_register_native, 'V', &arg, false);
        if (exc(env)) exc_clear(env);
    }
}

/*
 * The heap's tail. ART reserves its heap's capacity (-Xmx, 256 MB) whole as it starts, one range -- its main space -- and
 * Facebook's heap never took more than 138 MB of it (0.1.0.950, HP Elite x3: 89-119 MB live), while its 32-bit process
 * ended with 104 MB of addresses free in stretches of 7 MB at most, and a picture (Bitmap 1536x2048, 12 MB) found no room.
 * Android gives an app a growth limit below that capacity (dalvik.vm.heapgrowthlimit, 192 MB on a phone of 3 or 4 GB, its
 * capacity dalvik.vm.heapsize 512): an app without largeHeap is clamped to it as it is bound (VMRuntime.clampGrowthLimit,
 * whose Heap::ClampGrowthLimit unmaps the main space past the limit), one with largeHeap has it cleared (clearGrowthLimit).
 *
 * Here the heap starts with that limit (-XX:HeapGrowthLimit, 192 MB; the flag art-heap-limit-<MB>, 0 for none, as before)
 * and its main space in pieces (mg_mmap_set_heap_pieces), so that what ART unmaps of it goes back to the system. An app
 * without largeHeap is clamped as it is bound, as on Android (mg_artvm_heap_bound). For one with largeHeap -- Facebook,
 * Spotify -- the tail is a reserve of the heap's own: cleared, the whole capacity the heap's, once the heap's footprint
 * comes within 48 MB of the limit (Facebook's reached 155 MB on 0.1.0.939, 139 of it live; Spotify's 173 on 0.1.0.934,
 * before the handles' leak was mended); clamped, its 64 MB the system's, once the addresses run short first: a reserve
 * of addresses given back, a mapping, a block of malloc or a picture that found no room, or the largest free stretch
 * under 24 MB (drivers/mg_java.c's memory line). Whichever comes first stands for the rest of the run. Checked on the
 * main thread as frames are drawn (mg_artvm_heap_tick, every 5 s) and by a picture that found no room (mg_artvm_heap_give,
 * on its own thread) -- never by a thread ART does not know, nor one inside ART's own code: a mapping that finds no room
 * only asks for the next check (mg_artvm_heap_short).
 */
#define HEAP_CAPACITY_MB 256u
#define HEAP_LIMIT_MB 192u
#define HEAP_CLEAR_MARGIN ((u64)48 << 20)

enum { HEAP_OPEN, HEAP_CLEARED, HEAP_CLAMPED };

static struct {
    u32 limit_mb;                  /* -XX:HeapGrowthLimit, below HEAP_CAPACITY_MB; 0: none */
    volatile i32 decided;          /* HEAP_OPEN until cleared or clamped */
    const char *volatile short_why; /* why the addresses were said to run short (a literal), NULL while they are not */
    u32 held_most;                 /* the reserves of addresses held at the most so far, MB */
    u64 footprint;                 /* the heap's footprint as it was decided */
    jref m_total, m_clamp, m_clear;
} H;

static void heap_limit_flag(const char *rest, void *user)
{
    char *end = NULL;
    long n = strtol(rest, &end, 10);
    if (end != rest && n >= 0 && n <= (long)HEAP_CAPACITY_MB) *(u32 *)user = (u32)n;
}

/* The growth limit the heap is made with (the flags art-heap-limit-<MB>, 0 or the capacity for none), its main space in pieces then. */
static u32 heap_limit_choose(void)
{
    u32 mb = sizeof(void *) == 4 ? HEAP_LIMIT_MB : 0;
    mg_flags_each("art-heap-limit-", heap_limit_flag, &mb);
    if (mb >= HEAP_CAPACITY_MB) mb = 0;
    if (mb && mb < 32) mb = 32;
    H.limit_mb = mb;
    mg_mmap_set_heap_pieces(mb != 0);
    return mb;
}

/* Runtime.totalMemory, VMRuntime.clampGrowthLimit and clearGrowthLimit, on an attached thread. */
static bool heap_methods(void *env)
{
    if (!collector_ready(env)) return false;
    if (H.m_total && H.m_clamp && H.m_clear) return true;
    mg_lock_acquire(&A.lock);
    if (!H.m_total) {
        jref c = find_class(env, "java/lang/Runtime");
        if (c) {
            H.m_total = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c, "totalMemory", "()J");
            del_local(env, c);
        }
        c = find_class(env, "dalvik/system/VMRuntime");
        if (c) {
            H.m_clamp = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c, "clampGrowthLimit", "()V");
            H.m_clear = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c, "clearGrowthLimit", "()V");
            del_local(env, c);
        }
        if (exc(env)) exc_clear(env);
    }
    mg_lock_release(&A.lock);
    return H.m_total && H.m_clamp && H.m_clear;
}

static u64 heap_footprint(void *env)
{
    u64 total = call_a(env, A.runtime, H.m_total, 'J', NULL, false);
    if (exc(env)) {
        exc_clear(env);
        total = 0;
    }
    return total;
}

/* The heap's limit cleared (`clamp` false) or clamped, once for the run: false where it was decided already. */
static bool heap_decide(void *env, bool clamp, const char *why, u64 footprint)
{
    u32 free0 = 0, largest0 = 0, free1 = 0, largest1 = 0, reserved = 0, committed = 0;
    char addresses[120];
    bool said;
    if (mg_atomic_cas(&H.decided, HEAP_OPEN, clamp ? HEAP_CLAMPED : HEAP_CLEARED) != HEAP_OPEN) return false;
    H.footprint = footprint;
    said = mg_host_address_space(&free0, &largest0, &reserved, &committed);
    call_a(env, A.vmruntime, clamp ? H.m_clamp : H.m_clear, 'V', NULL, false);
    if (exc(env)) exc_clear(env);
    /* (The addresses as they are now and were, where the host says them: Windows does, POSIX's does not.) */
    addresses[0] = 0;
    if (said && mg_host_address_space(&free1, &largest1, &reserved, &committed))
        snprintf(addresses, sizeof(addresses), ": %u MB of addresses free now, the largest stretch %u (were %u and %u)", (unsigned)free1,
                 (unsigned)largest1, (unsigned)free0, (unsigned)largest0);
    if (clamp)
        mg_info("art: the heap clamped to its growth limit, %u MB of its %u (%s; its footprint %u MB)%s", (unsigned)H.limit_mb, HEAP_CAPACITY_MB, why,
                (unsigned)(footprint >> 20), addresses);
    else
        mg_info("art: the heap's growth limit cleared (%s): its footprint %u MB came within %u MB of the limit, %u MB; it may grow to %u MB, "
                "its %u MB past the limit kept reserved%s", why, (unsigned)(footprint >> 20), (unsigned)(HEAP_CLEAR_MARGIN >> 20), (unsigned)H.limit_mb,
                HEAP_CAPACITY_MB, (unsigned)(HEAP_CAPACITY_MB - H.limit_mb), addresses);
    return true;
}

void mg_artvm_heap_short(const char *why)
{
    if (!H.limit_mb || H.decided != HEAP_OPEN || H.short_why) return;
    mg_atomic_cas_ptr((void *volatile *)(void *)&H.short_why, NULL, (void *)why);
}

void mg_artvm_heap_bound(bool large_heap)
{
    void *env = live_env();
    if (!H.limit_mb || !A.on || !env || !heap_methods(env)) return;
    /* (The flag art-heap-large: as an app with largeHeap, its tail kept for it -- to try Facebook's way with another app.) */
    if (!large_heap && mg_flag("art-heap-large")) large_heap = true;
    if (!large_heap) {
        heap_decide(env, true, "the app has no largeHeap: as Android clamps it as it binds the app", heap_footprint(env));
        return;
    }
    mg_info("art: the heap's growth limit %u MB of its %u (largeHeap): the %u MB past it kept for the heap until its footprint comes within "
            "%u MB of the limit, or for the rest of the process once the addresses run short (the flag art-heap-limit-<MB>)",
            (unsigned)H.limit_mb, HEAP_CAPACITY_MB, (unsigned)(HEAP_CAPACITY_MB - H.limit_mb), (unsigned)(HEAP_CLEAR_MARGIN >> 20));
}

/* Whether the addresses run short (and why): said so, or a reserve of addresses given back since the most were held. */
static const char *heap_short(void)
{
    const char *why = H.short_why;
    u32 held = mg_host_reserve_held(NULL);
    if (held > H.held_most) H.held_most = held;
    if (!why && held < H.held_most) why = "a reserve of addresses was given back";
    return why;
}

void mg_artvm_heap_tick(void)
{
    void *env;
    const char *why;
    u64 footprint;
    if (!H.limit_mb || H.decided != HEAP_OPEN || !A.on || !(env = live_env()) || !heap_methods(env)) return;
    footprint = heap_footprint(env);
    if (!footprint) return;
    if (footprint + HEAP_CLEAR_MARGIN > ((u64)H.limit_mb << 20)) {
        heap_decide(env, false, "the heap needs it", footprint);
        return;
    }
    if ((why = heap_short()) != NULL) heap_decide(env, true, why, footprint);
}

bool mg_artvm_heap_give(const char *why)
{
    void *env;
    u64 footprint;
    if (!H.limit_mb || H.decided != HEAP_OPEN || !A.on || !(env = live_env()) || !heap_methods(env)) return false;
    footprint = heap_footprint(env);
    /* (A heap that needs its tail keeps it: cleared, the picture is left to the collection.) */
    if (!footprint || footprint + HEAP_CLEAR_MARGIN > ((u64)H.limit_mb << 20)) {
        if (footprint) heap_decide(env, false, "the heap needs it", footprint);
        return false;
    }
    return heap_decide(env, true, why, footprint);
}

u32 mg_artvm_heap_limit_mb(void) { return A.on ? H.limit_mb : 0; }

void mg_artvm_heap_said(char *out, size_t cap)
{
    if (!cap) return;
    out[0] = 0;
    if (!H.limit_mb || !A.on) return;
    snprintf(out, cap, "; the heap's growth limit %u MB of %u, %s", (unsigned)H.limit_mb, HEAP_CAPACITY_MB,
             H.decided == HEAP_CLEARED ? "cleared" : H.decided == HEAP_CLAMPED ? "clamped, its tail the system's" : "its tail kept as a reserve");
}

void mg_artvm_gc_totals(u64 *collections, u64 *ns)
{
    /* Read from ART's heap by libart's MeglerGcTotals (tools/android9-art/patch-art.py): no Java runs for it, so a report
       may ask from any thread, ART's or not, and as the process ends. */
    /* Once the app has ended, ART's heap is going away with the process (its exit tears libart's objects down while a
       report still runs): the last totals read stand for the rest. */
    static u64 last_c, last_t;
    u64 c = last_c, t = last_t;
    if (A.gc_totals && !mg_run_over()) {
        MG_GFN(f_v_pp, A.gc_totals)(&c, &t);
        last_c = c, last_t = t;
    }
    if (collections) *collections = c;
    if (ns) *ns = t;
}

/*
 * The host thread of a java.lang.Thread: its nativePeer is ART's art::Thread, whose first member is tls32_, the fifth word
 * of which is the thread's Linux id (art/runtime/thread.h: state_and_flags, suspend_count, debug_suspend_count,
 * thin_lock_thread_id, tid), the one Megler's bionic gave it. NULL for a thread that has not started or has ended.
 */
mg_thread *mg_artvm_host_of_peer(mg_jobj *peer)
{
    mg_jvalue v;
    v.j = 0;
    if (!peer || !mg_artvm_get_field(peer, "nativePeer", &v)) {
        mg_artvm_clear_pending();
        return NULL;
    }
    if (!v.j) return NULL;
    return mg_gthread_host_of_tid((i32)((const u32 *)(mg_addr)v.j)[4]);
}

void mg_artvm_throw_object(mg_jobj *e)
{
    void *env = mg_artvm_env();
    if (env && e) MG_GFN(f_w_err0, FN(env, J_Throw))(env, mg_artvm_ref(e), NULL);
}

mg_jobj *mg_artvm_in(void *jobject) { return P.routed ? mg_artvm_handle(jobject) : (mg_jobj *)jobject; }

void *mg_artvm_out(mg_jobj *o)
{
    void *env;
    if (!P.routed) return mg_jni_local(o);
    if (!o || !(env = mg_artvm_env())) return NULL;
    return new_local(env, mg_artvm_ref(o));
}

void mg_artvm_set_app_loader(mg_jobj *loader)
{
    void *env = mg_artvm_env();
    jref old = A.app_loader, c;
    if (!env) return;
    if (!A.m_load_class && (c = find_class(env, "java/lang/ClassLoader")) != NULL) {
        A.m_load_class = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
        del_local(env, c);
    }
    A.app_loader = loader ? new_global(env, mg_artvm_ref(loader)) : NULL;
    if (old) MG_GFN(f_v_er, FN(env, J_DeleteGlobalRef))(env, old);
    /* Class.forName from the framework finds the app's classes too, as in Megler's runtime (patch-art.py, "forname"). */
    if (A.set_app_loader) MG_GFN(f_v_er, A.set_app_loader)(env, A.app_loader);
}

/* An object of the class, no constructor run (JNI's AllocObject): what Megler's jni layer's mg_jni_new_object makes. */
mg_jobj *mg_artvm_alloc_object(const char *cls)
{
    void *env = mg_artvm_env();
    jref c, o;
    if (!env || !cls) return NULL;
    if (!(c = find_class(env, cls))) return NULL;
    o = MG_GFN(f_r_er, FN(env, J_AllocObject))(env, c);
    del_local(env, c);
    if (!o || exc(env)) { exc_clear(env); return NULL; }
    return handle_local(env, o);
}

mg_jobj *mg_artvm_new_direct_buffer(void *address, i64 capacity)
{
    void *env = mg_artvm_env();
    if (!env) return NULL;
    return handle_local(env, MG_GFN(f_r_epd, FN(env, J_NewDirectByteBuffer))(env, address, (u64)capacity));
}

void *mg_artvm_array_address(mg_jobj *o)
{
    void *env = mg_artvm_env(), *at;
    u8 copy = 0;
    if (!env || !o || o->kind != MG_J_PRIM_ARRAY) return NULL;
    mg_artvm_flush();
    at = MG_GFN(f_p_erp, FN(env, J_GetPrimitiveArrayCritical))(env, mg_artvm_ref(o), &copy);
    if (!at) return NULL;
    /* (JNI_ABORT: a copy, had ART made one, dropped; the elements themselves stay where they are, CMS moving nothing.) */
    MG_GFN(f_v_erpw, FN(env, J_ReleasePrimitiveArrayCritical))(env, mg_artvm_ref(o), at, copy ? 2 : 0);
    return copy ? NULL : at;
}

void *mg_artvm_direct_buffer(mg_jobj *o, i64 *capacity)
{
    void *env = mg_artvm_env();
    void *at;
    if (capacity) *capacity = -1;
    if (!env || !o) return NULL;
    at = MG_GFN(f_p_er, FN(env, J_GetDirectBufferAddress))(env, mg_artvm_ref(o));
    if (capacity) *capacity = (i64)MG_GFN(f_d_er, FN(env, J_GetDirectBufferCapacity))(env, mg_artvm_ref(o));
    return at;
}

mg_jobj *mg_artvm_new_array(const char *array_class, i32 len)
{
    void *env = mg_artvm_env();
    jref a = NULL;
    if (!env || !array_class || array_class[0] != '[' || len < 0) return NULL;
    if (prim_index(array_class[1]) >= 0 && !array_class[2]) {
        a = MG_GFN(f_r_ew, FN(env, J_NewPrimArray0 + prim_index(array_class[1])))(env, (u32)len);
    } else {
        char *el = array_class[1] == 'L' ? mg_strdup(array_class + 2) : mg_strdup(array_class + 1);
        jref c;
        if (array_class[1] == 'L' && *el) el[strlen(el) - 1] = 0;
        c = find_class(env, el);
        free(el);
        if (!c) return NULL;
        a = MG_GFN(f_r_ewrr, FN(env, J_NewObjectArray))(env, (u32)len, c, NULL);
        del_local(env, c);
    }
    if (exc(env)) return NULL;
    return handle_local(env, a);
}

/* ---------------------------------------------------------------- fields, found by name */

/* A field's type by name, looked for in the class and its superclasses: its descriptor (malloc'd) and whether it is static. */
static char *field_type(void *env, jref cls, const char *name, bool *is_static)
{
    jref c = new_local(env, cls), n = MG_GFN(f_r_es, FN(env, J_NewStringUTF))(env, name);
    char *d = NULL;
    while (c && !d) {
        u64 arg = (u64)(mg_addr)n;
        jref f = (jref)(mg_addr)call_a(env, c, A.m_get_declared_field, 'L', &arg, false);
        if (exc(env)) { exc_clear(env); f = NULL; }
        if (f) {
            jref t = (jref)(mg_addr)call_a(env, f, A.m_field_get_type, 'L', NULL, false);
            u64 cls_arg = (u64)(mg_addr)f;
            d = descriptor_of(env, t);
            del_local(env, t);
            (void)cls_arg;
            if (is_static) *is_static = ((u32)call_a(env, f, A.m_is_static_field, 'I', NULL, false) & 0x8) != 0;   /* Modifier.STATIC */
            del_local(env, f);
        } else {
            jref s = MG_GFN(f_r_er, FN(env, J_GetSuperclass))(env, c);
            del_local(env, c);
            c = s;
        }
    }
    del_local(env, c);
    del_local(env, n);
    return d;
}

/*
 * Fields by name, as the dvm's API takes them, found once for each class and name (reflection, up the superclasses, to
 * know the field's type and whether it is static) and kept: JNI's field ID, its type, and for a static one its class.
 * Megler's natives read some at every frame (a SurfaceView's size).
 */
typedef struct field_cache {
    const void *cls;               /* the object's mg_jclass (its class by name), or the static's */
    char *name;
    jref id, static_cls;           /* JNI's field ID; a static one's class (a global reference) */
    char kind;                     /* its descriptor's first character */
    bool is_static;
    struct field_cache *next;
} field_cache;

#define FIELD_BUCKETS 1024
static field_cache *g_fields[FIELD_BUCKETS];

static u32 field_hash(const void *cls, const char *name)
{
    u32 h = (u32)(mg_addr)cls * 2654435761u;
    while (*name) h = h * 31 + (u8)*name++;
    return h % FIELD_BUCKETS;
}

static const field_cache *field_of(void *env, jref obj, const void *key, const char *cls_name, const char *name)
{
    u32 h = field_hash(key, name);
    field_cache *f;
    jref c, id;
    char *d;
    bool st = false;
    mg_lock_acquire(&A.lock);
    for (f = g_fields[h]; f; f = f->next)
        if (f->cls == key && !strcmp(f->name, name)) break;
    mg_lock_release(&A.lock);
    if (f) return f;
    c = obj ? MG_GFN(f_r_er, FN(env, J_GetObjectClass))(env, obj) : find_class(env, cls_name);
    if (!c) return NULL;
    d = field_type(env, c, name, &st);
    if (!d || st != (obj == NULL)) { free(d); del_local(env, c); return NULL; }
    id = MG_GFN(f_r_errs, FN(env, obj ? J_GetFieldID : J_GetStaticFieldID))(env, c, name, d);
    if (!id) { exc_clear(env); free(d); del_local(env, c); return NULL; }
    f = (field_cache *)calloc(1, sizeof(*f));
    f->cls = key;
    f->name = mg_strdup(name);
    f->id = id;
    f->kind = d[0];
    f->is_static = st;
    if (st) f->static_cls = new_global(env, c);
    free(d);
    del_local(env, c);
    mg_lock_acquire(&A.lock);
    f->next = g_fields[h];
    g_fields[h] = f;
    mg_lock_release(&A.lock);
    return f;
}

static bool field_access(mg_jobj *o, const char *cls_name, const char *name, mg_jvalue *out, const mg_jvalue *in)
{
    void *env = mg_artvm_env();
    jref obj = o ? mg_artvm_ref(o) : NULL, target;
    const field_cache *f;
    int t;
    if (!env || (o && !obj)) return false;
    f = field_of(env, obj, o ? (const void *)o->cls : (const void *)mg_jni_class(cls_name, NULL), cls_name, name);
    if (!f) return false;
    target = obj ? obj : f->static_cls;
    t = type_index(f->kind);
    if (out) {
        u64 w = f->kind == 'J' || f->kind == 'D'
            ? MG_GFN(f_d_err0, FN(env, (obj ? J_GetField0 : J_GetStaticField0) + t))(env, target, f->id)
            : MG_GFN(f_w_err0, FN(env, (obj ? J_GetField0 : J_GetStaticField0) + t))(env, target, f->id);
        *out = from_word(env, f->kind, w, true);
    } else {
        u64 w = to_jvalue(f->kind, *in);
        mg_artvm_flush();
        if (f->kind == 'J' || f->kind == 'D') MG_GFN(f_v_errd, FN(env, (obj ? J_SetField0 : J_SetStaticField0) + t))(env, target, f->id, w);
        else MG_GFN(f_v_errw, FN(env, (obj ? J_SetField0 : J_SetStaticField0) + t))(env, target, f->id, (u32)w);
    }
    return !exc(env);
}

bool mg_artvm_get_static(const char *cls, const char *name, mg_jvalue *out) { return field_access(NULL, cls, name, out, NULL); }
bool mg_artvm_set_static(const char *cls, const char *name, mg_jvalue v) { return field_access(NULL, cls, name, NULL, &v); }
bool mg_artvm_get_field(mg_jobj *o, const char *name, mg_jvalue *out) { return o && field_access(o, NULL, name, out, NULL); }
bool mg_artvm_set_field(mg_jobj *o, const char *name, mg_jvalue v) { return o && field_access(o, NULL, name, NULL, &v); }

/* ---------------------------------------------------------------- exceptions */

bool mg_artvm_throw_fmt(const char *cls, const char *fmt, va_list ap)
{
    char msg[1024];
    vsnprintf(msg, sizeof(msg), fmt ? fmt : "", ap);
    return mg_artvm_throw_msg(cls, msg);
}

bool mg_artvm_throw_msg(const char *cls, const char *msg)
{
    void *env = mg_artvm_env();
    jref c;
    if (!env) return false;
    if (!(c = find_class(env, cls)) && !(c = find_class(env, "java/lang/RuntimeException"))) return false;
    MG_GFN(f_w_errs, FN(env, J_ThrowNew))(env, c, msg ? msg : "");
    del_local(env, c);
    return true;
}

mg_jobj *mg_artvm_pending(void)
{
    void *env = mg_artvm_env();
    jref e;
    mg_jobj *o;
    if (!env || !exc(env)) return NULL;
    e = MG_GFN(f_r_er, FN(env, J_ExceptionOccurred))(env, NULL);
    /* (Looking at it calls Java: let the exception go meanwhile, and throw it again.) */
    exc_clear(env);
    o = mg_artvm_handle(e);
    MG_GFN(f_w_err0, FN(env, J_Throw))(env, e, NULL);
    del_local(env, e);
    return o;
}

void mg_artvm_clear_pending(void)
{
    void *env = mg_artvm_env();
    if (env) exc_clear(env);
}

const char *mg_artvm_describe_pending(char *buf, size_t n)
{
    void *env = mg_artvm_env();
    jref e, s;
    jref m;
    if (!n) return buf;
    buf[0] = 0;
    if (!env || !exc(env)) return buf;
    e = MG_GFN(f_r_er, FN(env, J_ExceptionOccurred))(env, NULL);
    exc_clear(env);
    /* "A: text | caused by B: text | caused by C: text", as the dvm describes one (the driver shortens it for a dialog). */
    {
        jref c_throwable = find_class(env, "java/lang/Throwable"), t = new_local(env, e), next;
        jref m_cause = c_throwable ? MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c_throwable, "getCause", "()Ljava/lang/Throwable;") : NULL;
        int depth;
        m = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, A.c_object, "toString", "()Ljava/lang/String;");
        for (depth = 0; t && depth < 16; depth++) {
            size_t at = strlen(buf);
            s = m ? (jref)(mg_addr)call_a(env, t, m, 'L', NULL, false) : NULL;
            if (at && at + 13 < n) mg_strlcpy(buf + at, " | caused by ", n - at);
            at = strlen(buf);
            if (s && !exc(env)) {
                char *text = string_chars(env, s);
                mg_strlcpy(buf + at, text, n - at);
                free(text);
            } else {
                exc_clear(env);
                mg_strlcpy(buf + at, "(an exception that could not be described)", n - at);
            }
            del_local(env, s);
            next = m_cause ? (jref)(mg_addr)call_a(env, t, m_cause, 'L', NULL, false) : NULL;
            if (exc(env)) { exc_clear(env); next = NULL; }
            if (next && same(env, next, t)) { del_local(env, next); next = NULL; }
            del_local(env, t);
            t = next;
        }
        del_local(env, t);
        del_local(env, c_throwable);
    }
    MG_GFN(f_w_err0, FN(env, J_Throw))(env, e, NULL);
    del_local(env, e);
    return buf;
}

/* ---------------------------------------------------------------- ART calling C: the trampolines */

/*
 * ART calls a native as an armeabi-v7a function (softfp): JNIEnv and this (or the class) and the parameters as words in
 * r0-r3 and then on the stack, a long or a double in an even pair of registers or 8-byte aligned on the stack, none split.
 * Each slot's trampoline takes 32 words -- the four registers and 28 of the caller's stack, which it reads whether the
 * native has them or not (they are the caller's frame) -- and gives them with its slot to bridge. A long, double or 32-bit
 * result goes back in r0:r1, which is how a u64 is returned.
 */
#define W32 u32 w0, u32 w1, u32 w2, u32 w3, u32 w4, u32 w5, u32 w6, u32 w7, u32 w8, u32 w9, u32 w10, u32 w11, u32 w12, u32 w13, \
            u32 w14, u32 w15, u32 w16, u32 w17, u32 w18, u32 w19, u32 w20, u32 w21, u32 w22, u32 w23, u32 w24, u32 w25, u32 w26,  \
            u32 w27, u32 w28, u32 w29, u32 w30, u32 w31
#define A32 w0, w1, w2, w3, w4, w5, w6, w7, w8, w9, w10, w11, w12, w13, w14, w15, w16, w17, w18, w19, w20, w21, w22, w23, w24,    \
            w25, w26, w27, w28, w29, w30, w31

static u64 bridge(int slot, const u32 *w);

static u64 bridge_words(int slot, W32)
{
    const u32 w[32] = { A32 };
    return bridge(slot, w);
}

#define T1(n) static u64 tramp_##n(W32) { return bridge_words(n, A32); }
#define T4(n) T1(n##0) T1(n##1) T1(n##2) T1(n##3)
#define T16(n) T4(n##0) T4(n##1) T4(n##2) T4(n##3)
#define T64(n) T16(n##0) T16(n##1) T16(n##2) T16(n##3)
#define T256(n) T64(n##0) T64(n##1) T64(n##2) T64(n##3)
#define T1024(n) T256(n##0) T256(n##1) T256(n##2) T256(n##3)
/* Slot numbers in base 4 with a leading 1 (1xxxxx): turned back into an index below. */
T1024(10) T1024(11)
#define R1(n) (void *)tramp_##n,
#define R4(n) R1(n##0) R1(n##1) R1(n##2) R1(n##3)
#define R16(n) R4(n##0) R4(n##1) R4(n##2) R4(n##3)
#define R64(n) R16(n##0) R16(n##1) R16(n##2) R16(n##3)
#define R256(n) R64(n##0) R64(n##1) R64(n##2) R64(n##3)
#define R1024(n) R256(n##0) R256(n##1) R256(n##2) R256(n##3)
static void *const k_tramps[MG_ART_SLOTS] = { R1024(10) R1024(11) };

/* The slot's index from the base-4 number its trampoline carries (1, then six base-4 digits as a decimal number). */
static int slot_index(int n)
{
    int index = 0, place = 1;
    while (n >= 10) {
        index += (n % 10) * place;
        place *= 4;
        n /= 10;
    }
    return index;
}

static u64 bridge(int slot, const u32 *w)
{
    art_native *nat = &A.natives[slot_index(slot)];
    void *env = (void *)(mg_addr)w[0];
    void *saved_env = t_env;
    art_obj **saved_dirty = t_dirty;
    int saved_ndirty = t_ndirty, saved_cap = t_dirty_cap;
    mg_jvalue args[64];
    mg_jcall c;
    int ncrn = 2, nsaa = 0, i;
    u64 result = 0;
    u32 fails_before;
    bool arg_failed;
    t_env = env;
    t_dirty = NULL;
    t_ndirty = t_dirty_cap = 0;
    t_depth++;
    fails_before = t_copy_fails;
    memset(&c, 0, sizeof(c));
    c.cls = nat->jc;
    c.name = nat->name;
    c.sig = nat->sig;
    c.self = nat->is_static ? NULL : mg_artvm_handle((jref)(mg_addr)w[1]);
    for (i = 1; nat->shorty[i] && i - 1 < (int)MG_COUNT(args); i++) {
        char t = nat->shorty[i];
        u64 v;
        if (t == 'J' || t == 'D') {
            if (ncrn & 1) ncrn++;
            if (ncrn + 2 <= 4) { v = (u64)w[ncrn] | ((u64)w[ncrn + 1] << 32); ncrn += 2; }
            else { ncrn = 4; if (nsaa & 1) nsaa++; v = (u64)w[4 + nsaa] | ((u64)w[5 + nsaa] << 32); nsaa += 2; }
        } else if (ncrn < 4) {
            v = w[ncrn++];
        } else {
            v = w[4 + nsaa++];
        }
        args[i - 1] = from_word(env, t, v, false);
    }
    c.args = args;
    /* (An argument that could not be had -- an array whose copy found no memory, array_copy_failed: the native does not run
       on the empty copy, and the caller gets OutOfMemoryError, below.) */
    arg_failed = t_copy_fails != fails_before;
    if (!arg_failed) nat->fn(&c);
    if (!arg_failed && !exc(env)) {
        char r = nat->shorty[0];
        if (r == 'L') result = (u64)(mg_addr)new_local(env, mg_artvm_ref(c.ret.l));
        else if (r != 'V') result = to_jvalue(r, c.ret);
        /* (Sign- or zero-extended, as a 32-bit result's word is read.) */
        if (r == 'Z' || r == 'B' || r == 'C' || r == 'S' || r == 'I' || r == 'F' || r == 'L') result &= 0xFFFFFFFFull;
    }
    flush_and_forget(env);
    free(t_dirty);
    if (--t_depth == 0) unpin_all(env);
    /* An array's copy that found no memory, an argument's or one the native asked for itself: the caller gets
       OutOfMemoryError as the native returns -- after the write-backs and the pins, JNI calls that may not run with an
       exception pending. */
    if (t_copy_fails != fails_before && !exc(env)) mg_artvm_throw_msg("java/lang/OutOfMemoryError", t_copy_failed);
    t_env = saved_env;
    t_dirty = saved_dirty;
    t_ndirty = saved_ndirty;
    t_dirty_cap = saved_cap;
    return result;
}

/* ---------------------------------------------------------------- registering natives */

typedef struct { const char *name, *sig; void *fn; } jni_native_method;
static int bind_class(void *env, const char *cls_name, bool *full);

void mg_artvm_register(const mg_jhle *table)
{
    if (!table) return;
    mg_lock_acquire(&A.lock);
    A.tables = (const mg_jhle **)realloc((void *)A.tables, sizeof(*A.tables) * (size_t)(A.ntables + 1));
    A.tables[A.ntables++] = table;
    mg_lock_release(&A.lock);
    /* After the start: the classes this table names (each once). */
    if (A.on) {
        void *env = mg_artvm_env();
        const mg_jhle *e, *f;
        bool full = false;
        for (e = table; env && e->cls && !full; e++) {
            for (f = table; f < e; f++) if (!strcmp(f->cls, e->cls)) break;
            if (f == e) bind_class(env, e->cls, &full);
        }
    }
}



/* A class's own native methods, as reflection has them (which, unlike JNI's method lookups, does not initialise it). */
typedef struct { char *name, *sig; bool is_static; } class_native;

static int class_natives(void *env, jref cls, class_native **out)
{
    jref ms = (jref)(mg_addr)call_a(env, cls, A.m_get_declared_methods, 'L', NULL, false);
    u32 n, i;
    int found = 0;
    *out = NULL;
    if (!ms || exc(env)) { exc_clear(env); return 0; }
    n = MG_GFN(f_w_err0, FN(env, J_GetArrayLength))(env, ms, NULL);
    for (i = 0; i < n; i++) {
        jref m = MG_GFN(f_r_erw, FN(env, J_GetObjectArrayElement))(env, ms, i), s, ps, rt;
        u32 mods = (u32)call_a(env, m, A.m_method_modifiers, 'I', NULL, false), np, k;
        char *sig, *d;
        size_t len;
        if (!(mods & 0x100)) { del_local(env, m); continue; }              /* Modifier.NATIVE */
        *out = (class_native *)realloc(*out, sizeof(**out) * (size_t)(found + 1));
        s = (jref)(mg_addr)call_a(env, m, A.m_method_name, 'L', NULL, false);
        (*out)[found].name = string_chars(env, s);
        (*out)[found].is_static = (mods & 0x8) != 0;                      /* Modifier.STATIC */
        del_local(env, s);
        ps = (jref)(mg_addr)call_a(env, m, A.m_method_params, 'L', NULL, false);
        np = MG_GFN(f_w_err0, FN(env, J_GetArrayLength))(env, ps, NULL);
        sig = mg_strdup("(");
        for (k = 0; k < np; k++) {
            jref p = MG_GFN(f_r_erw, FN(env, J_GetObjectArrayElement))(env, ps, k);
            d = descriptor_of(env, p);
            len = strlen(sig);
            sig = (char *)realloc(sig, len + strlen(d) + 1);
            strcpy(sig + len, d);
            free(d);
            del_local(env, p);
        }
        rt = (jref)(mg_addr)call_a(env, m, A.m_method_return, 'L', NULL, false);
        d = descriptor_of(env, rt);
        del_local(env, rt);
        len = strlen(sig);
        sig = (char *)realloc(sig, len + strlen(d) + 2);
        sig[len] = ')';
        strcpy(sig + len + 1, d);
        free(d);
        (*out)[found++].sig = sig;
        del_local(env, ps);
        del_local(env, m);
    }
    del_local(env, ms);
    return found;
}

/*
 * The entry that answers a native of the class: the last table's that names it, with its signature or none; else the last
 * that names no method (every native of the class: an absent feature's stand-in).
 */
static const mg_jhle *entry_for(const char *cls, const char *name, const char *sig)
{
    int t, pass;
    for (pass = 0; pass < 2; pass++) {
        for (t = A.ntables - 1; t >= 0; t--) {
            const mg_jhle *e;
            for (e = A.tables[t]; e->cls; e++) {
                if (strcmp(e->cls, cls)) continue;
                if (pass == 0 ? (e->name && !strcmp(e->name, name) && (!e->sig || !strcmp(e->sig, sig))) : !e->name) return e;
            }
        }
    }
    return NULL;
}

static bool is_bound(const char *cls, const char *name, const char *sig)
{
    int i;
    for (i = 0; i < A.nnatives; i++)
        if (!strcmp(A.natives[i].cls, cls) && !strcmp(A.natives[i].name, name) && !strcmp(A.natives[i].sig, sig)) return true;
    return false;
}

/* Every native of the class that a table answers and that is not registered yet, registered in one call. */
static int bind_class(void *env, const char *cls_name, bool *full)
{
    jref cls = find_class(env, cls_name);
    class_native *cn;
    jni_native_method *ms;
    int n, k, count = 0, first = A.nnatives;
    if (!cls) return 0;
    n = class_natives(env, cls, &cn);
    ms = (jni_native_method *)calloc((size_t)(n ? n : 1), sizeof(*ms));
    for (k = 0; k < n; k++) {
        const mg_jhle *e = entry_for(cls_name, cn[k].name, cn[k].sig);
        art_native *nat;
        if (!e || is_bound(cls_name, cn[k].name, cn[k].sig)) continue;
        if (A.nnatives >= MG_ART_SLOTS) { *full = true; break; }
        nat = &A.natives[A.nnatives];
        if (!shorty_of(cn[k].sig, nat->shorty, sizeof(nat->shorty))) continue;
        nat->fn = e->fn;
        nat->cls = mg_strdup(cls_name);
        nat->name = mg_strdup(cn[k].name);
        nat->sig = mg_strdup(cn[k].sig);
        nat->is_static = cn[k].is_static;
        nat->jc = mg_jni_class(cls_name, NULL);
        ms[count].name = nat->name;
        ms[count].sig = nat->sig;
        ms[count].fn = k_tramps[A.nnatives];
        count++;
        A.nnatives++;
    }
    if (count && (MG_GFN(f_w_erpw, FN(env, J_RegisterNatives))(env, cls, ms, (u32)count) != 0 || exc(env))) {
        exc_clear(env);
        mg_warn("art: %s's natives were not registered", cls_name);
        for (k = first; k < A.nnatives; k++) { free(A.natives[k].cls); free(A.natives[k].name); free(A.natives[k].sig); }
        A.nnatives = first;
        count = 0;
    }
    for (k = 0; k < n; k++) { free(cn[k].name); free(cn[k].sig); }
    free(cn);
    free(ms);
    del_local(env, cls);
    return count;
}

/*
 * ART asks (MeglerFindNative, tools/android9-art/patch-art.py) for a native method no library has: one of a class that
 * bind_class could not find by name, being in a loader of its own (the WebView provider's). Its trampoline, from the
 * tables; NULL for none. On ART's thread, its mutator lock held: Megler's own bookkeeping only, no JNI.
 */
static void *find_native(const char *cls, const char *name, const char *sig, int is_static)
{
    const mg_jhle *e;
    art_native *nat;
    void *fn = NULL;
    int i;
    if (!cls || !name || !sig) return NULL;
    mg_lock_acquire(&A.lock);
    for (i = 0; i < A.nnatives && !fn; i++)
        if (!strcmp(A.natives[i].cls, cls) && !strcmp(A.natives[i].name, name) && !strcmp(A.natives[i].sig, sig)) fn = k_tramps[i];
    if (!fn && (e = entry_for(cls, name, sig)) != NULL && A.nnatives < MG_ART_SLOTS) {
        nat = &A.natives[A.nnatives];
        if (shorty_of(sig, nat->shorty, sizeof(nat->shorty))) {
            nat->fn = e->fn;
            nat->cls = mg_strdup(cls);
            nat->name = mg_strdup(name);
            nat->sig = mg_strdup(sig);
            nat->is_static = is_static != 0;
            nat->jc = mg_jni_class(cls, NULL);
            fn = k_tramps[A.nnatives++];
        }
    }
    mg_lock_release(&A.lock);
    if (fn) mg_info("art: %s.%s%s bound when ART asked for it (a class of a loader of its own)", cls, name, sig);
    return fn;
}

int mg_artvm_bind(void)
{
    void *env = mg_artvm_env();
    char **seen = NULL;
    int nseen = 0, t, bound = 0, i;
    bool full = false;
    if (!env || !A.on) return 0;
    /* Each class the tables name, once. */
    for (t = 0; t < A.ntables && !full; t++) {
        const mg_jhle *e;
        for (e = A.tables[t]; e->cls && !full; e++) {
            for (i = 0; i < nseen; i++) if (!strcmp(seen[i], e->cls)) break;
            if (i < nseen) continue;
            seen = (char **)realloc(seen, sizeof(*seen) * (size_t)(nseen + 1));
            seen[nseen++] = (char *)e->cls;
            bound += bind_class(env, e->cls, &full);
        }
    }
    free(seen);
    if (full) mg_warn("art: more natives than the %d trampolines: some are not registered", MG_ART_SLOTS);
    return bound;
}

/* ---------------------------------------------------------------- start */

static jref global_class(void *env, const char *name)
{
    jref c = find_class(env, name), g = new_global(env, c);
    del_local(env, c);
    return g;
}

bool mg_artvm_start(void *vm, void *env)
{
    jref c_field, c_method, c_modifier;
    if (A.on) return true;
    A.vm = vm;
    t_env = env;
    mg_jni_init();
    A.c_system = global_class(env, "java/lang/System");
    A.c_class = global_class(env, "java/lang/Class");
    A.c_object = global_class(env, "java/lang/Object");
    c_field = find_class(env, "java/lang/reflect/Field");
    c_method = find_class(env, "java/lang/reflect/Method");
    c_modifier = find_class(env, "java/lang/reflect/Modifier");
    if (!A.c_system || !A.c_class || !A.c_object || !c_field || !c_method || !c_modifier) {
        mg_err("art: libcore's classes for the handles were not found");
        return false;
    }
    A.m_identity = MG_GFN(f_r_errs, FN(env, J_GetStaticMethodID))(env, A.c_system, "identityHashCode", "(Ljava/lang/Object;)I");
    A.m_get_name = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, A.c_class, "getName", "()Ljava/lang/String;");
    A.m_get_declared_field = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, A.c_class, "getDeclaredField", "(Ljava/lang/String;)Ljava/lang/reflect/Field;");
    A.m_get_declared_methods = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, A.c_class, "getDeclaredMethods", "()[Ljava/lang/reflect/Method;");
    A.m_field_get_type = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c_field, "getType", "()Ljava/lang/Class;");
    A.m_method_name = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c_method, "getName", "()Ljava/lang/String;");
    A.m_method_modifiers = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c_method, "getModifiers", "()I");
    A.m_method_params = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c_method, "getParameterTypes", "()[Ljava/lang/Class;");
    A.m_method_return = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c_method, "getReturnType", "()Ljava/lang/Class;");
    /* (Field.getModifiers: whether a field is static.) */
    A.m_is_static_field = MG_GFN(f_r_errs, FN(env, J_GetMethodID))(env, c_field, "getModifiers", "()I");
    del_local(env, c_field);
    del_local(env, c_method);
    del_local(env, c_modifier);
    if (exc(env)) {
        exc_clear(env);
        mg_err("art: libcore's methods for the handles were not found");
        return false;
    }
    A.on = true;
    return true;
}

/* ---------------------------------------------------------------- the driver's start */

bool mg_artvm_routed(void) { return P.routed; }

/*
 * Megler runs apps on ART where its Android root has ART: on Windows (the phones and the RT package) when the root has
 * lib-art/libart.so (tools/dvm-android-root.sh puts it there where tools/android9-art.sh built it). The flag dvm puts an
 * app on Megler's own VM, to tell the two apart when an app misbehaves; the flag art puts it on ART anywhere else (the
 * test runs under qemu, tools/android9-art-app.sh; Megler on Android, BB10 and iOS, whose packages carry no ART yet).
 * Decided when the Java driver knows its root (mg_artvm_set_root); before that only presumed (mg_artvm_presumed), for
 * the boot image's addresses held from megler_init, which are given back where ART is not chosen after all.
 */
static volatile i32 g_art_chosen = -1;

bool mg_artvm_presumed(void)
{
    if (g_art_chosen >= 0) return g_art_chosen == 1;
#if defined(MG_WP81)
    /* The phone package ships DVM only. Leave the boot-image range free. */
    return false;
#endif
    if (mg_flag("dvm")) return false;
    if (mg_flag("art")) return true;
    return MG_HOST_WINDOWS != 0;
}

void mg_artvm_set_root(const char *root)
{
    bool on = false;
    if (g_art_chosen >= 0) return;
    if (mg_flag("dvm")) on = false;
    else if (mg_flag("art")) on = true;
    else if (MG_HOST_WINDOWS && root && root[0]) {
        char *lib = mg_sprintf("%s/lib-art/libart.so", root);
        mg_stat st;
        on = mg_path_stat(lib, &st, NULL) && st.size > 0;
        free(lib);
    }
    g_art_chosen = on ? 1 : 0;
    if (on) mg_info("art: the app runs on Android's own runtime, ART (the flag dvm puts it on Megler's VM)");
    else mg_mmap_hold_for_art_drop();
    /* Started to compile the app's code alone (megler_compile_ahead_only): on Megler's own runtime there is none to compile. */
    if (!on && mg_compile_only()) mg_compile_only_done(MEGLER_COMPILE_NONE, "the app runs on Megler's own runtime: nothing to compile ahead of time");
}

bool mg_artvm_flagged(void) { return g_art_chosen == 1; }

/* Where the shell looks for apps whose code is to be compiled ahead of time (<shared>/aot/<package>.wanted): the shared
   folder's, P.root being <shared>/android/<root> in an app's own package; NULL in Megler's own package. */
static char *aot_folder(void)
{
    const char *r = P.root, *last = NULL, *before = NULL, *p;
    if (!r) return NULL;
    for (p = r; *p; p++)
        if (*p == '/' || *p == '\\') {
            if (p[1]) {
                before = last;
                last = p;
            }
        }
    if (!before || last - before != 8 || strncmp(before + 1, "android", 7)) return NULL;
    return mg_sprintf("%.*s/aot", (int)(before - r), r);
}

/* FNV-1a, 64 bits, of `n` bytes on from `h` (the stamp's content ids). */
static u64 fnv64(u64 h, const void *p, size_t n)
{
    const u8 *b = (const u8 *)p;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= b[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

/* The APK's DEX files by their CRC-32s in its central directory, as ART checks an app's compiled code against them: the
   same after Megler copies the APK again, where its time is the copy's. 0 where the APK cannot be read. */
static void dex_crc_one(const mg_zip_entry *e, void *user)
{
    u64 *h = (u64 *)user;
    if (!strchr(e->name + 7, '/') && strlen(e->name) >= 11 && !strcmp(e->name + strlen(e->name) - 4, ".dex")) {
        *h = fnv64(*h, e->name, strlen(e->name));
        *h = fnv64(*h, &e->crc, sizeof(e->crc));
    }
}

/* An app whose code dex2oat keeps in a swap file: 20 MB of DEX and more, as dex2oat's own threshold has it (compile_app). */
#define SWAP_DEX (20u << 20)
/* A very large app's DEX, as Android's dalvik.vm.dex2oat-very-large has it: 64 MB and more of it (dex2oat_one). */
#define VERY_LARGE_DEX 64000000u
/*
 * A large app's DEX, 32 MB and more of it: compiled whole, its code is some three times its DEX -- Play Store 53.7's 61 MB
 * of DEX made 187 MB of code in 141 s on the HP (0.1.0.934), all of it mapped by every start -- so it is compiled by its
 * own profile where it has one (app_profile).
 */
#define LARGE_DEX 32000000u

/* Whether `text` is among the `n` bytes at `p`. */
static bool has_text(const char *p, size_t n, const char *text)
{
    size_t k = strlen(text), i;
    for (i = 0; k && i + k <= n; i++)
        if (p[i] == text[0] && !memcmp(p + i, text, k)) return true;
    return false;
}

/* The size of the APK's DEX files (classes*.dex at its top), unpacked. */
static void dex_size_one(const mg_zip_entry *e, void *user)
{
    if (!strchr(e->name + 7, '/') && strlen(e->name) >= 11 && !strcmp(e->name + strlen(e->name) - 4, ".dex")) *(u64 *)user += e->usize;
}

/*
 * A large app (its DEX 32 MB and more, LARGE_DEX; at 64 MB and more dex2oat would only verify it, dex2oat_one) is compiled
 * by its own profile where it has one: the baseline profile its build put in its APK (assets/dexopt/baseline.prof, what
 * androidx's ProfileInstaller hands Android's runtime), when that is in Android 9's format ("pro", version 010) -- as
 * Android 9 compiles an app by a profile it was given (speed-profile): its hot methods compiled, the rest quickened, every
 * class verified. Spotify 9.1.94: 92 MB of DEX in 17 files, 7848 hot methods in its profile; verified only, its first
 * frame came 10.7 s after its start on 934, 6.9 s on Megler's own runtime (926). Play Store 53.7: 61 MB of DEX, 50870 hot
 * methods; compiled whole, 187 MB of code. The profile's bytes (malloc'd), NULL where the app is not large or has no such
 * profile; `dex_bytes` the DEX's size either way.
 */
static u8 *app_profile(const char *host_apk, size_t *size, u64 *dex_bytes, u64 *dex_id)
{
    mg_zip z;
    char err[200];
    const mg_zip_entry *e;
    u8 *data = NULL;
    *size = 0;
    *dex_bytes = 0;
    *dex_id = 0;
    if (!mg_zip_open(&z, host_apk, err, sizeof(err))) return NULL;
    /* (And apk_dex_id's id of its DEX files, from the same read of the APK's directory.) */
    *dex_id = 0xcbf29ce484222325ull;
    mg_zip_each(&z, "classes", dex_crc_one, dex_id);
    mg_zip_each(&z, "classes", dex_size_one, dex_bytes);
    if (*dex_bytes >= LARGE_DEX && (e = mg_zip_find(&z, "assets/dexopt/baseline.prof")) != NULL && e->usize <= (4u << 20)) {
        data = mg_zip_read(&z, e, 4u << 20, size);
        if (data && (*size < 17 || memcmp(data, "pro\0" "010\0", 8) != 0)) {
            free(data);
            data = NULL;
            *size = 0;
        }
    }
    mg_zip_close(&z);
    return data;
}

static bool apk_has_dex(const char *host_apk)
{
    mg_zip z;
    char err[200];
    bool has;
    if (!mg_zip_open(&z, host_apk, err, sizeof(err))) return false;
    has = mg_zip_find(&z, "classes.dex") != NULL;
    mg_zip_close(&z);
    return has;
}

/* The size of the APK's DEX files unpacked (dex_size_one), 0 where it cannot be read. */
static u64 apk_dex_bytes(const char *host_apk)
{
    mg_zip z;
    char err[200];
    u64 n = 0;
    if (!mg_zip_open(&z, host_apk, err, sizeof(err))) return 0;
    mg_zip_each(&z, "classes", dex_size_one, &n);
    mg_zip_close(&z);
    return n;
}

/*
 * Apps whose DEX dex2oat puts in their vdex as CompactDex (dex2oat_one, compact_dex_wanted). An app's DEX stored in its APK
 * unpacked (Facebook's all are) is not in the vdex at all: ART maps each file straight from the APK when it opens the oat
 * file (OatFileBase::Setup, ArtDexFileLoader::Open, ZipEntry::MapDirectlyFromFile), and those views are the process's
 * addresses for good -- Facebook 588's base.apk 186 MB of a 2 GB process in 31 views (0.1.0.950, HP Elite x3), which ran
 * out of room for Hermes's 8 MB young generation at five minutes. Copied into the vdex as CompactDex the APK is not mapped;
 * the DEX takes some 9% less (Facebook 583's 22 files, 156.2 MB: 141.8 MB in the vdex, under qemu), in one piece beside the
 * app's compiled code (the oat file keeps the vdex's room after its own, "oatdex"), and a copy of it is on the disk. With
 * the DEX in it, a compile by a profile puts the quickening information there too, which it leaves out for a DEX it does
 * not copy (OatWriter::WriteQuickeningInfo): 9.4 MB more for Facebook 583, so the addresses fall by some 3%. Android
 * 9's CompactDex stores no string or type once for all the files (its shared data section is each file's data in turn;
 * only code items within a file and debug information are deduplicated), and 9% is not worth a second copy of the DEX on
 * the phone's disk: no app takes it unless asked, the list is empty. Nor is it for every app: native code that reads the
 * app's DEX in ART's memory and knows "dex\n" alone (AppGuard, Ark ReCode's protection: the test app natives,
 * "art-dexfile") finds "cdex001" there. Nothing in Facebook's natives was seen to read it so -- its libdexload.so locks
 * pages of the .vdex as well as the APK's (MlockOptimization) and runs dex2oat with --copy-dex-files=always for DEX of its
 * own. The flag art-compact-dex asks it
 * for an app; art-no-compact-dex refuses it, the list and art-compact-dex notwithstanding.
 */
static const char *const k_compact_dex_apps[] = { NULL };

/* Whether the app's DEX goes into its vdex as CompactDex (k_compact_dex_apps), and why, in `why`. */
static bool compact_dex_wanted(const char *pkg, const char **why)
{
    size_t i;
    *why = "";
    if (mg_flag("art-no-compact-dex")) {
        *why = "the flag art-no-compact-dex";
        return false;
    }
    if (mg_flag("art-compact-dex")) {
        *why = "the flag art-compact-dex";
        return true;
    }
    for (i = 0; i < MG_COUNT(k_compact_dex_apps); i++)
        if (pkg && k_compact_dex_apps[i] && !strcmp(pkg, k_compact_dex_apps[i])) {
            *why = "Megler's list of apps that take it";
            return true;
        }
    return false;
}

/*
 * dex2oat inside this process (MeglerDex2oatInProcess, `entry`) on one APK: `dex_file` where it reads it, `location` the path
 * the app's class loader opens it by, into `oat` (the dalvik cache's), with the class loader context `ctx` and, for a
 * relative one, `classpath_dir`; by the app's own profile `profile` (a path dex2oat reads, app_profile) where one
 * is given; its DEX copied into the vdex as CompactDex where `compact` (k_compact_dex_apps); with the threads and the heap
 * `plan` says (mg_aot.h, by the phone's memory) and the swap file open as `swap_fd` (-1: none). Its status.
 */
static i32 dex2oat_one(mg_addr entry, const char *dex_file, const char *location, const char *oat, const char *ctx, const char *classpath_dir,
                       const char *profile, const char *filter, const char *boot_option, const char *locations_option, bool compact,
                       const mg_aot_plan *plan, int swap_fd)
{
    char *apk_arg = mg_sprintf("--dex-file=%s", dex_file), *loc_arg = mg_sprintf("--dex-location=%s", location);
    char *oat_arg = mg_sprintf("--oat-file=%s", oat), *dir_arg = classpath_dir ? mg_sprintf("--classpath-dir=%s", classpath_dir) : NULL;
    char *profile_arg = profile ? mg_sprintf("--profile-file=%s", profile) : NULL;
    char *large_arg = mg_sprintf("--very-large-app-threshold=%u", VERY_LARGE_DEX);
    char *threads_arg = mg_sprintf("-j%u", (unsigned)plan->threads), *xms_arg = mg_sprintf("-Xms%um", (unsigned)plan->heap_start_mb);
    char *xmx_arg = mg_sprintf("-Xmx%um", (unsigned)plan->heap_max_mb), *swap_arg = swap_fd >= 0 ? mg_sprintf("--swap-fd=%d", swap_fd) : NULL;
    char *argv[40];
    int argc = 0;
    i32 rc;
    argv[argc++] = (char *)"/system/bin/dex2oat";
    argv[argc++] = apk_arg;
    argv[argc++] = loc_arg;
    argv[argc++] = oat_arg;
    argv[argc++] = (char *)"--boot-image=/system/framework/boot.art";
    argv[argc++] = (char *)ctx;
    argv[argc++] = (char *)"--instruction-set=arm";
    argv[argc++] = (char *)"--instruction-set-variant=cortex-a7";
    argv[argc++] = (char *)"--instruction-set-features=default";
    argv[argc++] = (char *)filter;
    argv[argc++] = threads_arg;
    /* (The code it compiles kept in the swap file's view to the end, not in its memory: mg_aot.c, mg_aot_plan_for.) */
    if (swap_arg) argv[argc++] = swap_arg;
    if (swap_arg && plan->swap_always) {
        argv[argc++] = (char *)"--swap-dex-count-threshold=0";
        argv[argc++] = (char *)"--swap-dex-size-threshold=0";
    }
    /* The DEX kept as it is, not made CompactDex: native code reads an app's DEX in memory (AppGuard, Ark ReCode's
       protection: the test app natives, "art-dexfile") and knows "dex\n" alone. (By a profile dex2oat makes a DEX it
       copies into the vdex -- one stored packed in the APK -- CompactDex all the same: OatWriter's constructor raises
       "none" to its default level there.) An app that takes it (k_compact_dex_apps) has its DEX copied into the vdex as
       CompactDex even where the APK stores it unpacked, which dex2oat would otherwise leave in the APK
       (--copy-dex-files's default, OatWriter::WriteDexFiles). */
    if (compact) {
        argv[argc++] = (char *)"--compact-dex-level=fast";
        argv[argc++] = (char *)"--copy-dex-files=always";
    } else {
        argv[argc++] = (char *)"--compact-dex-level=none";
    }
    /* A very large app's DEX only verified, as Android's dalvik.vm.dex2oat-very-large does: compiling all of it took
       Facebook's in-process dex2oat past the 32-bit address space (std::bad_alloc after 6 minutes, the app ended). By its
       own profile it is compiled as the profile says, which that would undo (dex2oat makes any filter but verify verify). */
    if (profile_arg) argv[argc++] = profile_arg;
    else argv[argc++] = large_arg;
    argv[argc++] = (char *)"--no-generate-debug-info";
    argv[argc++] = (char *)"--no-generate-mini-debug-info";
    argv[argc++] = (char *)"--avoid-storing-invocation";
    argv[argc++] = (char *)"--runtime-arg";
    argv[argc++] = (char *)boot_option;
    argv[argc++] = (char *)"--runtime-arg";
    argv[argc++] = (char *)locations_option;
    argv[argc++] = (char *)"--runtime-arg";
    argv[argc++] = (char *)"-Xnorelocate";
    argv[argc++] = (char *)"--runtime-arg";
    argv[argc++] = xms_arg;
    argv[argc++] = (char *)"--runtime-arg";
    argv[argc++] = xmx_arg;
    if (dir_arg) argv[argc++] = dir_arg;
    argv[argc] = NULL;
    rc = MG_GFN(i32 (*)(i32, char **), entry)(argc, argv);
    free(apk_arg); free(loc_arg); free(oat_arg); free(dir_arg); free(profile_arg); free(large_arg);
    free(threads_arg); free(xms_arg); free(xmx_arg); free(swap_arg);
    return rc;
}

static u64 apk_dex_id(const char *host_apk)
{
    mg_zip z;
    char err[200];
    u64 h = 0xcbf29ce484222325ull;
    if (!mg_zip_open(&z, host_apk, err, sizeof(err))) return 0;
    mg_zip_each(&z, "classes", dex_crc_one, &h);
    mg_zip_close(&z);
    return h;
}

/* The compiled code of the app's splits (compile_app) taken away: a compile of them that never ended. */
static void remove_split_oats(const char *pkg)
{
    int k;
    for (k = 0; k < P.nsplits; k++) {
        char *oat = mg_sprintf("/data/dalvik-cache/arm/data@app@%s-1@split_%s.apk@classes.dex", pkg, P.split_names[k]);
        char *host = mg_fs_host_path(oat);
        if (host) {
            char *vdex = mg_sprintf("%.*s.vdex", (int)(strlen(host) - 4), host);
            mg_path_remove(host, NULL);
            mg_path_remove(vdex, NULL);
            free(vdex);
            free(host);
        }
        free(oat);
    }
}

/* dex2oat's swap file beside the app's code (compile_app): one a compile left, cut off, can be hundreds of megabytes. */
static void remove_swap(const char *host_oat)
{
    char *swap = mg_sprintf("%.*s.swap", (int)(strlen(host_oat) - 4), host_oat);
    mg_path_remove(swap, NULL);
    free(swap);
}

/* The app's shared libraries (g_app_library_hosts) by content: a DEX file by its header's checksum, an archive by its DEX
   files' CRC-32s. */
static u64 app_libraries_id(void)
{
    u64 h = 0xcbf29ce484222325ull;
    const char *at = g_app_library_hosts;
    while (at && *at) {
        const char *end = strchr(at, '\n');
        size_t n = end ? (size_t)(end - at) : strlen(at);
        char *path = mg_sprintf("%.*s", (int)n, at);
        u8 head[12];
        int err = 0;
        mg_file *f = mg_file_open(path, MG_O_READ, &err);
        if (f && mg_file_read(f, head, sizeof(head), &err) == (i64)sizeof(head) && !memcmp(head, "dex\n", 4)) h = fnv64(h, head, sizeof(head));
        else {
            u64 one = apk_dex_id(path);
            h = fnv64(h, &one, sizeof(one));
        }
        if (f) mg_file_close(f);
        free(path);
        at = end ? end + 1 : at + n;
    }
    return h;
}

/* The app's code wanted compiled ahead of time by the shell (its next look: ui/SeparateApps.cpp, compileWanted). */
static void aot_wanted(const char *pkg)
{
    char *dir = aot_folder(), *path;
    if (!dir) return;
    path = mg_sprintf("%s/%s.wanted", dir, pkg);
    if (!mg_path_mkdirs(dir) || !mg_file_write_all(path, pkg, strlen(pkg))) mg_warn("art: %s could not be written", path);
    free(path);
    free(dir);
}

/*
 * The app's own code compiled ahead of time (docs/ART-PLAN.md, milestone 6), as Android's installd has dex2oat do it when
 * an app is installed: the JIT compiles only what runs often, and an app's start is code that runs once, all of it
 * interpreted (TikTok Lite's first frame 24.7 s with the JIT, 22.7 s without). Done before the app's runtime is made, by
 * dex2oat inside the app's own process -- one the shell starts out of sight for that alone after it installs or updates
 * the app (megler_compile_ahead_only), or the app's start with the flag art-aot-at-start -- (libdex2oat.so,
 * MeglerDex2oatInProcess, which brings its own runtime down in order: tools/android9-art/patch-art.py, "inprocess"), into ART's dalvik cache for the APK's path (mg_libc_io.c mounts
 * it beside the app's data), against the boot image and with Megler's framework as the class loader's parent. A file
 * beside the code (.megler) says for which APK and boot image it was made and whether dex2oat did it: the same again is
 * not tried again. The flag art-noaot: none of it.
 */
static int compile_app(const char *boot_option, const char *locations_option, char *said, size_t said_size)
{
    const bool only = mg_compile_only();
    /* (A compile here: this process's for it alone, or the app's start with the flag art-aot-at-start.) */
    const bool here = only || mg_flag("art-aot-at-start");
    int result = MEGLER_COMPILE_NONE;
    static const char speed[] = "--compiler-filter=speed", speed_profile[] = "--compiler-filter=speed-profile";
    static const char quicken[] = "--compiler-filter=quicken";
    const char *filter = speed;
    char *cut_path = NULL, *swap_guest = NULL, *swap_host = NULL;
    u32 cutoffs = 0;
    mg_aot_level level = MG_AOT_FULL;
    const char *level_why = "";
    mg_aot_plan plan;
    char plan_said[320];
    int swap_fd = -1;
    bool retry = false, suspended = false;
    const char *pkg = mg_fs_package();
    u8 *profile = NULL;
    size_t profile_size = 0;
    u64 dex_bytes = 0;
    char *profile_guest = NULL, *profile_host = NULL;
    char *loc = NULL, *host_apk = NULL, *oat = NULL, *host_oat = NULL, *stamp_path = NULL, *stamp = NULL, *ctx = NULL;
    char *boot_oat = NULL, *oat_arg = NULL, *apk_arg = NULL, *loc_arg = NULL;
    u8 *before = NULL;
    size_t before_size = 0, i;
    mg_stat apk_st, boot_st;
    mg_lib *lib;
    mg_addr entry;
    u64 t0;
    i32 rc;
    const char *compact_why = "";
    bool compact = false;
    snprintf(said, said_size, "nothing compiled");
    if (mg_flag("art-noaot") || !pkg || !pkg[0] || !P.app) {
        snprintf(said, said_size, "the app's code is not compiled ahead of time here (the flag art-noaot, or no app)");
        return MEGLER_COMPILE_NONE;
    }
    loc = mg_sprintf("/data/app/%s-1/base.apk", pkg);
    host_apk = P.apk ? mg_strdup(P.apk) : mg_fs_host_path(loc);
    boot_oat = mg_sprintf("%s/framework/arm/boot.oat", P.root);
    if (!host_apk || !mg_path_stat(host_apk, &apk_st, NULL) || !mg_path_stat(boot_oat, &boot_st, NULL)) {
        mg_info("art: the app's code is not compiled ahead of time: %s or the boot image is not found", loc);
        snprintf(said, said_size, "the APK or the boot image is not found");
        goto out;
    }
    oat = mg_sprintf("/data/dalvik-cache/arm/data@app@%s-1@base.apk@classes.dex", pkg);
    host_oat = mg_fs_host_path(oat);
    if (!host_oat) {
        mg_info("art: the app's code is not compiled ahead of time: the dalvik cache has no place");
        snprintf(said, said_size, "the dalvik cache has no place");
        goto out;
    }
    stamp_path = mg_sprintf("%s.megler", host_oat);
    /*
     * The app's compiles that their process's end cut off -- Windows ended it: over its memory out of sight, after the
     * shell's ten minutes -- counted beside its code for the app, whatever its APK (.megler-cuts): a compile that begins here
     * finds the last one's stamp saying it began and never ended (mg_aot_stamp_cut), and counts it, but where Megler's
     * suspension or its going out of sight cut it off, which the shell says in <shared>/aot/<package>.suspended
     * (player/PlayService.cpp). After two cut off the app is compiled light -- quickened, as Google Play services' code is --
     * and after two light ones not at all (mg_aot_level_for); an update of the app's has light ones tried again. The flags
     * art-aot-full and art-aot-light choose either way. Spotify's compile out of sight was 574 MB in Windows' count, of the
     * 70 it gives such a process on the HP Elite x3 (0.1.0.952), where a phone of 1 GB has little to spare; before, a
     * compile cut off twice left the app with no compiled code for good, and one at the app's start was not tried again.
     * The light compile has no profile, so dex2oat lays nothing out: Spotify's compile at most 136 MB under qemu, against
     * 272 whole (the layout of its 17 DEX files by its profile, malloc 229 MB at once).
     */
    before = mg_file_read_all(stamp_path, &before_size);
    cut_path = mg_sprintf("%s.megler-cuts", host_oat);
    cutoffs = mg_aot_cutoffs_read(cut_path);
    if (cutoffs >= MG_AOT_NONE_AFTER && !mg_aot_cutoffs_of_apk(cut_path, apk_st.size)) {
        mg_info("art: the app's compiles were cut off %u times, for an APK of another size: light ones tried again", (unsigned)cutoffs);
        cutoffs = MG_AOT_LIGHT_AFTER;
    }
    if (here) {
        /* (The shell's word, taken whether or not a cut is found: it is for the last compile alone.) */
        char *dir = aot_folder(), *mark = dir ? mg_sprintf("%s/%s.suspended", dir, pkg) : NULL;
        mg_stat mark_st;
        suspended = mark && mg_path_stat(mark, &mark_st, NULL);
        if (suspended) mg_path_remove(mark, NULL);
        free(mark);
        free(dir);
    }
    if (here && before && mg_aot_stamp_cut((const char *)before, before_size)) {
        size_t n = before_size;
        while (n && (before[n - 1] == '\n' || before[n - 1] == '\r')) n--;
        if (suspended) {
            mg_info("art: the app's last compile was cut off by Megler's suspension or its going out of sight: not counted (%u so far)", (unsigned)cutoffs);
        } else {
            char *last = mg_sprintf("%.*s", (int)n, (const char *)before);
            cutoffs++;
            if (!mg_aot_cutoffs_write(cut_path, cutoffs, last)) mg_warn("art: %s could not be written", cut_path);
            mg_warn("art: the app's last compile was cut off by its process's end, %u time%s so far (%.*s)", (unsigned)cutoffs, cutoffs == 1 ? "" : "s",
                    (int)n, (const char *)before);
            free(last);
        }
    }
    level = mg_aot_level_for(cutoffs, mg_flag("art-aot-full"), mg_flag("art-aot-light"), &level_why);
    if (level != MG_AOT_FULL) filter = quicken;
    /* The app's DEX copied into its vdex as CompactDex or left as it is (k_compact_dex_apps): said in the stamp (" cdex"),
       ahead of the filter, so that a change of the choice either way compiles the app again -- neither stamp begins the
       other -- and every app that keeps the DEX as it is keeps the stamp it had. */
    compact = compact_dex_wanted(pkg, &compact_why);
    /*
     * What it is compiled for, by content where the root says it (framework/arm/boot.id, tools/android9-art-image.sh: the
     * boot image's, the framework's DEX and odex's SHA-256s) and the APK's DEX files by their CRC-32s: an update of Megler
     * that changed none of them compiles no app again, whatever its files' times (each install's own). Without boot.id,
     * by the files' sizes and times, as before.
     */
    {
        char *id_path = mg_sprintf("%s/framework/arm/boot.id", P.root);
        size_t id_size = 0;
        u8 *id = mg_file_read_all(id_path, &id_size);
        u64 dex = 0;
        /* (A large app by its own profile: the filter speed-profile and the profile's hash say so. A light compile has none.) */
        if (id) profile = app_profile(host_apk, &profile_size, &dex_bytes, &dex);
        if (level != MG_AOT_FULL) {
            free(profile);
            profile = NULL;
        }
        free(id_path);
        if (id && dex) {
            /* (And the splits compiled with it, by their names and DEX files.) */
            u64 splits = 0xcbf29ce484222325ull;
            int k;
            for (k = 0; k < P.nsplits; k++) {
                u64 one = apk_dex_id(P.split_hosts[k]);
                splits = fnv64(splits, P.split_names[k], strlen(P.split_names[k]));
                splits = fnv64(splits, &one, sizeof(one));
            }
            /* ("ctx2": splits compiled against their loader's paths, see below; those compiled before are compiled again.) */
            stamp = mg_sprintf("apk %llu dex %016llx splits %d %016llx%s libraries %016llx image %016llx%s filter %s", (unsigned long long)apk_st.size,
                               (unsigned long long)dex, P.nsplits, (unsigned long long)splits, P.nsplits ? " ctx2" : "", (unsigned long long)app_libraries_id(),
                               (unsigned long long)fnv64(0xcbf29ce484222325ull, id, id_size), compact ? " cdex" : "", filter + 18);
            if (profile) {
                /*
                 * By the profile, said so in the stamp -- unless a compile by it failed before: then as before, a very large
                 * app verified only, a large one compiled whole. (A compile by it that its process's end cut off is counted
                 * above: the light compile after two.)
                 */
                char *with = mg_sprintf("apk %llu dex %016llx splits %d %016llx%s libraries %016llx image %016llx%s filter %s profile %016llx",
                                        (unsigned long long)apk_st.size, (unsigned long long)dex, P.nsplits, (unsigned long long)splits,
                                        P.nsplits ? " ctx2" : "", (unsigned long long)app_libraries_id(),
                                        (unsigned long long)fnv64(0xcbf29ce484222325ull, id, id_size), compact ? " cdex" : "", speed_profile + 18,
                                        (unsigned long long)fnv64(0xcbf29ce484222325ull, profile, profile_size));
                size_t was_size = 0;
                char *was = (char *)mg_file_read_all(stamp_path, &was_size);
                bool fell = was && was_size > strlen(with) && !memcmp(was, with, strlen(with)) && has_text(was, was_size, ": dex2oat failed");
                free(was);
                if (fell) {
                    mg_warn("art: the app's compile by its own profile failed before: its DEX (%llu MB) %s", (unsigned long long)(dex_bytes >> 20),
                            dex_bytes >= VERY_LARGE_DEX ? "only verified" : "compiled whole");
                    free(profile);
                    profile = NULL;
                    free(with);
                } else {
                    free(stamp);
                    stamp = with;
                    filter = speed_profile;
                }
            }
            free(id);
            goto stamped;
        }
        free(id);
    }
    stamp = mg_sprintf("apk %llu %lld boot %llu %lld%s filter %s", (unsigned long long)apk_st.size, (long long)apk_st.mtime_ns,
                       (unsigned long long)boot_st.size, (long long)boot_st.mtime_ns, compact ? " cdex" : "", filter + 18);
    /* And the class path it is compiled against, Megler's framework: an update of Megler with another framework but the
       same boot image compiles the app again (its oat, checked against the old framework's DEX, would not be taken). */
    for (i = 0; i < (size_t)P.npaths; i++) {
        char *host = mg_fs_host_path(P.paths[i]), *more;
        mg_stat cp_st;
        bool have = host && mg_path_stat(host, &cp_st, NULL);
        more = mg_sprintf("%s cp %llu %lld", stamp, have ? (unsigned long long)cp_st.size : 0ull, have ? (long long)cp_st.mtime_ns : 0ll);
        free(host);
        free(stamp);
        stamp = more;
    }
    {
        char *more = mg_sprintf("%s dex", stamp);
        free(stamp);
        stamp = more;
    }
stamped:
    if (before && before_size > strlen(stamp) && !memcmp(before, stamp, strlen(stamp))) {
        /* What the stamp says came of this APK's compile: ": compiled in ...", ": dex2oat failed ...", ": ended unfinished ...",
           or a compile begun and not ended (mg_aot_stamp_cut, counted above) -- ": started" in the app's own start, ": started
           out of sight" (and "... again") in a process the shell started for it alone (megler_compile_ahead_only), which
           Windows may end before it is over, or the base compiled and its splits begun ("; splits started"). */
        const char *tail = (const char *)before + strlen(stamp);
        size_t tail_n = before_size - strlen(stamp);
        const bool cut = mg_aot_stamp_cut((const char *)before, before_size);
        while (tail_n && (tail[tail_n - 1] == '\n' || tail[tail_n - 1] == '\r')) tail_n--;
        if (tail_n >= 16 && !memcmp(tail + tail_n - 16, "; splits started", 16)) {
            /* The base compiled, and its splits begun and never ended (dex2oat ended the process): theirs go, maybe cut
               short; they run by the JIT. */
            char *line = mg_sprintf("%.*s; the splits' compile ended unfinished\n", (int)(before_size - (size_t)((const char *)before + before_size - (tail + tail_n)) - 16),
                                    (const char *)before);
            remove_split_oats(pkg);
            remove_swap(host_oat);
            mg_file_write_all(stamp_path, line, strlen(line));
            mg_warn("art: the app's splits were being compiled ahead of time when the process ended: their code goes, they run by the JIT");
            mg_info("art: the app's code: %s", line);
            snprintf(said, said_size, "%.*s", (int)tail_n > 2 ? (int)tail_n - 2 : 0, tail_n > 2 ? tail + 2 : "");
            result = MEGLER_COMPILED_ALREADY;
            free(line);
            goto out;
        } else if (cut && !here) {
            /* The app started after a compile of it -- the shell's out of sight, or one at a start with the flag
               art-aot-at-start -- whose process ended before it was over: its files, maybe cut short, go; it runs by the JIT,
               and Megler compiles it again (the compile counts that one, above). */
            char *vdex = mg_sprintf("%.*s.vdex", (int)(strlen(host_oat) - 4), host_oat);
            mg_path_remove(host_oat, NULL);
            mg_path_remove(vdex, NULL);
            remove_swap(host_oat);
            free(vdex);
            aot_wanted(pkg);
            mg_warn("art: the app's code was being compiled when that process ended, before it was over: it runs by the JIT; Megler "
                    "compiles it again");
            snprintf(said, said_size, "a compile was not over: the app runs by the JIT");
            goto out;
        } else if (!cut) {
            mg_info("art: the app's code: %.*s", (int)before_size, (const char *)before);
            snprintf(said, said_size, "%.*s", (int)tail_n > 2 ? (int)tail_n - 2 : 0, tail_n > 2 ? tail + 2 : "");
            result = MEGLER_COMPILED_ALREADY;
            goto out;
        }
        /* (Begun and cut off, counted above: compiled again now, light where it was cut off too often.) */
        retry = true;
    }
    /*
     * Not compiled at all any more: its compiles were cut off too often (mg_aot_level_for). Said so in the stamp, which the
     * next look finds as it is (above); the app runs interpreted and by the JIT.
     */
    if (level == MG_AOT_NONE) {
        if (here) {
            char *vdex = mg_sprintf("%.*s.vdex", (int)(strlen(host_oat) - 4), host_oat);
            char *line = mg_sprintf("%s: ended unfinished, run interpreted and by the JIT\n", stamp);
            mg_path_remove(host_oat, NULL);
            mg_path_remove(vdex, NULL);
            remove_swap(host_oat);
            mg_file_write_all(stamp_path, line, strlen(line));
            free(vdex);
            free(line);
        }
        mg_warn("art: the app's code is not compiled ahead of time any more: %s; it runs interpreted and by the JIT (the flags "
                "art-aot-full and art-aot-light compile it)", level_why);
        snprintf(said, said_size, "not compiled ahead of time: %s", level_why);
        result = only ? MEGLER_COMPILE_FAILED : MEGLER_COMPILE_NONE;
        goto out;
    }
    /*
     * Not compiled for this APK, boot image and framework yet. At the app's own start it is not compiled now -- dex2oat
     * took TikTok Lite 31 s before its first frame (0.1.0.929) -- but by Megler, which starts the app's package out of
     * sight for that alone when it installs or updates the app (megler_compile_ahead_only), and here, said wanted, at its
     * next look (ui/SeparateApps.cpp). The app runs interpreted and by the JIT meanwhile. The flag art-aot-at-start: compiled
     * at the start, as before.
     */
    if (!only && !mg_flag("art-aot-at-start")) {
        aot_wanted(pkg);
        mg_info("art: the app's code is not compiled ahead of time yet: it runs by the JIT; Megler compiles it out of sight "
                "(the flag art-aot-at-start: now, before the app starts)");
        snprintf(said, said_size, "not compiled yet: Megler compiles it out of sight");
        goto out;
    }
    if (!(lib = mg_ld_load_runtime("libdex2oat.so")) || !mg_ld_init(lib) || !(entry = (mg_addr)mg_ld_sym(lib, "MeglerDex2oatInProcess"))) {
        mg_warn("art: the app's code is not compiled ahead of time: libdex2oat.so did not load");
        snprintf(said, said_size, "libdex2oat.so did not load");
        result = MEGLER_COMPILE_FAILED;
        goto out;
    }
    /* The context the app's class loader gives its base at run time: its shared libraries ahead of it (absolute, as the
       loader names them: android.test.base, Apache's HTTP client), then Megler's framework, its parent's. Without the
       libraries ART took the code for another context's and ran the app's DEX without it (the test app splits). */
    ctx = mg_sprintf("--class-loader-context=PCL[%s];PCL[", g_app_libraries ? g_app_libraries : "");
    for (i = 0; i < (size_t)P.npaths; i++) {
        char *c = mg_sprintf("%s%s%s", ctx, i ? ":" : "", P.paths[i]);
        free(ctx);
        ctx = c;
    }
    {
        char *c = mg_sprintf("%s]", ctx);
        free(ctx);
        ctx = c;
    }
    /* dex2oat reads the APK from its folder, mounted for it (/data/app/<package>-1 is not a path yet this early), and
       records it under the path the app's class loader opens it by. */
    {
        const char *slash = strrchr(host_apk, '/'), *back = strrchr(host_apk, '\\');
        if (back > slash) slash = back;
        if (!slash) {
            mg_warn("art: the app's code is not compiled ahead of time: its APK's path %s has no folder", host_apk);
            snprintf(said, said_size, "the APK's path has no folder");
            result = MEGLER_COMPILE_FAILED;
            goto out;
        }
        {
            char *dir = mg_sprintf("%.*s", (int)(slash - host_apk), host_apk);
            mg_fs_mount("/data/megler-aot", dir);
            free(dir);
        }
        apk_arg = mg_sprintf("--dex-file=/data/megler-aot/%s", slash + 1);
    }
    {
        /* Said before it begins, so that an app ended during the compile is known for it at its next start (above). */
        {
            char *line = mg_sprintf("%s: started%s", stamp, !only ? "" : retry ? " out of sight again" : " out of sight");
            mg_file_write_all(stamp_path, line, strlen(line));
            free(line);
        }
        /* The app's own profile beside the code it is for, where dex2oat reads it (app_profile). */
        if (profile) {
            profile_guest = mg_sprintf("%.*s.prof", (int)(strlen(oat) - 4), oat);
            profile_host = mg_sprintf("%.*s.prof", (int)(strlen(host_oat) - 4), host_oat);
            if (!mg_file_write_all(profile_host, profile, profile_size)) {
                mg_warn("art: the app's profile could not be written beside its code: its DEX (%llu MB) %s", (unsigned long long)(dex_bytes >> 20),
                        dex_bytes >= VERY_LARGE_DEX ? "only verified" : "compiled whole");
                free(profile_guest);
                profile_guest = NULL;
                filter = speed;
            } else {
                mg_info("art: the app's DEX is %s (%llu MB): compiled by its own profile (assets/dexopt/baseline.prof, %u bytes), "
                        "its hot methods, the rest verified and quickened", dex_bytes >= VERY_LARGE_DEX ? "very large" : "large",
                        (unsigned long long)(dex_bytes >> 20), (unsigned)profile_size);
            }
        } else if (dex_bytes >= VERY_LARGE_DEX) {
            /* (A light compile leaves the profile out: dex2oat makes quicken verify for a very large app as well.) */
            mg_info("art: the app's DEX is very large (%llu MB) and %s: only verified", (unsigned long long)(dex_bytes >> 20),
                    level == MG_AOT_LIGHT ? "its compile is light, its profile left out" : "the app has no profile of Android 9's kind");
        }
        if (compact) {
            /*
             * As CompactDex a very large app's DEX looks small to dex2oat, which weighs it by its files' headers -- a
             * CompactDex file's size there leaves out the data its files share (Facebook 583's 22 files: 30.7 MB of 156)
             * -- and would compile all of it, what took Facebook's dex2oat past the 32-bit address space before
             * (VERY_LARGE_DEX): so without a profile it is only verified, said so here, as dex2oat would have done.
             */
            if (!dex_bytes) dex_bytes = apk_dex_bytes(host_apk);
            if (!profile_guest && dex_bytes >= VERY_LARGE_DEX) filter = "--compiler-filter=verify";
            mg_info("art: the app's DEX (%llu MB) goes into its vdex as CompactDex (%s)%s", (unsigned long long)(dex_bytes >> 20), compact_why,
                    !profile_guest && dex_bytes >= VERY_LARGE_DEX ? ", very large: only verified" : "");
        }
        mg_info("art: the app's code is compiled ahead of time now, once (%s, %llu KB): dex2oat%s%s", loc, (unsigned long long)(apk_st.size >> 10),
                level == MG_AOT_LIGHT ? ", light (quickened only): " : "", level == MG_AOT_LIGHT ? level_why : "");
        /* dex2oat's threads, heap and swap file by the phone's memory (mg_aot.c, mg_aot_plan_for). */
        mg_aot_plan_here(&plan, plan_said, sizeof(plan_said));
        mg_info("art: dex2oat by %s", plan_said);
        /*
         * (The swap file for an app of 20 MB of DEX or more, as installd's dex2oat takes it, said by Megler: dex2oat's own
         * check, UseSwap, found Spotify's 17 files and 88 MB too few once its profile had them laid out, and kept its
         * code in its memory -- 74 MB of malloc at the compile's end against 56 with the swap file, under qemu.)
         */
        if (plan.swap && !plan.swap_always) {
            if (!dex_bytes) dex_bytes = apk_dex_bytes(host_apk);
            plan.swap_always = dex_bytes >= SWAP_DEX;
        }
        if (plan.swap) {
            /* The swap file beside the code, as the vdex: opened here, handed over open (--swap-fd), as installd does; one a
               compile cut off left goes first. O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, guest values. */
            swap_guest = mg_sprintf("%.*s.swap", (int)(strlen(oat) - 4), oat);
            swap_host = mg_sprintf("%.*s.swap", (int)(strlen(host_oat) - 4), host_oat);
            mg_path_remove(swap_host, NULL);
            swap_fd = mg_guest_open(swap_guest, 02 | 0100 | 01000 | 02000000, 0600);
            if (swap_fd < 0) mg_warn("art: dex2oat's swap file %s could not be made: it keeps the code it compiles in its memory", swap_guest);
        }
        /* And the compile process's memory said at its start, its peak and its end (mg_aot.c, the watch). */
        mg_aot_watch_begin(pkg);
        t0 = mg_time_monotonic_ns();
        rc = dex2oat_one(entry, apk_arg + 11, loc, oat, ctx, NULL, profile_guest, filter, boot_option, locations_option, compact, &plan, swap_fd);
        if (profile_host) mg_path_remove(profile_host, NULL);
        if (swap_fd >= 0) {
            /* (dex2oat closes it as it ends, or as it takes no swap -- a small app; closed here where it did not.) */
            char *still = mg_fd_file_path(swap_fd, NULL);
            if (still && !strcmp(still, swap_guest)) mg_guest_close(swap_fd);
            free(still);
        }
        if (swap_host) mg_path_remove(swap_host, NULL);
    }
    {
        mg_stat oat_st;
        bool made = rc == 0 && mg_path_stat(host_oat, &oat_st, NULL) && oat_st.size > 0;
        char *line = mg_sprintf("%s: %s in %.1f s%s\n", stamp, made ? "compiled" : "dex2oat failed", (double)(mg_time_monotonic_ns() - t0) / 1e9,
                                made ? "" : ", run interpreted and by the JIT");
        /* (And the vdex's size where the DEX went into it as CompactDex: the addresses the app's DEX takes at its start now.) */
        char vdex_kb[64] = "";
        if (made && compact) {
            char *vdex = mg_sprintf("%.*s.vdex", (int)(strlen(host_oat) - 4), host_oat);
            mg_stat vdex_st;
            if (mg_path_stat(vdex, &vdex_st, NULL)) snprintf(vdex_kb, sizeof(vdex_kb), ", its DEX in a vdex of %llu KB as CompactDex", (unsigned long long)(vdex_st.size >> 10));
            free(vdex);
        }
        if (made) mg_info("art: the app's code compiled ahead of time in %.1f s: %llu KB (%s)%s", (double)(mg_time_monotonic_ns() - t0) / 1e9,
                          (unsigned long long)(oat_st.size >> 10), oat, vdex_kb);
        else mg_warn("art: dex2oat did not compile the app's code (%d): it runs interpreted and by the JIT; not tried again for this APK", (int)rc);
        mg_file_write_all(stamp_path, line, strlen(line));
        if (made) snprintf(said, said_size, "compiled in %.1f s, %llu KB%s%s", (double)(mg_time_monotonic_ns() - t0) / 1e9, (unsigned long long)(oat_st.size >> 10),
                           vdex_kb, level == MG_AOT_LIGHT ? ", light (quickened only)" : "");
        else snprintf(said, said_size, "dex2oat failed (%d)", (int)rc);
        result = made ? MEGLER_COMPILED : MEGLER_COMPILE_FAILED;
        /* (Compiled whole after one cut off, or by the flag art-aot-full: none counted from now on.) */
        if (made && level == MG_AOT_FULL && cutoffs) {
            mg_aot_cutoffs_write(cut_path, 0, NULL);
            mg_info("art: the app's compile was cut off %u time%s before and is whole now: none counted any more", (unsigned)cutoffs, cutoffs == 1 ? "" : "s");
        }
        free(line);
    }
    /*
     * The app's splits with code on its class loader after its base (mg_artvm_note_split), each as Android's installd
     * compiles a split: against the base and the splits before it on the loader, into the dalvik cache under its own
     * path. Without, ART ran dex2oat for each as the app loaded it -- execv, which fails here -- and verified its classes
     * in the app's start (TikTok Lite's 7 feature splits, 0.1.0.929). The context names them by the paths the loader has
     * them by, mounted for the compile: named relative to their folder (--classpath-dir), ART matched "base.apk" but not
     * "base.apk!classes2.dex" against the loader's ".../base.apk!classes2.dex" (OatFile::ResolveRelativeEncodedDexLocation
     * compares the base alone with the whole path), and took each split's code only after a check of every class for
     * collisions (0.1.0.934).
     */
    if (result == MEGLER_COMPILED && P.nsplits) {
        const u64 ts = mg_time_monotonic_ns();
        char *base_path = mg_sprintf("/data/app/%s-1/base.apk", pkg);
        char *on_loader = g_app_libraries ? mg_sprintf("%s:%s", g_app_libraries, base_path) : mg_strdup(base_path), *base_line;
        int compiled = 0, tried = 0, k;
        mg_fs_mount(base_path, host_apk);
        free(base_path);
        /* (Said before they begin, as the base's compile is: one the process ended during is known at the next start.) */
        base_line = mg_sprintf("%s: %s; splits started", stamp, said);
        mg_file_write_all(stamp_path, base_line, strlen(base_line));
        free(base_line);
        for (k = 0; k < P.nsplits; k++) {
            char *file, *guest, *location, *split_oat, *split_ctx;
            i32 split_rc;
            if (!apk_has_dex(P.split_hosts[k])) continue;
            file = mg_sprintf("split_%s.apk", P.split_names[k]);
            location = mg_sprintf("/data/app/%s-1/%s", pkg, file);
            guest = mg_strdup(location);
            split_oat = mg_sprintf("/data/dalvik-cache/arm/data@app@%s-1@%s@classes.dex", pkg, file);
            split_ctx = mg_sprintf("--class-loader-context=PCL[%s];%s", on_loader, strchr(ctx, ';') + 1);
            mg_fs_mount(guest, P.split_hosts[k]);
            tried++;
            /* (As CompactDex a very large split is only verified, as the base is.) */
            split_rc = dex2oat_one(entry, guest, location, split_oat, split_ctx, NULL, NULL,
                                   level != MG_AOT_FULL ? quicken : compact && apk_dex_bytes(P.split_hosts[k]) >= VERY_LARGE_DEX ? "--compiler-filter=verify" : speed,
                                   boot_option, locations_option, compact, &plan, -1);
            if (split_rc == 0) compiled++;
            else mg_warn("art: dex2oat did not compile the split %s (%d): it runs interpreted and by the JIT", P.split_names[k], (int)split_rc);
            {
                char *more = mg_sprintf("%s:%s", on_loader, location);
                free(on_loader);
                on_loader = more;
            }
            free(file); free(guest); free(location); free(split_oat); free(split_ctx);
        }
        if (tried) {
            mg_info("art: %d of the app's %d splits with code compiled ahead of time in %.1f s", compiled, tried, (double)(mg_time_monotonic_ns() - ts) / 1e9);
            {
                size_t n = strlen(said);
                if (n < said_size) snprintf(said + n, said_size - n, "; %d of %d splits", compiled, tried);
            }
        }
        {
            char *line = mg_sprintf("%s: %s\n", stamp, said);
            mg_file_write_all(stamp_path, line, strlen(line));
            free(line);
        }
        free(on_loader);
    }
    mg_aot_watch_end();
    /* The boot image's addresses, given up by dex2oat's runtime, held again for the app's. */
    mg_mmap_hold_for_art_again();
out:
    free(loc); free(host_apk); free(oat); free(host_oat); free(stamp_path); free(stamp); free(ctx); free(boot_oat);
    free(oat_arg); free(apk_arg); free(loc_arg); free(before); free(profile); free(profile_guest); free(profile_host);
    free(cut_path); free(swap_guest); free(swap_host);
    return result;
}


/*
 * Google Play services' code compiled ahead of time once for every app. In an app's process GmsCore runs from
 * /system/priv-app/GmsCore (its APK and splits, the shared folder's copies: mg_java.c, mount_apk), and ART had no compiled
 * code of it: every class of it the app's process used was verified as it was first used, every start -- TikTok Lite's
 * log said 461 verifications of 100 ms or more in its first two and a half minutes, 281 s in all (0.1.0.929), on threads
 * beside the app's. The first app compiled out of sight after an install or update (megler_compile_ahead_only) compiles
 * them, quickened (verified, the DEX made faster to interpret; the JIT compiles what runs often), into
 * <shared>/aot/gms-<id>/oat/arm, <id> naming the APKs' DEX files, the boot image and the framework (boot.id): every
 * app's start mounts that as /system/priv-app/GmsCore/oat, where ART takes an APK's odex from (mg_artvm_gms_mount).
 * Compiled against Megler's framework as the class loader's parent, as an app's base is. Twice tried at most for one
 * <id> (a process ended during it, or dex2oat failed), then left; the folders of other ids go once one is compiled.
 */
static char *g_gms_apk, *g_gms_splits_dir, *g_gsf_apk;

void mg_artvm_note_gsf(const char *host_apk)
{
    free(g_gsf_apk);
    g_gsf_apk = host_apk && host_apk[0] ? mg_strdup(host_apk) : NULL;
}

void mg_artvm_note_gms(const char *host_apk, const char *splits_dir)
{
    free(g_gms_apk);
    free(g_gms_splits_dir);
    g_gms_apk = host_apk && host_apk[0] ? mg_strdup(host_apk) : NULL;
    g_gms_splits_dir = splits_dir && splits_dir[0] ? mg_strdup(splits_dir) : NULL;
}

/* A split's name as mount_gms_splits makes its guest path, /system/priv-app/GmsCore/split_<name>.apk: from its file's name. */
static void gms_split_name(const char *path, char *name, size_t cap)
{
    const char *slash = strrchr(path, '/'), *back = strrchr(path, '\\');
    const char *file = back && (!slash || back > slash) ? back + 1 : slash ? slash + 1 : path;
    size_t len;
    if (!strncmp(file, "split_", 6)) file += 6;
    mg_strlcpy(name, file, cap);
    len = strlen(name);
    if (len > 4 && !strcmp(name + len - 4, ".apk")) name[len - 4] = 0;
}

/* The folder of Google Play services' compiled code for these APKs, boot image and framework; NULL where none is had. */
static char *gms_oat_dir(void)
{
    char *aot, *id_path, **paths = NULL, *dir;
    u8 *id;
    size_t id_size = 0;
    u64 h, one;
    int n, i;
    if (!g_gms_apk || !P.root || !(aot = aot_folder())) return NULL;
    id_path = mg_sprintf("%s/framework/arm/boot.id", P.root);
    id = mg_file_read_all(id_path, &id_size);
    free(id_path);
    one = id ? apk_dex_id(g_gms_apk) : 0;
    if (!id || !one) {
        free(id);
        free(aot);
        return NULL;
    }
    h = fnv64(0xcbf29ce484222325ull, id, id_size);
    free(id);
    h = fnv64(h, &one, sizeof(one));
    n = g_gms_splits_dir ? mg_apk_list_splits(g_gms_splits_dir, &paths) : 0;
    for (i = 0; i < n; i++) {
        char name[96];
        gms_split_name(paths[i], name, sizeof(name));
        one = apk_dex_id(paths[i]);
        h = fnv64(h, name, strlen(name));
        h = fnv64(h, &one, sizeof(one));
    }
    mg_apk_free_list(paths, n);
    if (g_gsf_apk) {
        one = apk_dex_id(g_gsf_apk);
        h = fnv64(h, "gsf", 3);
        h = fnv64(h, &one, sizeof(one));
    }
    dir = mg_sprintf("%s/gms-%016llx", aot, (unsigned long long)h);
    free(aot);
    return dir;
}

void mg_artvm_gms_mount(void)
{
    char *dir = gms_oat_dir(), *done, *oat;
    mg_stat st;
    if (!dir) return;
    done = mg_sprintf("%s/done", dir);
    oat = mg_sprintf("%s/oat", dir);
    if (mg_path_stat(done, &st, NULL)) {
        char *gsf = mg_sprintf("%s/gsf/oat", dir);
        mg_fs_mount("/system/priv-app/GmsCore/oat", oat);
        if (g_gsf_apk && mg_path_stat(gsf, &st, NULL)) mg_fs_mount("/system/priv-app/GoogleServicesFramework/oat", gsf);
        mg_info("art: Google Play services' code compiled ahead of time is taken from %s", oat);
        free(gsf);
    }
    free(done);
    free(oat);
    free(dir);
}

/* The other ids' folders, once one is compiled: older Google Play services, or another boot image or framework. */
struct gms_old {
    const char *aot, *keep;
};

/* A folder's files and folders taken away, and then the folder (the depth of a gms-<id> folder's: two). */
static MG_HOSTCB void remove_one(const char *name, bool is_dir, void *user);

static void remove_tree(const char *path)
{
    mg_path_list(path, remove_one, (void *)path, NULL);
    mg_path_rmdir(path, NULL);
}

static MG_HOSTCB void remove_one(const char *name, bool is_dir, void *user)
{
    char *path = mg_sprintf("%s/%s", (const char *)user, name);
    if (is_dir) remove_tree(path);
    else mg_path_remove(path, NULL);
    free(path);
}

static MG_HOSTCB void gms_old_one(const char *name, bool is_dir, void *user)
{
    struct gms_old *o = (struct gms_old *)user;
    char *path;
    if (!is_dir || strncmp(name, "gms-", 4) || !strcmp(name, o->keep)) return;
    path = mg_sprintf("%s/%s", o->aot, name);
    remove_tree(path);
    mg_info("art: Google Play services' compiled code for other APKs, or another boot image or framework, removed (%s)", name);
    free(path);
}

static void compile_gms(const char *boot_option, const char *locations_option, char *said, size_t said_size)
{
    static const char filter[] = "--compiler-filter=quicken";
    char *dir = gms_oat_dir(), *done = NULL, *tries_path = NULL, *arm = NULL, **paths = NULL, *ctx = NULL;
    mg_lib *lib;
    mg_addr entry;
    u8 *tries_text = NULL;
    size_t tries_size = 0, n_said;
    int tries = 0, n = 0, i, made = 0, tried = 0;
    mg_stat st;
    mg_aot_plan plan;
    char plan_said[320];
    u64 t0 = mg_time_monotonic_ns();
    if (!dir) return;
    done = mg_sprintf("%s/done", dir);
    if (mg_path_stat(done, &st, NULL)) goto out;
    tries_path = mg_sprintf("%s/tries", dir);
    tries_text = mg_file_read_all(tries_path, &tries_size);
    if (tries_text && tries_size) tries = atoi((const char *)tries_text);
    if (tries >= 2) {
        mg_warn("art: Google Play services' code was not compiled ahead of time in 2 tries for these APKs: left to run as it is");
        goto out;
    }
    arm = mg_sprintf("%s/oat/arm", dir);
    if (!mg_path_mkdirs(arm)) goto out;
    if (!(lib = mg_ld_load_runtime("libdex2oat.so")) || !mg_ld_init(lib) || !(entry = (mg_addr)mg_ld_sym(lib, "MeglerDex2oatInProcess"))) goto out;
    /* (Megler's framework as the class loader's parent, as for an app's base: GmsCore's classes extend its.) */
    ctx = mg_strdup("--class-loader-context=PCL[];PCL[");
    for (i = 0; i < P.npaths; i++) {
        char *c = mg_sprintf("%s%s%s", ctx, i ? ":" : "", P.paths[i]);
        free(ctx);
        ctx = c;
    }
    {
        char *c = mg_sprintf("%s]", ctx);
        free(ctx);
        ctx = c;
    }
    {
        char line[16];
        snprintf(line, sizeof(line), "%d", tries + 1);
        mg_file_write_all(tries_path, line, strlen(line));
    }
    mg_fs_mount("/data/megler-aot-gms", dir);
    mg_fs_mount("/data/megler-aot/GmsCore.apk", g_gms_apk);
    mg_info("art: Google Play services' code is compiled ahead of time now, once for every app (%s)", dir);
    /* (dex2oat's threads and heap by the phone's memory, as for an app's; no swap file: quickened, it compiles no code.) */
    mg_aot_plan_here(&plan, plan_said, sizeof(plan_said));
    plan.swap = false;
    mg_info("art: dex2oat by %s", plan_said);
    mg_aot_watch_begin("Google Play services");
    tried++;
    if (dex2oat_one(entry, "/data/megler-aot/GmsCore.apk", "/system/priv-app/GmsCore/GmsCore.apk", "/data/megler-aot-gms/oat/arm/GmsCore.odex", ctx,
                    NULL, NULL, filter, boot_option, locations_option, false, &plan, -1) == 0)
        made++;
    n = g_gms_splits_dir ? mg_apk_list_splits(g_gms_splits_dir, &paths) : 0;
    for (i = 0; i < n; i++) {
        char name[96], *guest, *location, *oat;
        if (!apk_has_dex(paths[i])) continue;
        gms_split_name(paths[i], name, sizeof(name));
        guest = mg_sprintf("/data/megler-aot/gms_split_%s.apk", name);
        location = mg_sprintf("/system/priv-app/GmsCore/split_%s.apk", name);
        oat = mg_sprintf("/data/megler-aot-gms/oat/arm/split_%s.odex", name);
        mg_fs_mount(guest, paths[i]);
        tried++;
        if (dex2oat_one(entry, guest, location, oat, ctx, NULL, NULL, filter, boot_option, locations_option, false, &plan, -1) == 0) made++;
        free(guest);
        free(location);
        free(oat);
    }
    mg_apk_free_list(paths, n);
    /* (And Google Services Framework's, beside its APK at /system/priv-app/GoogleServicesFramework.) */
    if (g_gsf_apk && apk_has_dex(g_gsf_apk)) {
        char *gsf = mg_sprintf("%s/gsf/oat/arm", dir);
        if (mg_path_mkdirs(gsf)) {
            mg_fs_mount("/data/megler-aot/GoogleServicesFramework.apk", g_gsf_apk);
            tried++;
            if (dex2oat_one(entry, "/data/megler-aot/GoogleServicesFramework.apk", "/system/priv-app/GoogleServicesFramework/GoogleServicesFramework.apk",
                            "/data/megler-aot-gms/gsf/oat/arm/GoogleServicesFramework.odex", ctx, NULL, NULL, filter, boot_option, locations_option, false,
                            &plan, -1) == 0)
                made++;
        }
        free(gsf);
    }
    {
        char *line = mg_sprintf("%d of %d APKs of Google Play services compiled in %.1f s\n", made, tried, (double)(mg_time_monotonic_ns() - t0) / 1e9);
        mg_info("art: %.*s", (int)strlen(line) - 1, line);
        if (made) {
            const char *slash = strrchr(dir, '/');
            struct gms_old o;
            char *aot = mg_sprintf("%.*s", (int)(slash - dir), dir);
            mg_file_write_all(done, line, strlen(line));
            o.aot = aot;
            o.keep = slash + 1;
            mg_path_list(aot, gms_old_one, &o, NULL);
            free(aot);
        }
        n_said = strlen(said);
        if (n_said < said_size) snprintf(said + n_said, said_size - n_said, "; Google Play services: %d of %d APKs", made, tried);
        free(line);
    }
    mg_aot_watch_end();
    /* The boot image's addresses, given up by dex2oat's runtime, held again (as after compile_app). */
    mg_mmap_hold_for_art_again();
out:
    free(dir);
    free(done);
    free(tries_path);
    free(tries_text);
    free(arm);
    free(ctx);
}

bool mg_artvm_prepare(const char *root)
{
    if (P.routed) return true;
    P.routed = true;
    P.root = mg_strdup(root);
    /* libopenjdkjvm.so is ART's own then, not the system library whose JVM_* Megler's runtime answers. */
    mg_bionic_set_art_runtime(true);
    mg_info("art: Android's own runtime (ART) is to run the app's Java (the flag art), started when first needed");
    return true;
}

void mg_artvm_note_split(const char *host_path, const char *name)
{
    if (!host_path || !name || P.nsplits >= (int)MG_COUNT(P.split_hosts)) return;
    P.split_hosts[P.nsplits] = mg_strdup(host_path);
    P.split_names[P.nsplits] = mg_strdup(name);
    P.nsplits++;
}

bool mg_artvm_add_apk(const char *host_path)
{
    /* The app's APK and splits: loaded by the app's own PathClassLoader (AppRunner's), as on Android, not the system's. */
    if (P.app) {
        if (!P.apk) P.apk = mg_strdup(host_path);
        return true;
    }
    return mg_artvm_add_path(host_path);
}

bool mg_artvm_add_path(const char *host_path)
{
    mg_stat st;
    const char *dot = strrchr(host_path, '.');
    char *guest;
    if (!mg_path_stat(host_path, &st, NULL) || st.is_dir) return false;
    if (A.on) {
        mg_warn("art: %s comes after ART started: not on its class path yet", host_path);
        return false;
    }
    /*
     * Each seen by ART under a path of its own (the driver's are host paths): /system/megler-art/<its file's name>, or
     * <n>-<name> where the name is taken. And its code compiled ahead of time where the root has it beside the file, as
     * Android has an odex (tools/android9-art-image.sh: <folder>/oat/arm/<name>.odex and .vdex, compiled for that same
     * path): mounted where ART looks for it, /system/megler-art/oat/arm/.
     */
    {
        const char *slash = strrchr(host_path, '/'), *base = slash ? slash + 1 : host_path;
        const char *bslash = strrchr(base, '\\');
        int i;
        bool taken = false;
        if (bslash) base = bslash + 1;
        guest = mg_sprintf("/system/megler-art/%s", base);
        for (i = 0; i < P.npaths && !taken; i++) taken = !strcmp(P.paths[i], guest);
        if (taken || !dot || strlen(dot) > 5) {
            free(guest);
            guest = mg_sprintf("/system/megler-art/%d%s", P.npaths, dot && strlen(dot) <= 5 ? dot : ".apk");
        } else {
            char *stem = mg_strdup(base), *folder = mg_strdup(host_path), *e;
            const char *kinds[] = {"odex", "vdex"};
            stem[strlen(stem) - strlen(dot)] = 0;
            folder[base - host_path] = 0;
            for (i = 0; i < 2; i++) {
                char *host = mg_sprintf("%soat/arm/%s.%s", folder, stem, kinds[i]);
                if (mg_path_stat(host, &st, NULL) && !st.is_dir) {
                    e = mg_sprintf("/system/megler-art/oat/arm/%s.%s", stem, kinds[i]);
                    mg_fs_mount_host_file(e, host);
                    if (i == 0) mg_info("art: %s compiled ahead of time (%s)", base, e);
                    free(e);
                }
                free(host);
            }
            free(stem);
            free(folder);
        }
    }
    mg_fs_mount_host_file(guest, host_path);
    P.paths = (char **)realloc(P.paths, sizeof(char *) * (size_t)(P.npaths + 1));
    P.paths[P.npaths++] = guest;
    return true;
}

void mg_artvm_app_follows(void) { P.app = true; }

/*
 * A shared library of the app's (org.apache.http.legacy, android.test.base): on the app's own class loader, ahead of its
 * APK, as Android's package manager puts it (the framework's megler.AppRunner asks for them: Native.appLibraryPaths), not
 * on the framework's class path -- the library's classes are the app's loader's.
 */

bool mg_artvm_add_app_library(const char *host_path)
{
    static int n;
    mg_stat st;
    const char *dot = strrchr(host_path, '.');
    char *guest, *joined;
    if (!mg_path_stat(host_path, &st, NULL) || st.is_dir) return false;
    guest = mg_sprintf("/system/megler-art/library-%d%s", n++, dot && strlen(dot) <= 5 ? dot : ".dex");
    mg_fs_mount_host_file(guest, host_path);
    joined = g_app_libraries ? mg_sprintf("%s:%s", g_app_libraries, guest) : mg_strdup(guest);
    free(g_app_libraries);
    {
        char *hosts = g_app_library_hosts ? mg_sprintf("%s\n%s", g_app_library_hosts, host_path) : mg_strdup(host_path);
        free(g_app_library_hosts);
        g_app_library_hosts = hosts;
    }
    free(guest);
    g_app_libraries = joined;
    return true;
}

const char *mg_artvm_app_libraries(void) { return g_app_libraries; }

/*
 * The app's string constants given to its code as others (mg_dvm_string_swap_add: the flag string-swap-<old>=<new>, a
 * compatibility profile's), told to ART's class linker before the runtime is made: libart's MeglerStringSwapAdd
 * (tools/android9-art/patch-art.py, "swaphelpers"), which gives one wherever a DEX file's string becomes an object -- the
 * interpreter's const-string, compiled code's .bss entries and runtime calls, the JIT's compile -- and calls
 * MeglerStringSwapped the first time each is given, for the log. Never in dex2oat (compile_app): the code it compiles for
 * an app holds none of the app's strings ("stringbss"), so the oat is the same with the flag or without.
 */
bool mg_dvm_string_swap_at(int i, const char **from, const char **to, const char **why);
typedef int (*f_i_ss)(const char *, const char *);
static int g_art_swap_of[4];  /* by ART's index: Megler's */

static void art_string_swapped(int i, const char *location)
{
    const char *from, *to, *why;
    if (i >= 0 && i < (int)MG_COUNT(g_art_swap_of) && mg_dvm_string_swap_at(g_art_swap_of[i], &from, &to, &why))
        mg_info("strings: a string %s names was given as \"%s\": \"%s\" of %s (ART; said once)", why, to, from, location ? location : "?");
}

static void string_swaps_to_art(mg_lib *art)
{
    const char *from, *to, *why;
    void **said = (void **)mg_ld_sym(art, "MeglerStringSwapped");
    mg_addr add = (mg_addr)mg_ld_sym(art, "MeglerStringSwapAdd");
    int i;
    for (i = 0; mg_dvm_string_swap_at(i, &from, &to, &why); i++) {
        int at;
        if (!add || !said) {
            mg_warn("strings: this ART gives no string constant as another (no MeglerStringSwapAdd: tools/android9-art/patch-art.py, "
                    "\"stringswap\"): \"%s\" stays itself (%s)", from, why);
            continue;
        }
        *said = (void *)art_string_swapped;
        at = MG_GFN(f_i_ss, add)(from, to);
        if (at >= 0 && at < (int)MG_COUNT(g_art_swap_of)) g_art_swap_of[at] = i;
        else mg_warn("strings: ART took no more strings to give as others: \"%s\" stays itself (%s)", from, why);
    }
}

typedef struct { const char *option; void *extra; } jvm_option;
typedef struct { i32 version, n; jvm_option *options; u8 ignore_unrecognized; } jvm_init_args;

static bool create_vm(void)
{
    static const char *const boot[] = { "core-oj", "core-libart", "conscrypt", "okhttp", "bouncycastle", "apache-xml" };
    char *lib_dir, *path, *boot_path, *boot_locations, *class_path;
    jvm_option options[28];
    jvm_init_args args;
    mg_lib *art;
    void *create, *vm = NULL, *env = NULL;
    mg_stat st;
    size_t i, at;
    int n = 0, rc;
    P.starting = true;
    mg_fs_mount("/system", P.root);
    /* ART's own libraries in a folder of their own, ahead of the root's lib (which has Megler's stand-in libart.so for its
       runtime): both are the runtime's, never an app's (ld/mg_ld.h) -- as Android's linker keeps the system's namespace,
       /proc/self/maps naming them /system/lib/<name> -- and what they open by name is found there (libdl's open_from). */
    lib_dir = mg_sprintf("%s/lib-art", P.root);
    mg_ld_add_runtime_dir(lib_dir);
    lib_dir[strlen(lib_dir) - 4] = 0;
    mg_ld_add_runtime_dir(lib_dir);
    free(lib_dir);
    art = mg_ld_load_runtime("libart.so");
    /* ART's fault handler, for the faults of its implicit null and stack-overflow checks that the layer does not repair
       (bionic/mg_libc_misc.c, mg_signal_runtime_fault; tools/android9-art/sigchain.cc). Its handlers are there once the
       runtime's fault manager is made (Runtime::Init); before that it takes no fault. */
    if (art) mg_signal_set_runtime_handler((mg_addr)mg_ld_sym(art, "MeglerHandleFault"));
    if (art) A.set_app_loader = (mg_addr)mg_ld_sym(art, "MeglerSetAppLoader");
    /*
     * A Java thread's stack: STACK_EXTRA_KB more than it asks for, not ART's 1 MB (tools/android9-art/patch-art.py,
     * stackextradef): the 1 MB each held 213 MB of Facebook's 2 GB of addresses on 0.1.0.938. The flag art-stack-1m: 1 MB,
     * as ART has it; art-stack-kb-<N>: N KB.
     */
    if (art) {
        mg_addr set = (mg_addr)mg_ld_sym(art, "MeglerSetNativeStackExtra");
        u32 kb = STACK_EXTRA_KB;
        if (mg_flag("art-stack-1m")) kb = 1024;
        mg_flags_each("art-stack-kb-", stack_kb_flag, &kb);
        if (set) {
            MG_GFN(void (*)(u32), set)(kb << 10);
            mg_info("art: a Java thread's stack is what it asks for and %u KB more%s", (unsigned)kb,
                    kb >= 1024 ? "" : "; one the app sized itself, a GL or render thread, 1024 KB more");
        }
    }
    if (art) A.gc_totals = (mg_addr)mg_ld_sym(art, "MeglerGcTotals");
    if (art) A.throwable_loader = (mg_addr)mg_ld_sym(art, "MeglerThrowableLoader");
    if (art) {
        void **enter = (void **)mg_ld_sym(art, "MeglerLibraryScopeEnter"), **leave = (void **)mg_ld_sym(art, "MeglerLibraryScopeLeave");
        if (enter && leave) {
            *enter = (void *)library_scope_enter;
            *leave = (void *)library_scope_leave;
        }
        enter = (void **)mg_ld_sym(art, "MeglerNativeScopeEnter");
        leave = (void **)mg_ld_sym(art, "MeglerNativeScopeLeave");
        {
            void **find = (void **)mg_ld_sym(art, "MeglerFindNative");
            if (find) *find = (void *)find_native;
        }
        A.object_address = (mg_addr)mg_ld_sym(art, "MeglerObjectAddress");
        if (enter && leave && A.object_address) {
            *enter = (void *)native_scope_enter;
            *leave = (void *)native_scope_leave;
        }
    }
    if (!art || !mg_ld_init(art) || !(create = mg_ld_sym(art, "JNI_CreateJavaVM"))) {
        mg_err("art: libart.so did not load from %s/lib-art (tools/android9-art.sh builds it)", P.root);
        P.failed = true;
        P.starting = false;
        return false;
    }
    string_swaps_to_art(art);
    /* The boot class path: Megler's libcore overlay first (its classes win), then libcore's own -- as a jar with its
       resources where the root has one (framework/art/<name>.jar, ICU's and Xalan's resources are read out of it). */
    boot_path = mg_strdup("-Xbootclasspath:");
    boot_locations = mg_strdup("-Xbootclasspath-locations:");
    path = mg_sprintf("%s/framework/megler-libcore.dex", P.root);
    if (mg_path_stat(path, &st, NULL)) {
        char *b = mg_sprintf("%s/system/framework/megler-libcore.dex", boot_path), *l = mg_sprintf("%s/system/framework/megler-libcore.dex", boot_locations);
        free(boot_path); free(boot_locations);
        boot_path = b; boot_locations = l;
    }
    free(path);
    /* And Megler's changes to boot classes made from their bytecode (Conscrypt's Platform with ALPN through SSLParameters:
       tools/android9-art-conscrypt.sh), ahead of the files they come from. */
    path = mg_sprintf("%s/framework/art/megler-art-boot.jar", P.root);
    if (mg_path_stat(path, &st, NULL)) {
        const char *jar = "/system/framework/art/megler-art-boot.jar";
        char *b = mg_sprintf("%s%s%s", boot_path, boot_path[strlen(boot_path) - 1] == ':' ? "" : ":", jar);
        char *l = mg_sprintf("%s%s%s", boot_locations, boot_locations[strlen(boot_locations) - 1] == ':' ? "" : ":", jar);
        free(boot_path); free(boot_locations);
        boot_path = b; boot_locations = l;
    }
    free(path);
    for (i = 0; i < MG_COUNT(boot); i++) {
        char *jar = mg_sprintf("%s/framework/art/%s.jar", P.root, boot[i]), *guest, *b, *l;
        guest = mg_path_stat(jar, &st, NULL) ? mg_sprintf("/system/framework/art/%s.jar", boot[i]) : mg_sprintf("/system/framework/%s.dex", boot[i]);
        free(jar);
        at = strlen(boot_path);
        b = mg_sprintf("%s%s%s", boot_path, boot_path[at - 1] == ':' ? "" : ":", guest);
        l = mg_sprintf("%s%s%s", boot_locations, boot_locations[strlen(boot_locations) - 1] == ':' ? "" : ":", guest);
        free(boot_path); free(boot_locations); free(guest);
        boot_path = b; boot_locations = l;
    }
    class_path = mg_strdup("-Djava.class.path=");
    for (i = 0; i < (size_t)P.npaths; i++) {
        char *c = mg_sprintf("%s%s%s", class_path, i ? ":" : "", P.paths[i]);
        free(class_path);
        class_path = c;
    }
    options[n++].option = boot_path;
    options[n++].option = boot_locations;
    options[n++].option = class_path;
    /* The boot image, where the root has one (framework/arm/boot.art: tools/android9-art-image.sh): the boot class path's
       classes as the heap has them and their code compiled ahead of time, run as compiled code. The flag art-no-image:
       without it, from the boot class path's DEX alone; the flag art-int: with it, but interpreted. */
    {
        char *image = mg_sprintf("%s/framework/arm/boot.art", P.root);
        bool have_image = mg_path_stat(image, &st, NULL) && !mg_flag("art-no-image");
        free(image);
        if (have_image) {
            options[n++].option = "-Ximage:/system/framework/boot.art";
            options[n++].option = "-Xnorelocate";
            mg_info("art: the boot image (framework/arm/boot.art)%s", mg_flag("art-int") ? ", interpreted (the flag art-int)" : "");
        } else {
            options[n++].option = "-Xnoimage-dex2oat";
        }
        if (!have_image || mg_flag("art-int")) {
            options[n++].option = "-Xint";
            options[n++].option = "-Xusejit:false";
        } else if (mg_flag("art-nojit")) {
            /* The flag art-nojit: the boot image's code compiled, the app's interpreted, as before the JIT (0.1.0.247). */
            options[n++].option = "-Xusejit:false";
            mg_info("art: no JIT (the flag art-nojit)");
        } else {
            /* ART's JIT (milestone 6): the app's methods that run often compiled as they run, by the compiler libdex2oat.so
               holds (patch-art.py, "jitlibrary"), with explicit null and stack checks ("jitexplicit"). Its code cache grows
               to 32 MB at most, half ART's default: the whole range is reserved up front, and the 950's apps are short of
               addresses before they are short of memory. */
            options[n++].option = "-Xusejit:true";
            options[n++].option = "-Xjitmaxsize:32m";
            mg_info("art: the JIT on");
        }
    }
    /* A collector that never moves objects, in the foreground or the back (tools/android9-art.sh says why). */
    options[n++].option = "-Xgc:CMS";
    options[n++].option = "-XX:BackgroundGC=CMS";
    options[n++].option = "-XX:DisableHSpaceCompactForOOM";
    options[n++].option = "-Xms16m";
    options[n++].option = "-Xmx256m";
    /* The heap's growth limit below its capacity, its main space in pieces (see "the heap's tail"). */
    {
        static char limit[40];
        if (heap_limit_choose()) {
            snprintf(limit, sizeof(limit), "-XX:HeapGrowthLimit=%um", (unsigned)H.limit_mb);
            options[n++].option = limit;
        }
    }
    /* A phone's heap settings, not ART's own defaults: ART alone leaves at most 2 MB free after a
       collection, so a busy app (TikTok Lite: 63 collections in 70 s, a heap 4% free) collects
       every second. Phones set more room than that through dalvik.vm.heap*; these are the 2 GB
       phones' values, with more free room at the top, which costs little at Megler's heap sizes. */
    options[n++].option = "-XX:HeapTargetUtilization=0.75";
    options[n++].option = "-XX:HeapMinFree=2m";
    options[n++].option = "-XX:HeapMaxFree=16m";
    /* No dex2oat of ART's own for a DEX the app loads with none compiled (a plug-in's, a split Megler did not compile): it
       forks and execs /system/bin/dex2oat, which is not there -- 17 tries in TikTok Lite's first seconds, 20-30 ms each on
       its main thread (0.1.0.929) -- and loads the DEX without it all the same. */
    options[n++].option = "-Xnodex2oat";
    /* The phone's language and region (mg_locale_tag: the shell's, or the one set in Megler's Settings), which libcore makes
       Locale.getDefault() of, as Android's AndroidRuntime passes persist.sys.locale. Megler's own runtime says it in
       VMRuntime.properties (dvm/mg_dvm_art.c); without it here, apps on ART ran in en-US whatever the phone's language
       (#127, 0.1.0.953). */
    {
        static char locale[64];
        snprintf(locale, sizeof(locale), "-Duser.locale=%s", mg_locale_tag());
        options[n++].option = locale;
        mg_info("art: the language and region %s (user.locale)", mg_locale_tag());
    }
    /* The flag art-verbose: ART's own word of its start, its image and oat files, its heap and collections (VLOG). */
    if (mg_flag("art-verbose")) options[n++].option = "-verbose:startup,image,heap,oat,gc";
    for (i = 0; i < (size_t)n; i++) options[i].extra = NULL;
    args.version = 0x00010006;
    args.n = n;
    args.options = options;
    args.ignore_unrecognized = 1;
    /* The app's own code compiled ahead of time where it is not yet, with the JIT on only (the boot image's runtime). */
    {
        char said[200];
        int compiled = MEGLER_COMPILE_NONE;
        snprintf(said, sizeof(said), "the app's code is not compiled ahead of time with the flag art-no-image, art-int or art-nojit");
        if (mg_flag("art-no-image") == false && !mg_flag("art-int") && !mg_flag("art-nojit")) compiled = compile_app(boot_path, boot_locations, said, sizeof(said));
        /* Started for that alone (megler_compile_ahead_only): Google Play services' code too where no app compiled it yet
           (compile_gms); the app's runtime is not made; the process ends. */
        if (mg_compile_only()) {
            if (mg_flag("art-no-image") == false && !mg_flag("art-int") && !mg_flag("art-nojit") && !mg_flag("art-noaot"))
                compile_gms(boot_path, boot_locations, said, sizeof(said));
            mg_compile_only_done(compiled, said);
        }
    }
    mg_info("art: starting ART: %s; %s", boot_path, class_path);
    rc = MG_GFN(i32 (*)(void **, void **, void *), create)(&vm, &env, &args);
    free(boot_path); free(boot_locations); free(class_path);
    if (rc != 0 || !env || !mg_artvm_start(vm, env)) {
        mg_err("art: ART did not start (JNI_CreateJavaVM %d)", (int)rc);
        P.failed = true;
        P.starting = false;
        return false;
    }
    mg_info("art: ART started; %d of Megler's natives registered", mg_artvm_bind());
    /* The flag trace-stacks: ART's dump of its threads every 10 s, 60 times (tools/android9-art/patch-art.py, "dumper"). */
    if (mg_flag("trace-stacks")) {
        mg_addr dumper = (mg_addr)mg_ld_sym(art, "MeglerStartThreadDumper");
        if (dumper) {
            MG_GFN(f_v_ii, dumper)(10, 60);
            mg_info("art: every Java thread's stack in the log every 10 s (the flag trace-stacks)");
        }
    }
    /* The phone's time zone as libcore's default (the dvm gives TimeZone a getter before its initialiser runs). */
    if (mg_timezone_id()[0]) {
        mg_jvalue name, zone;
        name.j = zone.j = 0;
        name.l = mg_artvm_new_string(mg_timezone_id());
        if (mg_artvm_call_static("java/util/TimeZone", "getTimeZone", "(Ljava/lang/String;)Ljava/util/TimeZone;", &name, &zone) && zone.l)
            mg_artvm_call_static("java/util/TimeZone", "setDefault", "(Ljava/util/TimeZone;)V", &zone, NULL);
        if (mg_artvm_pending()) mg_artvm_clear_pending();
    }
    P.starting = false;
    return true;
}

#else /* not 32-bit ARM */

bool mg_artvm_start(void *vm, void *env) { (void)vm; (void)env; return false; }
bool mg_artvm_on(void) { return false; }
bool mg_artvm_routed(void) { return false; }
bool mg_artvm_flagged(void) { return false; }
bool mg_artvm_presumed(void) { return false; }
void mg_artvm_set_root(const char *root)
{
    (void)root;
    if (mg_compile_only()) mg_compile_only_done(MEGLER_COMPILE_NONE, "ART runs only on 32-bit ARM: nothing to compile ahead of time");
}
mg_jobj *mg_artvm_in(void *jobject) { return (mg_jobj *)jobject; }
void *mg_artvm_out(mg_jobj *o) { return mg_jni_local(o); }
bool mg_artvm_prepare(const char *root) { (void)root; mg_warn("art: ART runs only on 32-bit ARM"); return false; }

/* The rest of the layer: never reached where nothing is routed to ART (MG_ART_ROUTE), there for the linker. */
bool mg_artvm_add_path(const char *host_path) { (void)host_path; return false; }
void mg_artvm_app_follows(void) { }
bool mg_artvm_add_apk(const char *host_path) { (void)host_path; return false; }
void mg_artvm_note_split(const char *host_path, const char *name) { (void)host_path; (void)name; }
void mg_artvm_note_gms(const char *host_apk, const char *splits_dir) { (void)host_apk; (void)splits_dir; }
void mg_artvm_note_gsf(const char *host_apk) { (void)host_apk; }
void mg_artvm_gms_mount(void) { }
void mg_artvm_set_app_loader(mg_jobj *loader) { (void)loader; }
void mg_artvm_add_root(mg_jobj **slot) { (void)slot; }
void *mg_artvm_env(void) { return NULL; }
void mg_artvm_register(const mg_jhle *table) { (void)table; }
int mg_artvm_bind(void) { return 0; }
mg_jobj *mg_artvm_handle(void *ref) { (void)ref; return NULL; }
void *mg_artvm_ref(const mg_jobj *o) { (void)o; return NULL; }
void mg_artvm_flush(void) { }
bool mg_artvm_call_static(const char *cls, const char *name, const char *sig, const mg_jvalue *args, mg_jvalue *ret) { (void)cls; (void)name; (void)sig; (void)args; (void)ret; return false; }
bool mg_artvm_call_virtual(mg_jobj *self, const char *name, const char *sig, const mg_jvalue *args, mg_jvalue *ret) { (void)self; (void)name; (void)sig; (void)args; (void)ret; return false; }
mg_jobj *mg_artvm_new(const char *cls, const char *ctor_sig, const mg_jvalue *args) { (void)cls; (void)ctor_sig; (void)args; return NULL; }
mg_jobj *mg_artvm_class_object(const char *cls) { (void)cls; return NULL; }
const char *mg_artvm_class_name(const mg_jobj *o) { (void)o; return NULL; }
bool mg_artvm_instance_of(mg_jobj *o, const char *cls) { (void)o; (void)cls; return false; }
mg_jobj *mg_artvm_new_string(const char *utf8) { (void)utf8; return NULL; }
mg_jobj *mg_artvm_new_string_utf16(const u16 *chars, i32 len) { (void)chars; (void)len; return NULL; }
const u16 *mg_artvm_string_utf16(mg_jobj *s, i32 *len) { (void)s; (void)len; return NULL; }
const char *mg_artvm_string_utf8(mg_jobj *s) { (void)s; return NULL; }
mg_jobj *mg_artvm_new_array(const char *array_class, i32 len) { (void)array_class; (void)len; return NULL; }
bool mg_artvm_get_static(const char *cls, const char *name, mg_jvalue *out) { (void)cls; (void)name; (void)out; return false; }
bool mg_artvm_set_static(const char *cls, const char *name, mg_jvalue v) { (void)cls; (void)name; (void)v; return false; }
bool mg_artvm_get_field(mg_jobj *o, const char *name, mg_jvalue *out) { (void)o; (void)name; (void)out; return false; }
bool mg_artvm_set_field(mg_jobj *o, const char *name, mg_jvalue v) { (void)o; (void)name; (void)v; return false; }
bool mg_artvm_throw_msg(const char *cls, const char *msg) { (void)cls; (void)msg; return false; }
void *mg_artvm_vm(void) { return NULL; }
mg_jobj *mg_artvm_alloc_object(const char *cls) { (void)cls; return NULL; }
mg_jobj *mg_artvm_new_direct_buffer(void *address, i64 capacity) { (void)address; (void)capacity; return NULL; }
void *mg_artvm_direct_buffer(mg_jobj *o, i64 *capacity) { (void)o; (void)capacity; return NULL; }
void *mg_artvm_array_address(mg_jobj *o) { (void)o; return NULL; }
bool mg_artvm_attach(const char *name, bool daemon) { (void)name; (void)daemon; return false; }
void mg_artvm_detach(void) { }
void mg_artvm_throw_object(mg_jobj *e) { (void)e; }
bool mg_artvm_add_app_library(const char *host_path) { (void)host_path; return false; }
const char *mg_artvm_app_libraries(void) { return NULL; }
void mg_artvm_note_scope_loader(mg_jobj *loader, int scope) { (void)loader; (void)scope; }
mg_jobj *mg_artvm_throwable_loader(mg_jobj *t) { (void)t; return NULL; }
struct mg_thread *mg_artvm_host_of_peer(mg_jobj *peer) { (void)peer; return NULL; }
void mg_artvm_gc_totals(u64 *collections, u64 *ns)
{
    if (collections) *collections = 0;
    if (ns) *ns = 0;
}
bool mg_artvm_gc(const char *reason) { (void)reason; return false; }
void mg_artvm_handle_counts(u32 *handles, u32 *strong, u32 *weak, u32 *released)
{
    if (handles) *handles = 0;
    if (strong) *strong = 0;
    if (weak) *weak = 0;
    if (released) *released = 0;
}
void mg_artvm_run_finalization(void) { }
void mg_artvm_native_allocation(i64 bytes) { (void)bytes; }
void mg_artvm_heap_bound(bool large_heap) { (void)large_heap; }
void mg_artvm_heap_short(const char *why) { (void)why; }
void mg_artvm_heap_tick(void) { }
u32 mg_artvm_heap_limit_mb(void) { return 0; }
bool mg_artvm_heap_give(const char *why) { (void)why; return false; }
void mg_artvm_heap_said(char *out, size_t cap)
{
    if (cap) out[0] = 0;
}
bool mg_artvm_throw_fmt(const char *cls, const char *fmt, va_list ap) { (void)cls; (void)fmt; (void)ap; return false; }
mg_jobj *mg_artvm_pending(void) { return NULL; }
void mg_artvm_clear_pending(void) { }
const char *mg_artvm_describe_pending(char *buf, size_t n) { (void)buf; (void)n; return NULL; }

#endif
