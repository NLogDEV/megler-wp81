/*
 * Android's C library (bionic) and the other system libraries an app's native
 * code links against, implemented over the host.
 *
 * Guest code binds against names. For each name the table says what it gets:
 *
 *   MG_DIRECT  the host's own function, as it is. Right when the signature has
 *              no floating point, no structure whose layout differs, no
 *              constant whose value differs, no callback, and returns no
 *              memory the guest will free: strlen, memcpy, strtol.
 *   MG_WRAP    ours.
 *   MG_DATA    an object the guest reads or writes: __sF, _ctype_, environ.
 *
 * Nothing falls back to "whatever the host exports under that name".
 *
 * Calling convention, which decides how a wrapper is written (the long form is
 * in docs/ARCHITECTURE.md):
 *
 *   - Android's armeabi-v7a passes floating-point arguments and results in the
 *     integer registers (softfp); the host passes them in VFP registers. So a
 *     wrapper never has a float or double parameter or result. It takes and
 *     returns gfloat / gdouble (mg_base.h) -- on 32-bit ARM the bits, u32 / u64,
 *     which is exactly how softfp passes a float / a double; on desktop Windows,
 *     where the core is of the guest's ABI (docs/DESKTOP.md), the values -- and
 *     converts with mg_gf / mg_gd / mg_gfb / mg_gdb.
 *   - Variadic functions take everything in integer registers and on the stack
 *     in both conventions, and a va_list is one pointer in both, so a host
 *     variadic function is called by the guest as it is, and a guest va_list
 *     is a host va_list.
 *   - Guest function pointers are called through MG_GFN (ld/mg_ld.h), with any
 *     float argument passed as its bits.
 */
#ifndef MG_BIONIC_H
#define MG_BIONIC_H

#include "../mg_base.h"
#include "../host/mg_host.h"
#include "../ld/mg_ld.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mg_sym {
    const char *name;
    void *addr;
} mg_sym;

/*
 * bionic's own integer types, as wide as the guest's: `long` is 32 bits in 32-bit Android and 64 in 64-bit Android, and
 * every build of the core that runs guest code has its guest's `long` -- MSVC and gcc for 32-bit ARM, gcc for Linux on
 * the others, and the core's ELF on desktop Windows (docs/DESKTOP.md), compiled for the guest's ABI. A field, parameter
 * or result that bionic declares long, ssize_t, off_t or time_t is one of these; one that holds a pointer is a pointer or
 * a uintptr_t, never a u32; a float or a double is a gfloat or a gdouble (mg_base.h).
 */
typedef long glong;
typedef unsigned long gulong;
typedef long gssize;
typedef long goff;
typedef long gtime;

/* struct timespec and struct timeval as guest code has them: a time_t and a long. */
typedef struct g_timespec {
    gtime tv_sec;
    glong tv_nsec;
} g_timespec;
typedef struct g_timeval {
    gtime tv_sec;
    glong tv_usec;
} g_timeval;
/*
 * The largest count read, write and their kin move at once: Linux's MAX_RW_COUNT, which it gives a caller asking for more
 * (the rest is a short read or write, as POSIX allows). It keeps the descriptors' layer's counts 31 bits wide where size_t
 * is 64.
 */
#define MG_RW_MAX 0x7FFFF000u
static inline u32 mg_rw_count(size_t n) { return n > MG_RW_MAX ? MG_RW_MAX : (u32)n; }

#define MG_DIRECT(fn) { #fn, (void *)(fn) }
#define MG_WRAP(name, impl) { name, (void *)(impl) }
#define MG_DATA(name, ptr) { name, (void *)(ptr) }
#define MG_END { NULL, NULL }

/* Registered once at startup, by mg_bionic_init. */
void mg_bionic_init(void);
void mg_bionic_register(const mg_sym *table);
void *mg_g_mmap2(void *addr, size_t len, int prot, int flags, int fd, u32 pgoffset);
void *mg_bionic_find(const char *name);
/* Every system symbol registered, each once with its address now (ld/mg_ld_debug.c: the system's libraries' images). */
void mg_bionic_each(void (*cb)(const char *name, void *addr, void *user), void *user);
bool mg_bionic_is_system_lib(const char *soname);
/*
 * Which Java runtime the process runs (docs/ART-PLAN.md): false, the default, Megler's own (dvm/), whose layer answers
 * libopenjdkjvm.so's names; true, Android's ART (libart.so, loaded as guest code), whose libopenjdkjvm.so is a library of
 * its own that the linker loads -- it is then not one of the system's names. Set before anything loads libopenjdk.so.
 */
void mg_bionic_set_art_runtime(bool art);
bool mg_bionic_art_runtime(void);
/*
 * A library asked for by its path (System.load, dlopen) that is to be loaded from that file: one with something in it, in the
 * app's own data folder, that is not the copy the Java driver put in the library folder (ApplicationInfo.nativeLibraryDir) --
 * nor, where the APK stores a large library of that name as it is, a copy of its bytes (mg_libdl.c). On Android System.load
 * and dlopen load the file they are given; an app unpacks or downloads a library of its own and loads it so, under a name the
 * APK or an older version's library folder may have too. Its host path, malloc'd; NULL otherwise, and the library is the APK's
 * of its name, as it was. `other` (or NULL): whether the APK has a library of that name that the file is known not to be.
 */
char *mg_dl_own_library(const char *path, bool *other);

/* The tables, one per file; each ends with MG_END. */
extern const mg_sym mg_tab_mem[], mg_tab_str[], mg_tab_wchar[], mg_tab_stdio[], mg_tab_io[], mg_tab_misc[], mg_tab_time[], mg_tab_math[],
    mg_tab_pthread[], mg_tab_dl[], mg_tab_log[], mg_tab_aeabi[], mg_tab_net[], mg_tab_netdb[], mg_tab_zlib[], mg_tab_ndk[], mg_tab_native_activity[], mg_tab_regex[],
    mg_tab_unwind[];
const mg_sym *mg_opensles_table(void);
const mg_sym *mg_media_table(void);    /* ndk/mg_media.c */
const mg_sym *mg_aaudio_table(void);   /* ndk/mg_aaudio.c */
const mg_sym *mg_ahb_table(void);      /* ndk/mg_ahb.c: AHardwareBuffer */
const mg_sym *mg_sensors_table(void);  /* ndk/mg_sensors.c: ASensorManager and its queues */
/* The device's API level as native code is told it (the property ro.build.version.sdk, 28 unless a driver has said otherwise). */
int mg_sdk_level(void);
const mg_sym *mg_java_ndk_table(void); /* drivers/mg_java_ndk.c: libjnigraphics, on the Java framework's Bitmap; ANativeWindow_fromSurface */
const mg_sym *mg_camera_ndk_table(void); /* drivers/mg_java_camera_ndk.c: libcamera2ndk's ACameraManager and its cameras' ACameraMetadata */

/*
 * A long double as guest code passes it: a double's bits on 32-bit ARM, where it is a double (softfp); the value
 * elsewhere -- a double on x86 too, IEEE's 128-bit quad on the 64-bit ABIs, which the core's compiler has as it is
 * (docs/DESKTOP.md). mg_gld takes one as a double, mg_gldb makes one of a double: the *l functions here compute in double.
 */
#if MG_GUEST_SOFTFP
typedef gdouble gldouble;
#define mg_gld(x) mg_gd(x)
#define mg_gldb(d) mg_gdb(d)
#else
typedef long double gldouble;
#define mg_gld(x) ((double)(x))
#define mg_gldb(d) ((gldouble)(d))
#endif

/* Float wrappers: the host function named, taking and returning floats as the guest passes them (bits on 32-bit ARM). */
#define MG_SF_D_D(name, fn) static gdouble name(gdouble x) { return mg_gdb(fn(mg_gd(x))); }
#define MG_SF_D_DD(name, fn) static gdouble name(gdouble x, gdouble y) { return mg_gdb(fn(mg_gd(x), mg_gd(y))); }
#define MG_SF_F_F(name, fn) static gfloat name(gfloat x) { return mg_gfb(fn(mg_gf(x))); }
#define MG_SF_F_FF(name, fn) static gfloat name(gfloat x, gfloat y) { return mg_gfb(fn(mg_gf(x), mg_gf(y))); }
/* And the long double ones, computed in double. */
#define MG_SF_L_L(name, fn) static gldouble name(gldouble x) { return mg_gldb(fn(mg_gld(x))); }
#define MG_SF_L_LL(name, fn) static gldouble name(gldouble x, gldouble y) { return mg_gldb(fn(mg_gld(x), mg_gld(y))); }

/* ----------------------------------------------------------------- errno
 *
 * The guest's errno is its own per-thread integer holding Linux numbers.
 */
enum {
    GE_PERM = 1, GE_NOENT = 2, GE_SRCH = 3, GE_INTR = 4, GE_IO = 5, GE_NXIO = 6, GE_2BIG = 7, GE_NOEXEC = 8, GE_BADF = 9, GE_CHILD = 10,
    GE_AGAIN = 11, GE_NOMEM = 12, GE_ACCES = 13, GE_FAULT = 14, GE_BUSY = 16, GE_EXIST = 17, GE_XDEV = 18, GE_NODEV = 19, GE_NOTDIR = 20,
    GE_ISDIR = 21, GE_INVAL = 22, GE_NFILE = 23, GE_MFILE = 24, GE_NOTTY = 25, GE_FBIG = 27, GE_NOSPC = 28, GE_SPIPE = 29, GE_ROFS = 30,
    GE_PIPE = 32, GE_DOM = 33, GE_RANGE = 34, GE_DEADLK = 35, GE_NAMETOOLONG = 36, GE_NOSYS = 38, GE_NOTEMPTY = 39, GE_ILSEQ = 84,
    GE_OVERFLOW = 75, GE_NOTSOCK = 88, GE_DESTADDRREQ = 89, GE_MSGSIZE = 90, GE_PROTOTYPE = 91, GE_NOPROTOOPT = 92, GE_PROTONOSUPPORT = 93,
    GE_SOCKTNOSUPPORT = 94, GE_OPNOTSUPP = 95, GE_PFNOSUPPORT = 96, GE_AFNOSUPPORT = 97, GE_ADDRINUSE = 98, GE_ADDRNOTAVAIL = 99,
    GE_NETDOWN = 100, GE_NETUNREACH = 101, GE_NETRESET = 102, GE_CONNABORTED = 103, GE_CONNRESET = 104, GE_NOBUFS = 105, GE_ISCONN = 106,
    GE_NOTCONN = 107, GE_SHUTDOWN = 108, GE_TIMEDOUT = 110, GE_CONNREFUSED = 111, GE_HOSTDOWN = 112, GE_HOSTUNREACH = 113, GE_ALREADY = 114,
    GE_INPROGRESS = 115
};

int *mg_errno_ptr(void);
/* argv as the kernel lays it out for a process, envp (empty) and the auxiliary vector after it: what a library's init
   functions are given (mg_libc_misc.c). */
char **mg_bionic_initial_argv(void);
/* Where that block begins, with argc before argv: the process's first stack, /proc/self/stat's startstack. */
mg_addr mg_bionic_initial_stack(void);
/* When the process began, on the monotonic clock (mg_libc_time.c): /proc/self/stat's starttime. */
u64 mg_time_process_start_ns(void);
/* Its auxiliary vector as /proc/self/auxv has it: tags and values as longs, AT_NULL's pair the last; the number of words. */
size_t mg_bionic_auxv_words(gulong *out, size_t max);
/* ARM EABI kernel convention: negative errno in r0, guest errno unchanged. The svc's place is regs[15]. */
u32 mg_bionic_syscall_raw(const u32 *regs);
#if MG_GUEST_CODE && !MG_ARCH_ARM32
/* bionic/mg_syscall_abi.c: the guest's call `nr` and its arguments as 32-bit ARM's, -1 for one not handled, -2 for arguments
   ARM's cannot take. mg_bionic_syscall: a system call by the guest's own number, -errno on failure (ARM64's svc traps,
   x86_64's syscalls led out); `site` the guest's code that made it (the svc, the piece of island). */
long mg_syscall_abi_to_arm(long nr, long a[6]);
long mg_bionic_syscall(long nr, const long args[6], mg_addr site);
#endif
/* Where in the guest's code the system call this thread is making by number was made (the two above), 0 when none is. */
mg_addr mg_bionic_syscall_site(void);
void mg_set_errno(int guest_errno);
/* A host file-layer error (MG_E_*) as a Linux errno. */
int mg_errno_of(int host_err);

/* ----------------------------------------------------------- guest threads */

#define MG_PTHREAD_KEYS 160

typedef struct mg_gthread {
    /*
     * As bionic's pthread_internal_t begins: the next and the previous of the process's threads, then the thread's id. Crash
     * reporters read them through pthread_self(): TikTok's libnpth.so (its pthreads.txt) goes from thread to thread by the
     * first word until it is NULL, then back by the second. The thread pointer block was here, whose own first word is its
     * own address: "npth-dumper-thread" went round in it for good, half a core of a Lumia 830. NULL, both: the one thread.
     */
    void *bionic_next, *bionic_prev;
    i32 tid;                           /* small and unique among live threads: what gettid() returns */
    void **tp;                         /* the guest thread pointer block */
    int gerrno;
    void *keys[MG_PTHREAD_KEYS];
    u32 key_seq[MG_PTHREAD_KEYS];
    mg_addr start;
    void *arg, *retval;
    /* The linker's scope its code runs in (mg_ld_set_scope), its creator's: a thread of one of the app's other processes is
       that process's (mg_bionic_set_process), and its dlopen and dlsym look among that process's copies of the libraries. */
    int ld_scope;
    volatile i32 exited;               /* a futex word: joiners wait on it */
    volatile i32 detached;
    volatile i32 joined;
    mg_thread *host;
    char name[32];
    void *stack_lo, *stack_hi;
    void *cleanup;                     /* __pthread_cleanup_push's chain */
    /* Its alternate signal stack (sigaltstack; NULL for none), and how many of its handlers run there now (mg_libc_misc.c). */
    void *altstack_sp;
    u32 altstack_size;
    volatile i32 altstack_in;
    /* Signals sent to the thread (mg_libc_misc.c, "signals"). */
    volatile i32 sig_pending;          /* bit n-1: signal n is waiting for its handler */
    u32 sig_blocked;                   /* the thread's signal mask */
    /* The same for the real-time signals, 33 to 64 (bit n-33), which a 32-bit sigset_t has no room for: libcore sends 34 to a thread blocked on a socket that is being closed. */
    volatile i32 sig_pending_rt;
    u32 sig_blocked_rt;
    volatile i32 sig_park;             /* goes up with every signal sent to it: what sigsuspend and long sleeps wait on */
    volatile i32 sig_handled;          /* how many handlers have run on it */
    volatile i32 sig_unrestarted;      /* how many of them did not ask for SA_RESTART: a wait for a socket they cut short ends with EINTR */
    volatile i32 *volatile sig_wait_addr;  /* the word the thread is waiting on, while it is */
    /* The last undefined instruction whose SIGILL went to the app's plain handler (mg_signal_illegal): where, and the stack
       pointer the handler was given -- the handler come back to it with that stack has not moved the thread on. */
    mg_addr sigill_pc, sigill_sp;
    /* In ART's fault handler, a fault of its own handed to it (mg_signal_runtime_fault): a fault meanwhile is not handed again. */
    volatile i32 in_runtime_fault;
    mg_cond *volatile sig_wait_cond;   /* or the condition */
    mg_cond io_cond;                   /* what its waits for descriptors wait on (mg_libc_io.c, "who waits for what") */
    bool io_cond_ready;
    mg_thread *volatile sig_thread;    /* the thread itself, to interrupt it in the middle of guest code */
    /* While a guarded call of guest code runs on the thread (mg_jni_call_native_guarded): the stub setjmp's buffer it goes
       back to when that code faults beyond repair (mg_core.c), instead of the app ending. */
    mg_addr *volatile fault_guard;
    /* That call was ended by exit, _exit or exit_group under it, with this status (jni/mg_jni.c, mg_jni_exit_guard), and
       the runtime's top frame as it began, which an exit to be the call's leaves as it was. */
    volatile i32 guard_exited, guard_exit_status;
    void *volatile guard_frame;
    /* How many of the host's hardware breakpoints the thread has been given (mg_gthread_take_breakpoints). */
    volatile i32 breakpoints;
    /* Its Android nice value, -20 (most urgent) to 19, as setpriority or Process.setThreadPriority set it (mg_gthread_set_nice). */
    volatile i32 nice;
    /* How long it waited for the threads' lock to take its id, and where the thread that held it then had taken it (the
       census of thread starts, mg_dvm_thread_starts_say); 0 and NULL for no wait. */
    u64 tid_waited_ns;
    const char *tid_waited_for;
    /*
     * The end of the process whose code it runs (mg_bionic_end_process): scope_now is its linker scope as it is at each moment
     * (mg_ld_scope_ptr, the thread's own variable, which a native method's call changes), park says the thread is to stop
     * for good at its next look (mg_signals_check), parked that it has, and waiting that it is in one of the waits that
     * look when they end (mg_gwait, mg_gsleep, a wait for descriptors): such a thread goes back to no guest code.
     */
    volatile int *scope_now;
    volatile i32 park, parked, waiting;
    /* A Java thread the classes of one of the app's isolated processes started: that process's linker scope (0: none). */
    int java_home;
    /* How many calls of native methods of each isolated process's classes are under way on it (mg_bionic_process_code). */
    volatile i32 process_code[64];
    /*
     * Its stack from the threads' stacks' region (mg_pthread.c, region_main), given by its creator: [region_lo, region_hi),
     * NULL for a stack of the host's own; and while the thread runs on it, the run's record on the host's stack, for the
     * thread's way back there (pthread_exit, mg_gthread_exit).
     */
    void *region_lo, *region_hi;
    void *volatile region;
    /* What its stack asked for in KB where it was made smaller (mg_pthread.c, stack_capped), 0 where not: a fault report says it. */
    u32 stack_asked_kb;
    struct mg_gthread *next;
} mg_gthread;

/* The calling thread's guest state, made on first use (a host thread that walks into guest code is adopted). */
mg_gthread *mg_gthread_self(void);
/*
 * The calling thread, `t`, ended where it stands, as mg_thread_exit ends it: by way of its host thread's own stack where it
 * runs on a stack of the threads' stacks' region (mg_pthread.c, region_main), which is given back there. Never returns.
 */
MG_NORETURN void mg_gthread_exit(mg_gthread *t);
/*
 * The cap on a thread of native code's stack (mg_pthread.c, stack_capped): KB, 0 for none (the flags stack-cap-kb-<N> and
 * no-stack-cap; 384 in a 32-bit process). mg_pthread_stack_cap_said: how many stacks were made smaller and whose, for the
 * stacks' census; 0 bytes where there is no cap.
 */
void mg_pthread_set_stack_cap(u32 kb);
u32 mg_pthread_stack_cap(void);
size_t mg_pthread_stack_cap_said(char *out, size_t cap);
/* A thread id for `t`, which is the live thread of that id until mg_gthread_release_tid. */
i32 mg_gthread_take_tid(mg_gthread *t);
void mg_gthread_release_tid(i32 tid);
/* What the runtime does as a thread the layer started ends (the host's end hook, mg_thread_set_end_hook, is the records'). */
void mg_gthread_set_runtime_end(void (*fn)(void));
/* tkill's and tgkill's: `sig` sent to the live thread of id `tid` as pthread_kill sends it (mg_signal_send); 0 or an errno
   (ESRCH where no thread has that id). */
int mg_gthread_signal_tid(i32 tid, int sig);
/* The host thread of the live guest thread whose gettid() is `tid`, or NULL (its processor time, mg_libc_time.c). */
mg_thread *mg_gthread_host_of_tid(i32 tid);
/* The name and id of the live guest thread on host thread `h` (compared, never read); false for none. */
bool mg_gthread_name_of_host(const mg_thread *h, char *out, size_t cap, i32 *tid);
/* The host's hardware breakpoints given to the caller and every live guest thread (a library left as the file has it). */
void mg_gthreads_arm_breakpoints(void);
/*
 * A guest thread's Android nice value, and its host thread's priority after it (mg_bionic.c says how): what setpriority
 * and Process.setThreadPriority set. `t` the caller's own or another's (one whose host thread is gone is only noted).
 */
void mg_gthread_set_nice(mg_gthread *t, int nice);
/* The host's level (mg_thread_set_priority) for a nice value of the thread whose host thread is `host` (mg_bionic.c says how). */
int mg_gthread_level_of_nice(const mg_thread *host, int nice);
/* `t` is the app's UI thread, its main thread: at nice 0 to 9 it runs at normal, not below (mg_bionic.c, g_ui_host). */
void mg_gthread_set_ui(mg_gthread *t);
/* The same for the guest thread whose host thread is `h` (false where it is none's); its nice value, or `none`. */
bool mg_gthread_set_nice_of_host(mg_thread *h, int nice);
int mg_gthread_nice_of_host(mg_thread *h, int none);
/* The thread of the caller feeds an audio track: it has an audio thread's priority from now on, unless it asked for more. */
void mg_gthread_feeds_audio(void);
/*
 * The host's hardware breakpoints given to the calling guest thread, `t`, if it has fewer than the host has now: where a
 * thread starts and where it calls native code from Java, so that one the loader could not give them to (stopped, it would
 * not take them) has them before it runs such a library's code. A comparison when it has them.
 */
static inline void mg_gthread_take_breakpoints(mg_gthread *t)
{
    int n = mg_breakpoint_count();
    if (t->breakpoints != n && mg_breakpoints_arm(NULL)) t->breakpoints = n;
}

/*
 * Signals between the guest's threads: pthread_kill and the handlers it
 * reaches. A garbage collector stops the world with these, so a game with
 * managed code (Unity's, Mono's) does not get past its first collection
 * without them.
 *
 * A handler runs on the thread the signal was sent to. That thread is either
 * in the middle of guest code, where it is interrupted (mg_thread_interrupt),
 * or waiting in one of this layer's own waits, which are cut short for it
 * (mg_gwait, mg_gsleep, and the descriptor waits of mg_libc_io.c), or
 * somewhere else in this layer or the system, where it is left alone and
 * asked again a millisecond later.
 */
int mg_signal_send(mg_gthread *t, int sig);            /* pthread_kill: 0 or an errno; signals 1 to 64 */
int mg_signal_mask(int how, const gulong *set, gulong *old); /* pthread_sigmask: a sigset_t, a long */
/* Runs the handlers of the signals waiting for the calling thread. Only where no lock of this layer is held. */
MG_HOSTCB void mg_signals_check(void);
/* Whether the app may write [p, p + n), as a system call finds out before it writes its answer there: false for EFAULT. */
bool mg_mmap_writable(void *p, size_t n);
/* Whether the app may read [p, p + n), as a system call finds out before it reads its argument there: false for EFAULT. */
bool mg_mmap_readable(const void *p, size_t n);
/* A fault's signal for the app's own handler (an inline hook's trap, mg_mmap_app_trap): true if one ran and f says where to go on. */
bool mg_signal_fault(int sig, mg_fault *f);
/* An undefined instruction in the app's code sent as SIGILL to the app's plain handler (OpenSSL's probes): true if f now
   says to go on there. */
bool mg_signal_illegal(mg_fault *f);
/*
 * ART's fault handler (tools/android9-art/sigchain.cc, MeglerHandleFault; artvm/mg_artvm.c sets it, 0 for none): an access
 * fault the layer did not repair is handed to it as SIGSEGV with a siginfo and ucontext as Linux's, and true when it took
 * the fault as its own (an implicit null or stack-overflow check of ART's compiled code) and f says where to go on.
 * mg_signal_runtime_counts: how many it took, at a null reference (an address in the first page) and elsewhere.
 */
void mg_signal_set_runtime_handler(mg_addr fn);
bool mg_signal_runtime_fault(mg_fault *f);
void mg_signal_runtime_counts(u32 *nulls, u32 *others);
static inline bool mg_signals_ready(const mg_gthread *t)
{
    return ((u32)t->sig_pending & ~t->sig_blocked) != 0 || ((u32)t->sig_pending_rt & ~t->sig_blocked_rt) != 0 || (t->park && !t->parked);
}
/*
 * signalfd's side of the signals (mg_libc_io.c reads them, mg_libc_misc.c keeps them). Masks are of signals 1 to 64, bit
 * n-1 for signal n. mg_signalfd_watch: a signalfd's mask set or changed (0 when it closes), so that a signal the app sends
 * itself while it blocks it waits for the process, where a signalfd reads it. mg_signal_waiting: whether one of `mask` waits
 * for the calling thread or the process. mg_signal_take: takes the first that does off, the thread's before the process's,
 * as Linux's dequeue_signal does; fills info with ssi_signo, ssi_code, ssi_pid, ssi_uid; false when none waits.
 * mg_fd_signals_changed: those waiting on a signalfd look again.
 */
void mg_signalfd_watch(u64 old_mask, u64 new_mask);
bool mg_signal_waiting(u64 mask);
bool mg_signal_take(u64 mask, i32 info[4]);
void mg_fd_signals_changed(void);
/* The signalfd4 system call: the kernel's set of 64 signals and its size (8). */
int mg_fd_signalfd4(int fd, const void *mask, size_t size, int flags);
/* mg_futex_wait for a guest thread: a signal for it ends the wait, and its handler has run by the time this returns. */
bool mg_gwait(volatile i32 *addr, i32 expect, u64 timeout_ns);
/*
 * mg_gwait, `what` the wait is said to be to the main thread's samples (mg_thread_wait_say; drivers/mg_java.c, "hot: the main
 * thread in native methods"): "the app's pthread mutex", "an ALooper's poll" -- a string that lives as long as the process.
 * mg_gwait's own are "a futex word".
 */
bool mg_gwait_as(volatile i32 *addr, i32 expect, u64 timeout_ns, const char *what);
/* How often a wait on an app's pthread condition came back with the condition neither signalled nor broadcast, and waited
   again (mg_pthread.c, cond_wait_as): what a wait with no predicate around it would have taken for being told. */
int mg_pthread_cond_rewaits(void);
/*
 * sched_yield, by its function or its number: the host's yield, each call counted -- on the thread of the runtime's that
 * makes it (mg_dvm_thread.yields) and for the process (mg_g_yields) -- for the main thread's census (drivers/mg_java.c): a
 * lock of the app's own that spins and yields between its looks is the app's code to the samples, and a yield on Windows
 * gives the core only to a thread ready on the same processor.
 */
void mg_g_sched_yield(void);
/* getcpu(2): the processor the thread runs on (mg_cpu_current) and node 0, each where its pointer is not NULL. */
long mg_g_getcpu(u32 *cpu, u32 *node);
u32 mg_g_yields(void);
/* mg_sleep_ns likewise; the handlers run, and the sleep goes on for the time that is left. */
void mg_gsleep(u64 ns);
/* Whether the app's threads give way to the shell's (mg_thread_runs_app_code): off with the flag "normal-priority". */
bool mg_app_threads_give_way(void);
/* The flag trace-cpu: a thread that says every five seconds how much of the processor the app had, and its busiest threads. */
void mg_bionic_cpu_trace_start(void);
/*
 * The hang report, in every run (Windows): when the log's, the guest threads' or the mappings' lock is held ten seconds, who
 * holds it and where every thread is (LocalState\hang.txt and the log); an earlier run's hang.txt goes aside as hang.prev.txt.
 */
void mg_bionic_hang_watch_start(void);
/*
 * A report's first line, at `at` of `out` (`cap` bytes): when it was said (the phone's time, how far into the run) and the
 * linker's time stamp of the core's module, which the build's map says at its top. The new end of the text.
 */
size_t mg_bionic_hang_heading(char *out, size_t cap, size_t at);
/* The flag trace-native-stacks: a thread that says every ten seconds where each of the app's threads is (pc, lr, its stack's way back). */
void mg_bionic_native_stacks_start(void);
/* Every Java thread's stack and a native round of every guest thread, now, once, on a thread of their own (megler_say_stacks). */
void mg_bionic_stacks_now(void);
/* The flag trace-profile: the busiest threads sampled sixty times a second, by module and address (LocalState\profile.txt). */
void mg_bionic_profile_start(void);
/* The flag fast-cores: the app's busiest threads on the fastest cores, a service's busy ones at the lowest priority. */
void mg_bionic_fast_cores_start(void);
/* memcpy, memmove, memset, strlen and strcmp as the app's code has them (mg_libc_str.c): small copies and strings with NEON on the phone. */
void *mg_guest_memcpy(void *d, const void *s, size_t n);
void *mg_guest_memmove(void *d, const void *s, size_t n);
void *mg_guest_memset(void *d, int c, size_t n);
size_t mg_guest_strlen(const char *s);
int mg_guest_strcmp(const char *a, const char *b);
/* The flag trace-waits: each thread's sleeps and futex waits, asked and taken, every ten seconds. */
void mg_bionic_waits_start(void);
/* The thread is ending: nothing more is sent its way. */
void mg_signals_thread_gone(mg_gthread *t);

/* The allocator the guest's malloc family is; anything a shim returns for the guest to free comes from it. */
void *mg_g_malloc(size_t n);
/* What the guest has asked malloc, calloc, realloc and memalign for and not freed, in bytes. */
u64 mg_g_malloc_bytes(void);
/* How many threads keep a cache of the blocks they free (mg_libc_mem.c), and the host's bytes in those caches. */
void mg_g_malloc_caches(u32 *threads, u64 *bytes);
/* Whether threads that have none yet may make one (1 or 0; -1 as the flag no-malloc-cache says): for the tests, which race
   threads with caches and without. */
void mg_g_malloc_caches_allow(int allow);
/* For the tests: what a block of `bytes` the host's heap found no room for does -- said, and given one of the reserves of
   addresses (mg_host.h) if one holds it. True: given, and the block would be asked for again. */
bool mg_g_malloc_no_room(size_t bytes);
/*
 * What the app's malloc made since the last call, sampled (mg_libc_mem.c, made_marked): by the library that asked -- past
 * C++'s runtime, the one that called it -- and by size, in `out`; false (and nothing counted afresh) while less than
 * `least` bytes were made.
 */
bool mg_g_malloc_made(char *out, size_t cap, u64 least);
/* For the tests: blocks of `bytes` or more are mappings of their own from now on (the flag malloc-map-from-<KB>); 0: none, -1: as the flag says. */
void mg_g_malloc_map_from(i32 bytes);
/* The addresses the app's mappings (mmap) span, and the bytes of them reserved and not committed. */
void mg_g_mapped_addresses(u64 *spanned, u64 *reserved);
/* Of what they span, the addresses the app unmapped or never had, kept reserved until the rest of their mapping goes. */
u64 mg_mmap_kept_unmapped(void);
/*
 * A big reservation of the app's (anonymous, with no access, 16 MB or more) is made of pieces of a megabyte on the host, each
 * given back as the app unmaps the last of its pages (mg_libc_mem.c, "pieces"): the bytes given back so. On a 32-bit host
 * only; mg_mmap_set_pieces(1) makes them on any host, 0 on none, -1 as the host is (the tests).
 */
u64 mg_mmap_pieces_given(void);
void mg_mmap_set_pieces(int on);
/*
 * ART's main space ("dalvik-main space", private) made of pieces as well, from now on: where its heap's growth limit is
 * below its capacity, so that what ART unmaps of it as it clamps that limit goes back to the system (mg_libc_mem.c).
 */
void mg_mmap_set_heap_pieces(int on);
/*
 * Address space for what is big and lasts -- a library's image, a big reservation of the app's -- at the top of what is free
 * on a 32-bit host (mg_mem_reserve_high), apart from the small allocations that come and go at the bottom (mg_libc_mem.c,
 * "where what is big and lasts goes"); where any other reservation goes elsewhere. mg_mmap_set_high(1) places them so on any
 * host, 0 on none, -1 as the host is (the tests).
 */
void *mg_mem_reserve_lasting(size_t size);
void mg_mmap_set_high(int on);
/*
 * The app's mappings and views at the top of what is free on a 32-bit host, the system's and the core's at the bottom
 * (mg_libc_mem.c, "the two ends"; the flag mmap-low turns it off for an app). mg_mmap_set_app_high(1) asks for it with
 * mg_mmap_set_high(1) on any host, 0 for none, -1 as the host and the flag say (the tests).
 */
void mg_mmap_set_app_high(int on);
/*
 * Every address asked for followed where its range is free (the flag mmap-follow-hints): 1, 0, -1 as the flag says; 2 as
 * 0.1.0.758 had it, where the range is not free the mapping going anywhere, not lined up (the tests).
 */
void mg_mmap_set_follow_hints(int on);
/* How many read-only mappings of a file were given the view of the same bytes there was (mg_libc_mem.c, view_again). */
u32 mg_mmap_views_again(void);
/* The addresses mmap was given without MAP_FIXED on a host's 64 KB: followed, taken for how to line the mapping up, neither. */
void mg_mmap_hints(u32 *followed, u32 *lined_up, u32 *passed);
void *mg_g_calloc(size_t n, size_t m);
void *mg_g_realloc(void *p, size_t n);
void mg_g_free(void *p);
char *mg_g_strdup(const char *s);

/* --------------------------------------------------------------- the file system
 *
 * Guest paths are Android's; these say where they are on the host. Both
 * before an app's code runs (run/mg_run.c calls them, in this order).
 *
 * mg_fs_configure: the app's own folders. `internal_dir` is its
 * /data/data/<package>. `external_dir` is where its own part of the shared
 * storage is kept: /storage/emulated/0/Android/data/<package> is
 * <external_dir>/Android/data/<package>, and Android/obb/<package> likewise.
 *
 * mg_fs_shared_storage: the storage every app shares, /storage/emulated/0
 * (which /sdcard, /mnt/sdcard, /storage/self/primary and /storage/sdcard0
 * are other names of). `shared_dir` is its folder on the host, where
 * Android's standard folders are made (Music, Pictures, Download...). A link
 * takes the place of the folder of its name there: /storage/emulated/0/<name>
 * is then the foreign path of `root` (host/mg_host.h), one of the phone's own
 * folders. A name is one part of a path. Links of an earlier call are gone.
 *
 * mg_fs_other_app: another app's own part of the shared storage, kept in its
 * own folder as mg_fs_configure keeps this app's (`external_dir` is that
 * app's): its Android/data/<package> and Android/obb/<package> are there for
 * this app too, those of them that exist, as Android 9 lets an app with the
 * storage permission reach them. Nothing for this app's own package.
 *
 * mg_fs_other_apps: who looks for the other apps' parts, and not before a path
 * asks for one: `find` is called once, with `user`, the first time a path in
 * /storage/emulated/0/Android/data or Android/obb is in no mount of this
 * app's own, or one of the two folders is listed, and calls mg_fs_other_app
 * for each app it finds (it reads the host's folders alone, no guest path).
 * Most apps never ask, and the folders of some hundred apps that ran here take
 * a tenth of a second to look through on a phone. The parts an earlier `find`
 * mounted are gone. NULL: nobody looks.
 *
 * mg_fs_other_apks: who knows where another app's APKs are. The first time a
 * path in /data/app/<package>-1 of a package that is not this app's is in no
 * mount, `find` is asked for that file of the package's: "base.apk" for the
 * folder itself or anything in it but a split, "split_<name>.apk" for a split
 * -- the host path of the file (malloc'd, freed here), or NULL when the app
 * has none such here. The file is then /data/app/<package>-1/<file>, to be
 * read and not written -- where ApplicationInfo.sourceDir and splitSourceDirs
 * say another app's APKs are (megler.PhoneApps), as on Android, where every
 * app's APKs are readable by all. `find` reads the host's files alone, no
 * guest path. NULL: no other app's APK is there.
 */
typedef struct mg_fs_link {
    const char *name;
    int root;
    bool read_only;                    /* access(W_OK) says no; the writes themselves are refused by whoever owns the root */
} mg_fs_link;
void mg_fs_configure(const char *package, const char *internal_dir, const char *external_dir);
void mg_fs_shared_storage(const char *shared_dir, const mg_fs_link *links, int count);
void mg_fs_other_app(const char *package, const char *external_dir);
void mg_fs_other_apps(void (*find)(void *user), void *user);
void mg_fs_other_apks(char *(*find)(const char *package, const char *file, void *user), void *user);
/* The host path of a guest path, malloc'd; NULL for a path that has no place (it then does not exist). */
char *mg_fs_host_path(const char *guest_path);
const char *mg_fs_internal_dir(void);  /* guest paths */
const char *mg_fs_external_dir(void);
const char *mg_fs_package(void);
/* A library's path as Android has it: the system's (/system/lib/<name>) or the app's APK's (/data/app/...); malloc'd. */
char *mg_fs_lib_path(const char *name, bool system);
/*
 * Memory of the runtime's that Android has in one of its own libraries' mappings, listed in /proc/self/maps as part of
 * that system library (`name`, "libart.so"), read-only as its RELRO is: the JNI function table (jni/mg_jni.c). [lo, hi)
 * page by page; a span that overlaps a mapping listed already is left out.
 */
void mg_fs_maps_add_system(const void *lo, const void *hi, const char *name);
/* The same for code of that library's (r-xp): the JNI functions' stubs (jni/mg_jni.c), libart.so's code on Android. */
void mg_fs_maps_add_system_code(const void *lo, const void *hi, const char *name);
/* The lines of `name` added so, gone from maps (a library file of that name has taken their place). */
void mg_fs_maps_drop_system(const char *name);
/* The Android process the app runs as where it is another than its package's (megler.Processes.own): /proc/self says it. */
void mg_fs_set_process(const char *process);

/* Writes what an app wrote into shared file mappings back to their files (mg_libc_mem.c); at the app's end. */
void mg_mem_write_back(void);
bool mg_mmap_fork_unsupported(void);
bool mg_bionic_has_arm64_process_host(void);
/* The same, waiting for each mapping's turn, for the mappings of up to `largest` bytes (0: all): every few seconds. */
void mg_mem_write_back_all(size_t largest);
/* All of them, waiting for the lock no later than `deadline` (monotonic ns), false when it gave up: as the app is suspended. */
bool mg_mem_write_back_all_until(u64 deadline);
/* A look at who holds the mappings' lock (mg_holder_look), for the hang report: false when nobody does. */
bool mg_mem_lock_look(mg_hold_seen *seen);
/* Whether the calling thread holds the mappings' lock: the descriptors' lock is never taken so (mg_libc_io.c, io_lock_wanted). */
bool mg_mem_lock_mine(void);
/* For the tests: called as a write-back is about to read and write its file, the mappings' lock let go. NULL in the app. */
extern void (*volatile mg_mem_write_back_io_hook)(void);
/*
 * Whether any copy of a file is mapped shared; and what was written to a file (a held one, mg_fd_hold) through a descriptor,
 * `n` bytes at `at`, copied into every such mapping of it, as the kernel's mappings of a file show what is written to it.
 */
bool mg_mem_file_copies(void);
void mg_mem_file_written(void *file, u64 at, const void *buf, size_t n);
/* What madvise has given back to the host so far, and how much of it was touched (committed) again since. */
void mg_mmap_given_back(u64 *given, u64 *again);
/* The faults the mmap layer repaired, by kind, since the start: given back and touched again, repaired by another thread
   meanwhile, healed, flipped between writable and executable, filled from their file as touched (mg_libc_mem.c, fix_fault). */
void mg_mmap_fault_kinds(u32 *back, u32 *race, u32 *heal, u32 *wx, u32 *lazy);
/* For the tests: how many places of the app's changed code were looked up among its library's symbols for the log so far. */
u32 mg_mmap_code_change_lookups(void);
/* What the app's mappings hold now, as far as they are its own (mapped, not made no-access, not given back): anonymous
   memory, and the copies of files mapped privately. Views of shared memory are not in it. */
void mg_mmap_usage(u64 *anon, u64 *files);
/* The app's mappings by file (a copy or a view) and anonymous ones by the library that made them, the largest first, into `out` (mg_libc_mem.c). */
void mg_mmap_census(char *out, size_t cap);
/* The tests': a private mapping of a regular file by any code a copy-on-write view (mg_libc_mem.c, region.cow), not the runtime's alone. */
void mg_mmap_set_cow_any(int on);
/*
 * The tests': a writable shared mapping of a regular file opened for reading and writing, by any code, a view of the file
 * (mg_libc_mem.c, mmap: the runtime's alone otherwise); and how many such views were made so far.
 */
void mg_mmap_set_shared_views_any(int on);
u32 mg_mmap_shared_views(void);
/*
 * Private mappings of shared memory never written (ART's spaces), 1 MB or more: committed as touched (mg_libc_mem.c,
 * zero_lazy_wanted). The tests' switch (-1: as the flag mmap-zero-committed says, 0: committed at once, 1: as touched);
 * the bytes mapped so far, and of them those touched (committed) since.
 */
void mg_mmap_set_zero_lazy(int on);
void mg_mmap_zero_lazy(u64 *mapped, u64 *touched);
/* The addresses the app's views take: of shared memory, and of files (read-only, a view shared by mappings counted once). */
void mg_mmap_view_usage(u64 *shm, u64 *files);
/* How many of the app's mappings (of 32 MB or less, not Go's up-front reservations) found no room so far: told to it as memory running short (drivers/mg_java.c). */
u32 mg_mmap_refused(void);
/* Go's runtime's reservations up front refused on a 32-bit host (mg_libc_mem.c, go_up_front_refused): how many, and their bytes. */
void mg_mmap_go_refused(u32 *count, u64 *bytes);
/*
 * Whose the app's private mapping that starts at `base` is, said for the census of the addresses: "Go's runtime in <library>",
 * "<library>'s mappings", "the app's mappings"; NULL when no mapping of the app's starts there.
 */
const char *mg_mmap_whose(const void *base);
/* Whose a view of the app's at `base` is, named for the address map ("libchrome.so's views"), or NULL. */
const char *mg_mmap_view_whose(const void *base);
/* Whether an address is in a mapping of the app's (mmap's, of a library's or of its own code): not the layer's own memory. */
bool mg_mmap_holds(const void *p);
#if defined(MG_WP81) && MG_ARCH_ARM32
bool mg_mmap_live_page(const void *p);
#endif
/*
 * The app's mappings of regular files (mmap's, not shared memory), as /proc/self/maps and /proc/self/map_files say them:
 * a run of pages each, the file's offset at its start, the inode, PROT_* and MAP_SHARED as mapped, the guest path the file
 * was opened by. Malloc'd, `*count` of them, in no order; mg_mmap_files_free lets them go.
 */
typedef struct mg_mmap_file {
    mg_addr lo, hi;
    u64 offset;
    u32 ino;
    int prot;
    bool shared;
    char *path;
} mg_mmap_file;
mg_mmap_file *mg_mmap_files(u32 *count);
void mg_mmap_files_free(mg_mmap_file *files, u32 count);

/* Android system properties, for __system_property_get. */
int mg_sysprop_foreach(void (*visit)(const void *, void *), void *cookie);
const void *mg_sysprop_find_nth(unsigned index);
const char *mg_sysprop(const char *name);
void mg_sysprop_set(const char *name, const char *value);

/*
 * The phone's time zone as tzdata names it ("Europe/Moscow"), which the shell knows and says (megler_set_timezone); "" until
 * it has, and after NULL or "". The property persist.sys.timezone says the same, "UTC" while there is none: it is where
 * Android's own code looks (ICU's default zone, an app's __system_property_get). The Java runtime asks mg_timezone_id for
 * libcore's default zone (dvm/mg_dvm_art.c). Set before an app runs: both read it once. The C library's localtime does not
 * read it; it has the host's offset for each instant (mg_time_utc_offset).
 */
void mg_timezone_set(const char *id);
const char *mg_timezone_id(void);
/*
 * The phone's language and region (megler_set_locale), a BCP 47 tag: "en-US" until one is set, and in place of one that does
 * not begin with a language (two or three letters). The property persist.sys.locale says it. mg_locale_parts gives its
 * language, lower case, and its region, upper case ("" when it names none): "zh-Hant-TW" is "zh" and "TW".
 */
void mg_locale_set(const char *tag);
const char *mg_locale_tag(void);
void mg_locale_parts(char *language, size_t language_size, char *region, size_t region_size);

/* exit() from guest code: the driver decides what it means (the default ends the process). */
extern void (*mg_guest_exit_hook)(int status);
/*
 * A fatal error the app's own code ran into that Android's libc ends with abort() -- __android_log_assert, __assert and
 * __assert2, a pure virtual or bad cast, a torn stack frame, a fortified call's bad argument, raise(SIGABRT) with no handler:
 * said in the log as an error, then ended as abort() from guest code ends (mg_libc_misc.c): the app's process alone where it
 * is one of its other processes, else the run, told to the driver (mg_guest_exit_hook, status 134) before the host's abort().
 */
MG_NORETURN void mg_guest_fatal(const char *fmt, ...) MG_PRINTF(1, 2);
/*
 * The tests' runs of an app that ends itself (core/tests/mg_java_tests.c): exit() from guest code tells the hook and then
 * stops the calling thread there for good, where it would end the process, so that the test goes on to read what the end
 * left -- megler_restart_asked, the files. Never set in a shell.
 */
extern volatile i32 mg_guest_exit_stays;
/*
 * exit() from guest code ends the process at once once the hook has been through, its exit handlers not run, as a killed
 * process runs none: an app that ends to be started again (mg_run_restart_asked), whose next process waits for this one
 * to be gone, and whose handlers took seconds and faulted in the WebView's library tearing it down (Viber, 0.1.0.758).
 */
extern volatile i32 mg_guest_exit_now;

/*
 * The app's other processes whose native code has a scope of the linker's own (mg_ld_set_scope: megler.Processes makes one
 * for each, and Chrome's renderer is such a process, with its own copy of libchrome.so): `pid` is what getpid answers
 * that process's code (the thread's scope says whose it is), 0 to forget the scope. exit, _exit and exit_group from code
 * of such a scope end that process alone, as they end a process of its own on Android: mg_process_exit_hook is told
 * (the Java driver tells megler.Processes, which reports its death to whoever had bound its services), and the calling
 * thread never returns -- it waits for good, since a thread cannot be taken out of the one process here. The process's
 * other threads stop so too, and what it held is given back (mg_bionic_end_process).
 */
void mg_bionic_set_process(int ld_scope, int pid);
int mg_bionic_process_pid(int ld_scope);
extern void (*mg_process_exit_hook)(int ld_scope, int status);
/*
 * A fatal fault in guest code -- an illegal instruction (Chromium's IMMEDIATE_CRASH after its out-of-memory report), an
 * access violation, a trap -- on a thread of such a process's own (one its native code made, or a Java thread its classes
 * started) ends that process alone, as the kernel's signal ends it on Android, and abort() from its code likewise:
 * mg_bionic_fault_process says that process's pid (0 for any other thread, whose fault ends the app as before), and the
 * fault's handler (mg_core.c) sends the thread on to mg_bionic_fault_exit with 128 and the signal's number, which reports
 * the end as exit does (mg_process_exit_hook, with the signal's number negated as the status) and never returns.
 */
int mg_bionic_fault_process(void);
void mg_bionic_fault_exit(int status);
/*
 * exit, _exit and exit_group (`how`) from code of no such process, before they end the app: the JNI layer's
 * (jni/mg_jni.c, mg_jni_exit_guard), which ends instead the native method's call they were made under where it is
 * guarded -- code Android runs in a process of its own, Google Play services' DroidGuard -- and never returns then.
 */
extern void (*mg_guarded_exit_hook)(int status, const char *how);
/*
 * The process of linker scope `ld_scope` has ended (megler.Processes.end, for an isolated one): what it held is given back
 * as Android's kernel gives back a dead process's. Its threads -- those running its code -- stop for good at their next
 * look (park: a wait's end, a signal's check, an interruption in the middle of its code), and once none of them can run its
 * code again, a thread of the core's unloads its own copies of the libraries (mg_ld_unload_scope), unmaps what they mapped,
 * and forgets their exit functions, signal handlers and thread keys. A native method of its classes called later throws
 * instead of running (mg_bionic_scope_ended). Any thread.
 */
void mg_bionic_end_process(int ld_scope);
/* Whether the process of linker scope `ld_scope` has ended (mg_bionic_end_process). */
bool mg_bionic_scope_ended(int ld_scope);
/* A native method of the classes of the isolated process of `ld_scope` is called on this thread (+1), or has returned (-1). */
void mg_bionic_process_code(int ld_scope, int delta);
/* The thread keys that process made, or whose destructors are in `libs`, deleted (mg_pthread.c); how many. */
int mg_pthread_forget_keys(int ld_scope, mg_lib *const *libs, int n);
/* The app's mappings that code of `libs` made, unmapped whole (an ended process's: mg_bionic_end_process); the bytes. */
u64 mg_mem_unmap_made_by(mg_lib *const *libs, int n);
/*
 * What the mappings that code of linker scope `scope` made hold now -- an isolated process's own memory, which its
 * /proc/self/statm and status say (mg_libc_io.c): `own` its private memory committed (anonymous mappings and the layer's
 * copies of files, as Windows counts them; their pages the app may touch where the host does not say), `views` its views of
 * files and shared memory. Every process of the app is one process here, whose memory Windows counts as one: Chrome's renderer
 * took the whole of it for its own (0.1.0.806).
 */
void mg_mem_scope_usage(int scope, u64 *own, u64 *views);
/* Every live guest thread, under the threads' lock: fn must not take it, start or end a thread. */
void mg_gthreads_each(void (*fn)(mg_gthread *t, void *user), void *user);
/* The threads' stacks by how deep each has been used, the deepest first, into `out` (mg_bionic.c). */
void mg_stacks_census(char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MG_BIONIC_H */
