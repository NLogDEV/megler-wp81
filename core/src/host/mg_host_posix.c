/*
 * The host layer over POSIX: Linux, where the ARM32 build of the core runs
 * under qemu-arm so that the tests can execute guest code.
 */
#if !defined(_WIN32) && !defined(MG_CORE_ELF) && !defined(__APPLE__)

#if !defined(__QNXNTO__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* glibc: exposes the *at() / GNU extensions. On QNX it
                       * HIDES POSIX.1-2008 decls, so define _QNX_SOURCE there. */
#endif
#endif
#define _FILE_OFFSET_BITS 64
#include "mg_host.h"
#ifdef MG_WP81
/* ARM Linux tests exercise the phone looper's thread lifetime. */
extern void mg_looper_thread_end(void);
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <strings.h>
#if !defined(__QNXNTO__)
#include <sys/syscall.h>
#endif
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#if defined(__QNXNTO__)
/*
 * QNX (BlackBerry 10, ARMv7): no epoll, no Linux syscall() wrappers, no
 * AF_PACKET; the signal mcontext, anonymous shared memory, executable-memory
 * abilities and the thread-pointer coprocessor registers all differ. Every
 * such spot below is guarded by __QNXNTO__ with the Linux code kept in #else.
 */
#include <devctl.h>
#include <net/if_dl.h>
#include <process.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/procmgr.h>
#include <sys/iomsg.h>
/* (In QNX's C library, not in its dirent.h.) */
int dirfd(DIR *dirp);
#include <sys/storage.h>
#include <sys/syspage.h>
#include <utime.h>
#if defined(__arm__)
#include <arm/context.h>
#endif
/* Constants QNX's headers don't define; safe fallbacks for the build. */
#ifndef SA_RESTART
#define SA_RESTART 0
#endif
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 0   /* applied via fcntl(O_NONBLOCK) in sock_wrap */
#endif
#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0    /* applied via fcntl(FD_CLOEXEC) in sock_wrap */
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif
#ifndef AI_ADDRCONFIG
#define AI_ADDRCONFIG 0
#endif
#if !defined(IPV6_ADD_MEMBERSHIP) && defined(IPV6_JOIN_GROUP)
#define IPV6_ADD_MEMBERSHIP IPV6_JOIN_GROUP
#endif
#if !defined(IPV6_DROP_MEMBERSHIP) && defined(IPV6_LEAVE_GROUP)
#define IPV6_DROP_MEMBERSHIP IPV6_LEAVE_GROUP
#endif
#ifndef TCP_KEEPIDLE
#define TCP_KEEPIDLE (-1)   /* QNX lacks per-socket keepalive tuning; the */
#endif
#ifndef TCP_KEEPINTVL
#define TCP_KEEPINTVL (-1)  /* setsockopt then fails harmlessly at runtime */
#endif
#ifndef TCP_KEEPCNT
#define TCP_KEEPCNT (-1)
#endif
#include <limits.h>
/* QNX libc lacks fstatat/fdopendir/accept4 (prototypes exist, symbols don't),
 * so entries are stat'd by their full path. */
static int qnx_stat_in(const char *dir, const char *name, struct stat *s)
{
    char fp[PATH_MAX];
    if ((size_t)snprintf(fp, sizeof fp, "%s/%s", dir, name) >= sizeof fp) return -1;
    return stat(fp, s);
}
#else
#include <netpacket/packet.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#endif

#if defined(__QNXNTO__)
/* No MAP_NORESERVE semantics on QNX; MAP_LAZY (back pages on first touch) is the closest fit for a bare reservation. */
#ifdef MAP_LAZY
#define MG_RESERVE_EXTRA MAP_LAZY
#else
#define MG_RESERVE_EXTRA 0
#endif
#else
#define MG_RESERVE_EXTRA MAP_NORESERVE
#endif

#include "mg_host_android.h"

/* ---------------------------------------------------------------- memory */

static int prot_of(int prot)
{
    switch (prot) {
    case MG_PROT_R: return PROT_READ;
    case MG_PROT_RW: return PROT_READ | PROT_WRITE;
    case MG_PROT_RX: return PROT_READ | PROT_EXEC;
    case MG_PROT_RWX: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return PROT_NONE;
    }
}

#if defined(__QNXNTO__)
/*
 * QNX gates PROT_EXEC and MAP_FIXED behind procmgr abilities even for uid 0. A process self-grants them once, for both the
 * root and non-root domains and inherited across fork/spawn (the exact call proven on the device: probe/mg_probe.c). Called
 * from the first executable-memory request below, so any program that maps code gets it without a separate startup step.
 */
static void exec_abilities_once(void)
{
    static volatile i32 done;
    if (mg_atomic_cas(&done, 0, 1) != 0) return;
    procmgr_ability(0,
        PROCMGR_ADN_ROOT    | PROCMGR_AOP_ALLOW | PROCMGR_AOP_INHERIT_YES | PROCMGR_AID_PROT_EXEC,
        PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW | PROCMGR_AOP_INHERIT_YES | PROCMGR_AID_PROT_EXEC,
        PROCMGR_ADN_ROOT    | PROCMGR_AOP_ALLOW | PROCMGR_AOP_INHERIT_YES | PROCMGR_AID_MAP_FIXED,
        PROCMGR_ADN_NONROOT | PROCMGR_AOP_ALLOW | PROCMGR_AOP_INHERIT_YES | PROCMGR_AID_MAP_FIXED,
        PROCMGR_AID_EOL);
}
#else
#define exec_abilities_once() ((void)0)
#endif

void *mg_mem_reserve(size_t size)
{
    void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MG_RESERVE_EXTRA, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

/* (Linux places a mapping downward from the top of what is free already.) */
void *mg_mem_reserve_high(size_t size) { return mg_mem_reserve(size); }
/* (No stretch looked at here: placed as mg_mem_reserve places it.) */
void *mg_mem_reserve_largest(size_t size, size_t keep)
{
    (void)keep;
    return mg_mem_reserve(size);
}

/* Sections: an anonymous shared-memory object of that size (a memfd on Linux), viewed with mmap(MAP_SHARED). */
struct mg_section {
    int fd;
    /* (On an Android device whose kernel has no memfd: ashmem's, whose private views are copies made here.) */
    bool ashmem;
#if defined(__QNXNTO__)
    u64 size;
    bool on_file;                      /* moved to a file to be run (section_to_file) */
#endif
};

static volatile i32 g_views_kb;

static void views_count(size_t size, int sign) { mg_atomic_add(&g_views_kb, sign * (i32)((size + 1023) >> 10)); }

u32 mg_views_kb(void) { return (u32)g_views_kb; }

#if defined(__QNXNTO__)
/*
 * QNX anonymous shared memory. SHM_ANON (shm_open of an unnamed object) is used where the SDK declares it; this BB10 10.3.1
 * SDK does not, so fall back to the portable idiom: shm_open a uniquely named object with O_EXCL, then shm_unlink the name at
 * once so the object is anonymous and lives only as long as its descriptor and mappings. The object can still be mapped
 * MAP_SHARED several times (the RW/RX double-map the sections rely on).
 */
static int shm_anon_open(void)
{
#ifdef SHM_ANON
    return shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
#else
    static volatile i32 seq;
    char name[64];
    int fd, n = mg_atomic_add(&seq, 1);
    snprintf(name, sizeof(name), "/megler-sec-%d-%d", (int)getpid(), n);
    fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) shm_unlink(name);
    return fd;
#endif
}

/*
 * Code in a section. BB10 runs nothing of a shared-memory object: PROT_EXEC of one is EPERM (shm_open'd, shm_ctl ANON, a
 * read-only descriptor, /dev/shmem and /tmp alike; PROCMGR_AID_PROT_EXEC, PATH_TRUST, MEM_SPECIAL change nothing), while a
 * file of a real file system (the QNX6 one of /accounts) maps MAP_SHARED|PROT_EXEC beside a writable view of it, and the
 * two are the same pages (measured on the Leap: probe/shmexec.c). Sections stay shared memory -- most are ashmem's data, as
 * Chromium's, which a file would send to the flash -- and the first time one is to be run it moves: its bytes are copied
 * into a file of its own (unlinked at once: it lives as long as its descriptor and views), and every view of it made so far
 * is mapped again over itself (MAP_FIXED) from the file, at the same address with the same access. A view is then the
 * file's pages wherever it was made. So the views are kept in a table, by their base.
 *
 * (A write made through a view by another thread while the bytes are copied can be lost; the move happens when code is
 * first mapped, which an app does after it wrote the code, not while it writes.)
 */
typedef struct section_view {
    void *base;
    size_t size;
    u64 offset;
    int prot;
    mg_section *s;
} section_view;

static pthread_mutex_t g_views_lock = PTHREAD_MUTEX_INITIALIZER;
static section_view *g_views;
static int g_nviews, g_views_cap;

/* Under g_views_lock. */
static void view_add(mg_section *s, void *base, size_t size, u64 offset, int prot)
{
    if (g_nviews == g_views_cap) {
        int cap = g_views_cap ? g_views_cap * 2 : 64;
        section_view *n = (section_view *)realloc(g_views, (size_t)cap * sizeof(*n));
        if (n) {
            g_views = n;
            g_views_cap = cap;
        }
    }
    if (g_nviews < g_views_cap) {
        section_view *v = &g_views[g_nviews++];
        v->base = base;
        v->size = size;
        v->offset = offset;
        v->prot = prot;
        v->s = s;
    }
}

static void view_remove(void *base)
{
    int i;
    pthread_mutex_lock(&g_views_lock);
    for (i = 0; i < g_nviews; i++)
        if (g_views[i].base == base) {
            g_views[i] = g_views[--g_nviews];
            break;
        }
    pthread_mutex_unlock(&g_views_lock);
}

/* The views of a section that is closed stay (until unmapped), but no longer move with it. */
static void views_forget(mg_section *s)
{
    int i;
    pthread_mutex_lock(&g_views_lock);
    for (i = 0; i < g_nviews; i++)
        if (g_views[i].s == s) g_views[i].s = NULL;
    pthread_mutex_unlock(&g_views_lock);
}

/* A new file, unlinked, in a folder whose files may be run: the first of these that takes one (kept once found). */
static int section_file_open(u64 size)
{
    static char dir[512];
    static volatile i32 seq;
    const char *tries[6];
    int n = 0, k;
    if (dir[0]) {
        tries[n++] = dir;
    } else {
        tries[n++] = getenv("MEGLER_SECTIONS");
        tries[n++] = getenv("TMPDIR");
        tries[n++] = "./tmp";
        tries[n++] = "./data";
        tries[n++] = "/accounts/1000/shared/misc";
        tries[n++] = ".";
    }
    for (k = 0; k < n; k++) {
        char path[600];
        int fd;
        void *x;
        if (!tries[k] || !tries[k][0]) continue;
        snprintf(path, sizeof(path), "%s/.megler-code-%d-%d", tries[k], (int)getpid(), (int)mg_atomic_add(&seq, 1));
        fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0700);
        if (fd < 0) continue;
        unlink(path);
        if (ftruncate(fd, (off_t)size) != 0) {
            close(fd);
            continue;
        }
        /* Whether this file system lets its files run (/tmp's does not). */
        x = mmap(NULL, MG_PAGE, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
        if (x == MAP_FAILED) {
            close(fd);
            continue;
        }
        munmap(x, MG_PAGE);
        if (!dir[0] && strlen(tries[k]) < sizeof(dir)) strcpy(dir, tries[k]);
        return fd;
    }
    return -1;
}

/* The move (see above), under g_views_lock. False when no file could be had or a view could not be put over itself. */
static bool section_to_file(mg_section *s)
{
    int fd, i;
    u8 *from;
    u64 done;
    bool ok = true;
    if (s->on_file) return true;
    fd = section_file_open(s->size);
    if (fd < 0) return false;
    from = (u8 *)mmap(NULL, (size_t)s->size, PROT_READ, MAP_SHARED, s->fd, 0);
    if (from == MAP_FAILED) {
        close(fd);
        return false;
    }
    for (done = 0; done < s->size;) {
        ssize_t w = pwrite(fd, from + done, (size_t)(s->size - done), (off_t)done);
        if (w <= 0) break;
        done += (u64)w;
    }
    munmap(from, (size_t)s->size);
    if (done != s->size) {
        close(fd);
        return false;
    }
    for (i = 0; i < g_nviews; i++) {
        section_view *v = &g_views[i];
        void *again;
        if (v->s != s) continue;
        again = mmap(v->base, v->size, v->prot, MAP_SHARED | MAP_FIXED, fd, (off_t)v->offset);
        if (again != v->base) ok = false;
    }
    if (!ok) mg_err("host: a section moved to a file to be run left a view of it behind");
    close(s->fd);
    s->fd = fd;
    s->on_file = true;
    return ok;
}
#endif
void mg_views_set_high(int on) { (void)on; }

u32 mg_views_high_made(void) { return 0; }

mg_section *mg_section_create(u64 size)
{
    mg_section *s;
    int fd;
    bool ashmem = false;
    if (!size) return NULL;
#if defined(MG_HOST_ANDROID)
    fd = mg_android_shared_memory("megler-section", size, &ashmem);
    if (fd < 0) return NULL;
#else
    exec_abilities_once();
#if defined(__QNXNTO__)
    fd = shm_anon_open();
#else
    fd = (int)syscall(SYS_memfd_create, "megler-section", 1u /* MFD_CLOEXEC */);
#endif
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return NULL;
    }
#endif
    s = (mg_section *)calloc(1, sizeof(*s));
    if (!s) {
        close(fd);
        return NULL;
    }
    s->fd = fd;
    s->ashmem = ashmem;
#if defined(__QNXNTO__)
    s->size = size;
#endif
    return s;
}

mg_section *mg_section_create_code(u64 size)
{
#if defined(__QNXNTO__)
    mg_section *s;
    int fd;
    if (!size) return NULL;
    exec_abilities_once();
    fd = section_file_open(size);
    if (fd < 0) return mg_section_create(size);
    s = (mg_section *)calloc(1, sizeof(*s));
    if (!s) {
        close(fd);
        return NULL;
    }
    s->fd = fd;
    s->size = size;
    s->on_file = true;
    return s;
#else
    return mg_section_create(size);
#endif
}

void *mg_section_map(mg_section *s, u64 offset, size_t size, bool writable, void **base)
{
    void *v;
    int prot = PROT_READ | (writable ? PROT_WRITE : 0);
    if (!s || !size) return NULL;
#if defined(__QNXNTO__)
    /* (Under the lock: a move of the section in the meantime would leave this one on the old pages.) */
    pthread_mutex_lock(&g_views_lock);
    v = mmap(NULL, size, prot, MAP_SHARED, s->fd, (off_t)offset);
    if (v != MAP_FAILED) view_add(s, v, size, offset, prot);
    pthread_mutex_unlock(&g_views_lock);
#else
    v = mmap(NULL, size, prot, MAP_SHARED, s->fd, (off_t)offset);
#endif
    if (v == MAP_FAILED) return NULL;
    views_count(size, 1);
    if (base) *base = v;
    return v;
}

void *mg_section_map_code(mg_section *s, u64 offset, size_t size, void **base)
{
    void *v;
    if (!s || !size) return NULL;
#if defined(__QNXNTO__)
    pthread_mutex_lock(&g_views_lock);
    v = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_SHARED, s->fd, (off_t)offset);
    if (v == MAP_FAILED && !s->on_file && section_to_file(s)) v = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_SHARED, s->fd, (off_t)offset);
    if (v != MAP_FAILED) view_add(s, v, size, offset, PROT_READ | PROT_EXEC);
    pthread_mutex_unlock(&g_views_lock);
#else
    v = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_SHARED, s->fd, (off_t)offset);
#endif
    if (v == MAP_FAILED) return NULL;
    views_count(size, 1);
    if (base) *base = v;
    return v;
}

/* A copy-on-write view (MAP_PRIVATE) at exactly `at`, no access until protected: the kernel's hint, followed where the range is free. */
void *mg_section_map_private(mg_section *s, u64 offset, size_t size, void *at)
{
    void *v;
    if (!s || !size || !at) return NULL;
    if (s->ashmem) {
        /*
         * ashmem's private view is anonymous memory, not a copy of the region: a copy is made, by a view of the region.
         * `at` is taken first: the view read from, placed where the kernel likes, went to `at` itself when it had just
         * been given back (a library's image, ld/mg_ld_text.c), and the copy could not be put there (an Xperia Z Ultra,
         * Android 5.1, kernel 3.4).
         */
        void *from;
        v = mmap(at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (v == MAP_FAILED) return NULL;
        if (v != at) {
            munmap(v, size);
            return NULL;
        }
        from = mmap(NULL, size, PROT_READ, MAP_SHARED, s->fd, (off_t)offset);
        if (from == MAP_FAILED) {
            munmap(v, size);
            return NULL;
        }
        memcpy(v, from, size);
        munmap(from, size);
        mprotect(v, size, PROT_NONE);
        views_count(size, 1);
        return v;
    }
#if defined(__QNXNTO__)
    /*
     * A private view is to be run (a library's text): of a file, whose private mappings BB10 lets run and keeps
     * copy-on-write -- the pages no copy wrote shared by every copy through the file's cache, a page a copy writes its own.
     * A section still in shared memory goes to its file first (its other views with it).
     */
    if (!s->on_file) {
        bool moved;
        pthread_mutex_lock(&g_views_lock);
        moved = section_to_file(s);
        pthread_mutex_unlock(&g_views_lock);
        if (!moved) return NULL;
    }
#endif
    v = mmap(at, size, PROT_NONE, MAP_PRIVATE, s->fd, (off_t)offset);
    if (v == MAP_FAILED) return NULL;
    if (v != at) {
        munmap(v, size);
        return NULL;
    }
    views_count(size, 1);
    return v;
}

/*
 * Whether libraries' code can be one section's views (ld/mg_ld_text.c): a view must show what is written into the section
 * after it was made, as the loader fills its texts as they are touched. memfd's private views do; ashmem's are copies made
 * when they are mapped (above), so a kernel without memfd (before 3.17: the phones of Android 4.4 to 7) keeps each copy
 * of a library's code private -- else a library's code was the zeros of a page not yet filled, and its constructors were
 * called at addresses of the file not moved to the copy's (an Xperia Z Ultra, Android 5.1: the self-test's libt_basic.so).
 */
bool mg_section_code_views(void)
{
#if defined(MG_HOST_ANDROID)
    static volatile i32 known = -1;
    if (known < 0) {
        mg_section *s = mg_section_create(4096);
        i32 k = s && !s->ashmem ? 1 : 0;
        mg_section_close(s);
        if (!k) mg_info("host: no memfd in this kernel, and ashmem's private views are copies: each copy of a library keeps its code of its own");
        known = k;
    }
    return known == 1;
#else
    return true;
#endif
}

/* A view of a file holds its file here: an unlinked or replaced file stays for whoever has it mapped. */
bool mg_view_holds_file(const void *base) { return base != NULL; }

void mg_section_unmap(void *base, size_t size)
{
    if (!base || !size) return;
#if defined(__QNXNTO__)
    view_remove(base);
#endif
    munmap(base, size);
    views_count(size, -1);
}

bool mg_section_write(mg_section *s, u64 offset, const void *buf, size_t n)
{
    const u8 *p = (const u8 *)buf;
    if (!s) return false;
    while (n) {
        ssize_t w = pwrite(s->fd, p, n, (off_t)offset);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        offset += (u64)w;
        n -= (size_t)w;
    }
    return true;
}

void mg_section_close(mg_section *s)
{
    if (!s) return;
#if defined(__QNXNTO__)
    views_forget(s);
#endif
    close(s->fd);
    free(s);
}

void *mg_mem_reserve_at(void *p, size_t size)
{
    /* A hint, which the kernel follows when the range is free; anything else is given back. */
    void *got = p ? mmap(p, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MG_RESERVE_EXTRA, -1, 0) : MAP_FAILED;
    if (got == MAP_FAILED) return NULL;
    if (got != p) {
        munmap(got, size);
        return NULL;
    }
    return got;
}

/*
 * The write watch made of page protection: QNX's, and an Android phone's, whose old kernel has no soft-dirty bits (3.11)
 * nor userfaultfd's write protection (5.7) to be asked instead. Without it, on the Xperia Z Ultra (Android 5.1, 3.4), every
 * collection of VK's 155 MB stopped the app for 350 to 400 ms while it marked, one every second or so as it ran.
 */
#if defined(__QNXNTO__) || defined(MG_HOST_ANDROID)
#define MG_WATCH_BY_PROTECTION 1
#else
#define MG_WATCH_BY_PROTECTION 0
#endif

#if MG_WATCH_BY_PROTECTION
/*
 * A write watch of QNX's (mg_mem_alloc_watched): QNX has none of its own, as Windows' MEM_WRITE_WATCH is; it is made of page
 * protection. A watched page is read-only until it is written: the write faults, and the fault handler (on_signal) notes
 * the page written and makes it writable, and the store is done again (QNX resumes a fault whose page was made accessible
 * in its handler: probe/segvprobe.c). Starting the watch again (mg_mem_written_pages' reset) makes the written pages
 * read-only once more. A page is so in one of three states: read-only and not written, writable and written, or neither
 * (decommitted) -- never writable and not written, so no store is missed; the state is changed under one lock, signals
 * blocked meanwhile (a thread stopped holding it would stop the collector that asks). What the system itself writes into a
 * watched page (a read(2) into a buffer there) cannot fault into the handler: the host opens those pages first
 * (BEFORE_SYSTEM_WRITE). Without it every collection of the Java heap stopped the app while it marked, 0.6 to 0.9 s each
 * in Play Store on the Leap.
 */
#define WATCH_REGIONS 1024
typedef struct watch_region {
    u8 *volatile base;                 /* NULL: a free entry */
    size_t size;
    u32 *written, *ro;                 /* a bit a page */
} watch_region;
static watch_region g_watched[WATCH_REGIONS];
static volatile i32 g_nwatched;        /* entries in use or once used */
static pthread_mutex_t g_watch_mx = PTHREAD_MUTEX_INITIALIZER;

#define WBIT(a, i) (((a)[(i) >> 5] >> ((i) & 31)) & 1u)
#define WSET(a, i) ((a)[(i) >> 5] |= 1u << ((i) & 31))
#define WCLR(a, i) ((a)[(i) >> 5] &= ~(1u << ((i) & 31)))

/*
 * The signals a thread holds back while it has the watch's lock: every one, the collector's stop among them. On 32-bit
 * bionic before API 28 sigset_t is 32 bits and pthread_sigmask holds back none of the real-time signals past it -- the
 * stop's (SUSPEND_SIGNAL, bionic's SIGRTMIN being 35) among them: a thread was stopped holding the lock, and the
 * collector's helpers, asking for the written pages at the second stop, waited for it until the stop's watch gave the
 * stop up 5 s later, the app standing still (VK starting on the Xperia Z Ultra, every other start). There the kernel's
 * own mask of 64 signals is set (rt_sigprocmask).
 */
#if defined(__BIONIC__) && !defined(__LP64__)
typedef struct { unsigned long w[2]; } watch_mask;
static void watch_mask_block(watch_mask *old)
{
    watch_mask all;
    all.w[0] = all.w[1] = ~0ul;
    syscall(__NR_rt_sigprocmask, SIG_BLOCK, &all, old, sizeof(all));
}
static void watch_mask_set(const watch_mask *old) { syscall(__NR_rt_sigprocmask, SIG_SETMASK, old, NULL, sizeof(*old)); }
#else
typedef sigset_t watch_mask;
static void watch_mask_block(watch_mask *old)
{
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, old);
}
static void watch_mask_set(const watch_mask *old) { pthread_sigmask(SIG_SETMASK, old, NULL); }
#endif

/*
 * Signals blocked only once the lock is had: a thread that waits for it stays open to the collector's stop meanwhile (with
 * them blocked while it waited, a stop of Play Store's waited 445 ms for one). Tried with them blocked, and if it is held,
 * let go and waited for a little.
 */
static void watch_lock(watch_mask *old)
{
    int tries = 0;
    for (;;) {
        watch_mask_block(old);
        if (pthread_mutex_trylock(&g_watch_mx) == 0) return;
        watch_mask_set(old);
        /* (Never the lock itself with signals open: a thread stopped holding it would stop the collector.) */
        if (++tries < 20) {
            sched_yield();
        } else {
            struct timespec ts = { 0, 100000 };
            nanosleep(&ts, NULL);
        }
    }
}

static void watch_unlock(const watch_mask *old)
{
    pthread_mutex_unlock(&g_watch_mx);
    watch_mask_set(old);
}

/* The region holding p (unlocked: looked at again under the lock before use). */
static watch_region *watch_find(const void *p)
{
    i32 i, n = g_nwatched;
    for (i = 0; i < n; i++) {
        u8 *b = g_watched[i].base;
        if (b && (const u8 *)p >= b && (const u8 *)p < b + g_watched[i].size) return &g_watched[i];
    }
    return NULL;
}

/* Under the lock: the pages of [p, p + size) in watched regions made writable and written (open) or left so and not written, decommitted (!open). */
static void watch_mark_locked(const void *p, size_t size, bool open)
{
    i32 i, n = g_nwatched;
    const u8 *a = (const u8 *)p, *e = a + size;
    for (i = 0; i < n; i++) {
        watch_region *r = &g_watched[i];
        size_t k, k0, k1;
        if (!r->base || e <= r->base || a >= r->base + r->size) continue;
        k0 = (size_t)((a > r->base ? a : r->base) - r->base) / MG_PAGE;
        k1 = ((size_t)((e < r->base + r->size ? e : r->base + r->size) - r->base) + MG_PAGE - 1) / MG_PAGE;
        for (k = k0; k < k1; k++) {
            WCLR(r->ro, k);
            if (open) WSET(r->written, k);
            else WCLR(r->written, k);
        }
    }
}

static bool watch_overlaps(const void *p, size_t size)
{
    i32 i, n = g_nwatched;
    const u8 *a = (const u8 *)p, *e = a + size;
    for (i = 0; i < n; i++) {
        u8 *b = g_watched[i].base;
        if (b && e > b && a < b + g_watched[i].size) return true;
    }
    return false;
}

/* What the system is about to write into: its watched pages not yet written opened, as a store there would. */
static void watch_system_write(void *p, size_t size)
{
    watch_mask old;
    i32 i, n;
    const u8 *a = (const u8 *)p, *e = a + size;
    if (!g_nwatched || !size || !watch_overlaps(p, size)) return;
    watch_lock(&old);
    n = g_nwatched;
    for (i = 0; i < n; i++) {
        watch_region *r = &g_watched[i];
        size_t k, k0, k1, run;
        if (!r->base || e <= r->base || a >= r->base + r->size) continue;
        k0 = (size_t)((a > r->base ? a : r->base) - r->base) / MG_PAGE;
        k1 = ((size_t)((e < r->base + r->size ? e : r->base + r->size) - r->base) + MG_PAGE - 1) / MG_PAGE;
        for (k = k0; k < k1;) {
            if (!WBIT(r->ro, k)) {
                k++;
                continue;
            }
            for (run = k; k < k1 && WBIT(r->ro, k); k++) {}
            if (mprotect(r->base + run * MG_PAGE, (k - run) * MG_PAGE, PROT_READ | PROT_WRITE) == 0)
                for (; run < k; run++) {
                    WCLR(r->ro, run);
                    WSET(r->written, run);
                }
        }
    }
    watch_unlock(&old);
}

/* Under the lock: every read-only run of pages [k0, k1) of `r` made writable and written, each run one mprotect (a mapping). */
static void watch_open_locked(watch_region *r, size_t k0, size_t k1)
{
    size_t k, run;
    for (k = k0; k < k1;) {
        if (!WBIT(r->ro, k)) {
            k++;
            continue;
        }
        for (run = k; k < k1 && WBIT(r->ro, k); k++) {}
        if (mprotect(r->base + run * MG_PAGE, (k - run) * MG_PAGE, PROT_READ | PROT_WRITE) == 0)
            for (; run < k; run++) {
                WCLR(r->ro, run);
                WSET(r->written, run);
            }
    }
}

/* A fault at `a`: a store into a watched page not yet written -- noted, the page made writable, the store done again. */
static bool watch_fault(mg_addr a)
{
    watch_region *r = watch_find((const void *)a);
    watch_mask old;
    bool done = false;
    if (!r) return false;
    watch_lock(&old);
    if (r->base && (u8 *)a >= r->base && (u8 *)a < r->base + r->size) {
        size_t k = (size_t)((u8 *)a - r->base) / MG_PAGE;
        if (WBIT(r->ro, k)) {
            if (mprotect(r->base + k * MG_PAGE, MG_PAGE, PROT_READ | PROT_WRITE) == 0) {
                WCLR(r->ro, k);
                WSET(r->written, k);
                done = true;
            } else {
                /*
                 * (Linux: no mapping left to split the page off into -- vm.max_map_count, 65530 -- as a page opened between
                 * read-only ones takes two. Every read-only run of the region is opened instead, each a whole mapping,
                 * which merges them, and taken for written: the collector looks at them all, and nothing is missed.)
                 */
                watch_open_locked(r, 0, r->size / MG_PAGE);
                done = !WBIT(r->ro, k);
            }
        } else {
            /* (Opened by another thread meanwhile: writable now.) */
            done = WBIT(r->written, k) != 0;
        }
    }
    watch_unlock(&old);
    return done;
}

static void watch_forget(void *p)
{
    watch_mask old;
    i32 i;
    if (!g_nwatched) return;
    watch_lock(&old);
    for (i = 0; i < g_nwatched; i++)
        if (g_watched[i].base == (u8 *)p) {
            g_watched[i].base = NULL;
            free(g_watched[i].written);
            free(g_watched[i].ro);
            g_watched[i].written = g_watched[i].ro = NULL;
            break;
        }
    watch_unlock(&old);
}
#endif

bool mg_mem_commit(void *p, size_t size, int prot)
{
    exec_abilities_once();
#if MG_WATCH_BY_PROTECTION
    if (g_nwatched && watch_overlaps(p, size)) {
        watch_mask old;
        bool ok;
        watch_lock(&old);
        ok = mprotect(p, size, prot_of(prot)) == 0;
        if (ok) watch_mark_locked(p, size, true);
        watch_unlock(&old);
        return ok;
    }
#endif
    return mprotect(p, size, prot_of(prot)) == 0;
}

bool mg_mem_rwx(void) { exec_abilities_once(); return true; }

bool mg_mem_protect(void *p, size_t size, int prot)
{
    return mprotect(p, size, prot_of(prot)) == 0;
}

bool mg_mem_stack_end(void *p, size_t size) { return mprotect(p, size, PROT_NONE) == 0; }

bool mg_mem_decommit(void *p, size_t size)
{
    void *q;
#if MG_WATCH_BY_PROTECTION
    if (g_nwatched && watch_overlaps(p, size)) {
        watch_mask old;
        watch_lock(&old);
        q = mmap(p, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MG_RESERVE_EXTRA | MAP_FIXED, -1, 0);
        if (q != MAP_FAILED) watch_mark_locked(p, size, false);
        watch_unlock(&old);
        return q != MAP_FAILED;
    }
#endif
    q = mmap(p, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MG_RESERVE_EXTRA | MAP_FIXED, -1, 0);
    return q != MAP_FAILED;
}

bool mg_mem_protect_committed(void *p, size_t size, int prot) { return mg_mem_protect(p, size, prot); }
i64 mg_mem_committed(const void *p, size_t size)
{
    (void)p;
    (void)size;
    return -1;
}

i64 mg_mem_touched_from(const void *lo, const void *hi)
{
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t a = ((uintptr_t)lo + page - 1) & ~(page - 1), end = (uintptr_t)hi & ~(page - 1);
    unsigned char v[64];
    while (a < end) {
        size_t n = (size_t)((end - a) / page), i;
        if (n > sizeof(v)) n = sizeof(v);
        if (mincore((void *)a, n * page, (void *)v) != 0) return -1;
        for (i = 0; i < n; i++)
            if (v[i] & 1) return (i64)((uintptr_t)hi - (a + i * page));
        a += n * page;
    }
    return 0;
}

size_t mg_mem_discard(void *p, size_t size, void (*fn)(u8 *at, size_t n, void *user), void *user)
{
    /* Decommitted as on Windows (no access until committed again, zero then), which is what the layer above is tried by. */
    if (fn) fn((u8 *)p, size, user);
    return mg_mem_decommit(p, size) ? size : 0;
}

static void (*g_before_system_write)(void *p, size_t size);
void mg_mem_set_before_system_write(void (*fn)(void *p, size_t size)) { g_before_system_write = fn; }

bool mg_mem_page_state(const void *p, bool *committed, int *prot)
{
    (void)p;
    (void)committed;
    (void)prot;
    return false;
}
int mg_mem_writable(const void *p)
{
    int fds[2], w;
    if (pipe(fds) != 0) return -1;
    w = write(fds[1], p, 1) != 1 ? 0 : read(fds[0], (void *)p, 1) == 1 ? 1 : 0;
    close(fds[0]);
    close(fds[1]);
    return w;
}
#if MG_WATCH_BY_PROTECTION
#define BEFORE_SYSTEM_WRITE(p, n) do { if (g_before_system_write && (n)) g_before_system_write((p), (n)); watch_system_write((p), (n)); } while (0)
#else
#define BEFORE_SYSTEM_WRITE(p, n) do { if (g_before_system_write && (n)) g_before_system_write((p), (n)); } while (0)
#endif
static void (*g_before_system_read)(const void *p, size_t size);
void mg_mem_set_before_system_read(void (*fn)(const void *p, size_t size)) { g_before_system_read = fn; }
#define BEFORE_SYSTEM_READ(p, n) do { if (g_before_system_read && (n)) g_before_system_read((p), (n)); } while (0)

void mg_mem_release(void *p, size_t size)
{
#if MG_WATCH_BY_PROTECTION
    watch_forget(p);
#endif
    munmap(p, size);
}

void mg_icache_flush(void *p, size_t size)
{
#if defined(__QNXNTO__)
    /* QNX: flush the data cache and invalidate the i-cache over the range (proven on the device: probe/mg_probe.c). */
    msync(p, size, MS_SYNC | MS_INVALIDATE_ICACHE);
#elif defined(__arm__) || defined(__aarch64__)
    __builtin___clear_cache((char *)p, (char *)p + size);
#else
    (void)p; (void)size;
#endif
}

void *mg_mem_alloc(size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

/* (QNX's and Android's write watch is made of page protection, above; elsewhere none: a caller takes every page for written.) */
void *mg_mem_alloc_watched(size_t size)
{
#if MG_WATCH_BY_PROTECTION
    size_t pages = size / MG_PAGE, words = (pages + 31) / 32;
    u32 *written, *ro;
    watch_mask old;
    i32 i;
    void *p;
    if (!size || size % MG_PAGE) return NULL;
    written = (u32 *)malloc(words * 4);
    ro = (u32 *)calloc(words, 4);
    p = written && ro ? mg_mem_alloc(size) : NULL;
    if (!p) {
        free(written);
        free(ro);
        return NULL;
    }
    /* (Written since it was made, every page, until the watch is first started again.) */
    memset(written, 0xff, words * 4);
    watch_lock(&old);
    for (i = 0; i < g_nwatched && g_watched[i].base; i++) {}
    if (i < WATCH_REGIONS) {
        g_watched[i].size = size;
        g_watched[i].written = written;
        g_watched[i].ro = ro;
        __sync_synchronize();
        g_watched[i].base = (u8 *)p;
        if (i == g_nwatched) g_nwatched = i + 1;
    }
    watch_unlock(&old);
    if (i >= WATCH_REGIONS) {
        free(written);
        free(ro);
        munmap(p, size);
        return NULL;
    }
    return p;
#else
    (void)size;
    return NULL;
#endif
}

/* (The space is not walked here: the caller makes it as before, mg_host.h.) */
void *mg_mem_alloc_fit(size_t size, bool watched)
{
    (void)size;
    (void)watched;
    return NULL;
}

void mg_mem_fit_window(void *lo, void *hi)
{
    (void)lo;
    (void)hi;
}

u32 mg_host_last_error(void) { return (u32)errno; }

int mg_mem_written_pages(void *p, size_t size, u32 *out, int max, bool reset)
{
#if MG_WATCH_BY_PROTECTION
    watch_region *r = g_nwatched ? watch_find(p) : NULL;
    watch_mask old;
    size_t k, k0, k1, run;
    int n = 0;
    if (!r) return -1;
    watch_lock(&old);
    if (!r->base || (u8 *)p < r->base || (u8 *)p + size > r->base + r->size) {
        watch_unlock(&old);
        return -1;
    }
    k0 = (size_t)((u8 *)p - r->base) / MG_PAGE;
    k1 = k0 + (size + MG_PAGE - 1) / MG_PAGE;
    for (k = k0; k < k1; k++)
        if (WBIT(r->written, k)) {
            if (n < max) out[n] = (u32)(k - k0);
            n++;
        }
    /* The watch started again: the written pages made read-only and not written (one that cannot be stays as it is). */
    if (reset)
        for (k = k0; k < k1;) {
            if (!WBIT(r->written, k)) {
                k++;
                continue;
            }
            for (run = k; k < k1 && WBIT(r->written, k); k++) {}
            if (mprotect(r->base + run * MG_PAGE, (k - run) * MG_PAGE, PROT_READ) == 0)
                for (; run < k; run++) {
                    WCLR(r->written, run);
                    WSET(r->ro, run);
                }
        }
    watch_unlock(&old);
    return n > max ? -1 : n;
#else
    (void)p;
    (void)size;
    (void)out;
    (void)max;
    (void)reset;
    return -1;
#endif
}

/*
 * The watch let go: the read-only pages of [p, p + size) made writable and written, a run at a time. VK's sweeps on the
 * Xperia Z Ultra wrote some 35,000 pages of its 140 MB heap, each a fault, two changes of the signal mask and an mprotect
 * that split a mapping, the four sweepers taking turns on the watch's lock and the kernel's: 0.5 s with the heap locked,
 * the app's threads waiting for it to make anything -- ExoPlayer's among them, and its track of 250 ms ran dry: a gap in
 * the music at every collection.
 */
void mg_mem_watch_open(void *p, size_t size)
{
#if MG_WATCH_BY_PROTECTION
    watch_region *r = g_nwatched ? watch_find(p) : NULL;
    watch_mask old;
    if (!r) return;
    watch_lock(&old);
    if (r->base && (u8 *)p >= r->base && (u8 *)p + size <= r->base + r->size) {
        const size_t k0 = (size_t)((u8 *)p - r->base) / MG_PAGE;
        watch_open_locked(r, k0, k0 + (size + MG_PAGE - 1) / MG_PAGE);
    }
    watch_unlock(&old);
#else
    (void)p;
    (void)size;
#endif
}

#if defined(__QNXNTO__)
/*
 * Every processor's stores under way finished (Windows' FlushProcessWriteBuffers), on QNX, which has no such call: the
 * calling thread is made to run on each processor in turn (its run mask, ThreadCtl), at a high priority meanwhile so
 * that it is not kept waiting there. For it to run on one, that processor has switched from whatever ran there through
 * the kernel's scheduler, whose locks are barriers: what that thread stored before is seen by what this one reads after
 * -- Linux's membarrier rests on the same. Then the mask and the priority as they were. False where it cannot be sure
 * it ran on every one (the collector then takes every page for written). With it the collector looks at the pages
 * written while it marked before its second stop, the app running (precleaning: mg_dvm_gc.c).
 */
bool mg_mem_flush_writes(void)
{
    struct sched_param was, high;
    int policy, i, n = _syspage_ptr ? _syspage_ptr->num_cpu : 1, tries;
    unsigned mask, all = 0;
    bool ok = true, raised = false, masked = false;
    if (n <= 1) {
        __sync_synchronize();
        return true;
    }
    if (n > 32) return false;
    if (pthread_getschedparam(pthread_self(), &policy, &was) == 0) {
        static const int prios[] = { 63, 40, 30, 21 };
        for (i = 0; i < (int)MG_COUNT(prios) && !raised; i++) {
            if (prios[i] <= was.sched_priority) break;
            high = was;
            high.sched_priority = prios[i];
            raised = pthread_setschedparam(pthread_self(), policy, &high) == 0;
        }
    }
    mask = 1u;
    if (ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET, &mask) == -1) ok = false;
    else {
        masked = true;
        all = mask ? mask : ~0u;
    }
    for (i = 0; ok && i < n; i++) {
        if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << i)) == -1) {
            ok = false;
            break;
        }
        for (tries = 0; (int)_cpupage_ptr->cpu != i && tries < 100; tries++) sched_yield();
        if ((int)_cpupage_ptr->cpu != i) ok = false;
        __sync_synchronize();
    }
    if (masked) ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)all);
    if (raised) pthread_setschedparam(pthread_self(), policy, &was);
    return ok;
}
#else
/* (Nothing is watched here: no store is ever to be found by a watch.) */
bool mg_mem_flush_writes(void) { return false; }
#endif

static u64 (*g_limit)(void), (*g_usage)(void);
void mg_mem_set_probe(u64 (*limit)(void), u64 (*usage)(void)) { g_limit = limit; g_usage = usage; }
#if defined(__QNXNTO__)
/*
 * QNX (BlackBerry 10): the phone's memory, as pidin info says it -- its RAM the syspage's "ram" entries, what is free the
 * size /proc gives in its stat -- and the process's own use, its private writable mappings (DCMD_PROC_MAPINFO), asked at
 * most once a second. Without them an app was told 1 GB, its use was 0 and the collector never saw memory short (the
 * owner asked whether Megler uses all the Leap's 2 GB, 2026-12-16). The process's limit is the phone's memory: BB10 gives
 * an app no smaller one; its 32-bit address space (1.7 GB) is the loader's to mind.
 */
static u64 qnx_physical(void)
{
    static u64 total;
    if (!total) {
        const struct asinfo_entry *as = SYSPAGE_ENTRY(asinfo);
        const char *strings = SYSPAGE_ENTRY(strings)->data;
        unsigned n = _syspage_ptr->asinfo.entry_size / sizeof(*as), i;
        for (i = 0; i < n; i++)
            if (!strcmp(strings + as[i].name, "ram")) total += as[i].end - as[i].start + 1;
    }
    return total;
}

static u64 qnx_available(void)
{
    struct stat st;
    return stat("/proc", &st) == 0 ? (u64)st.st_size : 0;
}

static u64 qnx_usage(void)
{
    static volatile i32 busy;
    static u64 last, at;
    u64 now = mg_time_monotonic_ns();
    if (at && now - at < 1000000000ull) return last;
    if (mg_atomic_xchg(&busy, 1)) return last;
    {
        int fd = open("/proc/self/as", O_RDONLY), n = 0, i;
        procfs_mapinfo *maps = NULL;
        u64 sum = 0;
        if (fd >= 0 && devctl(fd, DCMD_PROC_MAPINFO, NULL, 0, &n) == EOK && n > 0) {
            maps = (procfs_mapinfo *)malloc(sizeof(*maps) * (size_t)(n + 64));
            if (maps && devctl(fd, DCMD_PROC_MAPINFO, maps, (int)(sizeof(*maps) * (size_t)(n + 64)), &n) == EOK) {
                for (i = 0; i < n; i++)
                    if ((maps[i].flags & MAP_PRIVATE) && (maps[i].flags & PROT_WRITE) && !(maps[i].flags & MAP_LAZY)) sum += maps[i].size;
            }
            free(maps);
        }
        if (fd >= 0) close(fd);
        if (sum) last = sum;
        at = now;
    }
    mg_atomic_xchg(&busy, 0);
    return last;
}
#endif

u64 mg_mem_limit(void)
{
#if defined(__QNXNTO__)
    if (!g_limit) return qnx_physical();
#endif
    return g_limit ? g_limit() : 0;
}

u64 mg_mem_usage(void)
{
#if defined(__QNXNTO__)
    if (!g_usage) return qnx_usage();
#endif
    return g_usage ? g_usage() : 0;
}

/* Not known here (the tests run on whatever machine), but through a test's probe -- and on QNX, the phone's. */
static u64 (*g_available_probe)(void);
void mg_mem_set_available_probe(u64 (*available)(void)) { g_available_probe = available; }
u64 mg_mem_available(void)
{
#if defined(__QNXNTO__)
    if (!g_available_probe) return qnx_available();
#endif
    return g_available_probe ? g_available_probe() : 0;
}

u64 mg_mem_physical(void)
{
#if defined(__QNXNTO__)
    return qnx_physical();
#else
    return 0;
#endif
}

/* (Linux overcommits: no commit charge of the process's to say.) */
bool mg_mem_commit_charge(u64 *private_bytes, u64 *shared_bytes)
{
    (void)private_bytes;
    (void)shared_bytes;
    return false;
}

bool mg_mem_commit_peak(u64 *peak_bytes)
{
    (void)peak_bytes;
    return false;
}

u64 mg_mem_page_faults(void)
{
    struct rusage u;
    return getrusage(RUSAGE_SELF, &u) == 0 ? (u64)u.ru_minflt + (u64)u.ru_majflt : 0;
}

/* --------------------------------------------------------------- threads */

struct mg_thread {
    pthread_t t;
    mg_thread_fn fn;
    void *arg;
    /*
     * Stopped for the collector (mg_thread_suspend): its registers as the signal found them, whether it may go on, and
     * whether its handler is in its wait (1 from the registers' saving until it leaves the wait).
     */
    mg_thread_regs regs;
    volatile i32 go_on, stopped;
    /*
     * For the processor's profile (mg_thread_each): its name, its place in the list of the threads mg_thread_start started,
     * how deep it is in the layer's waits now (written by the thread alone), and the profile's word.
     */
    char name[24];
    mg_thread *list_prev, *list_next;
    bool listed;
    volatile i32 waits;
    void *volatile note;
    /* The waits it came out of (mg_thread_wakes): written by the thread alone. */
    volatile i32 wakes;
    /* What it waits on (mg_thread_wait_of), as its latest wait began, and what it said of its next wait (mg_thread_wait_say). */
    volatile i32 wait_kind;
    const char *volatile wait_what;
    volatile bool wait_said;
    const void *volatile wait_on, *volatile wait_caller;
    const mg_thread *volatile wait_holder;
    const char *wait_say;
    /* What held it up (mg_thread_held_up): its time in the layer's waits (the outermost), the stops other threads made of
       it; and those keeping it from ending (mg_thread_hold). */
    u64 wait_from;
    volatile u64 waited_ns;
    volatile i32 stops;
    volatile u64 stop_from, stopped_ns;
    volatile i32 users;
    /* Its level as last asked (mg_thread_set_priority). */
    volatile i32 level;
};

static MG_THREAD_LOCAL mg_thread *t_current;

/*
 * The calling thread waits in one of the layer's waits from here to WAIT_END (mg_thread_waiting): nothing for a thread not
 * ours. WAIT_BEGIN_ON says what it waits on (mg_thread_wait_of), as mg_host_win32.c's.
 */
#define WAIT_BEGIN_ON(kind, name, on, holder)                                   \
    mg_thread *const waiter_ = t_current;                                       \
    if (waiter_) {                                                              \
        waiter_->wait_kind = (kind);                                            \
        waiter_->wait_what = waiter_->wait_say ? waiter_->wait_say : (name);    \
        waiter_->wait_said = waiter_->wait_say != NULL;                         \
        waiter_->wait_say = NULL;                                               \
        waiter_->wait_on = (on);                                                \
        waiter_->wait_caller = __builtin_return_address(0);                     \
        waiter_->wait_holder = (holder);                                        \
        if (waiter_->waits++ == 0) waiter_->wait_from = mg_time_monotonic_ns(); \
    }
#define WAIT_END()                     \
    if (waiter_ && --waiter_->waits == 0) waiter_->waited_ns += mg_time_monotonic_ns() - waiter_->wait_from, waiter_->wakes++

static void (*volatile g_end_hook)(void);
void mg_thread_set_end_hook(void (*fn)(void)) { g_end_hook = fn; }

/* The threads mg_thread_start started that run now (mg_thread_each): joined as each starts, left as it ends. */
static pthread_rwlock_t g_list_lock = PTHREAD_RWLOCK_INITIALIZER;
static mg_thread *g_list;
static void (*volatile g_leave_hook)(mg_thread *t);

void mg_thread_set_leave_hook(void (*fn)(mg_thread *t)) { g_leave_hook = fn; }

static void list_join(mg_thread *t)
{
    pthread_rwlock_wrlock(&g_list_lock);
    t->list_prev = NULL;
    t->list_next = g_list;
    if (g_list) g_list->list_prev = t;
    g_list = t;
    t->listed = true;
    pthread_rwlock_unlock(&g_list_lock);
}

static void list_leave(mg_thread *t)
{
    void (*hook)(mg_thread *) = g_leave_hook;
    if (!t || !t->listed) return;
    if (hook) hook(t);
    pthread_rwlock_wrlock(&g_list_lock);
    if (t->list_prev) t->list_prev->list_next = t->list_next;
    else g_list = t->list_next;
    if (t->list_next) t->list_next->list_prev = t->list_prev;
    t->listed = false;
    pthread_rwlock_unlock(&g_list_lock);
}

void mg_thread_each(void (*fn)(mg_thread *t, void *user), void *user)
{
    mg_thread *t;
    pthread_rwlock_rdlock(&g_list_lock);
    for (t = g_list; t; t = t->list_next) fn(t, user);
    pthread_rwlock_unlock(&g_list_lock);
}

const char *mg_thread_name(const mg_thread *t) { return t ? t->name : ""; }
bool mg_thread_waiting(const mg_thread *t) { return t && t->waits > 0; }

bool mg_thread_wait_of(const mg_thread *t, mg_thread_wait *w)
{
    memset(w, 0, sizeof(*w));
    if (!t || t->waits <= 0) return false;
    w->kind = (int)t->wait_kind;
    w->what = t->wait_what;
    w->said = t->wait_said;
    w->on = t->wait_on;
    w->from = t->wait_caller;
    w->holder = t->wait_holder;
    return true;
}

void mg_thread_wait_say(const char *what)
{
    if (t_current) t_current->wait_say = what;
}

bool mg_thread_name_if_live(const mg_thread *t, char *out, size_t cap)
{
    mg_thread *x;
    bool found = false;
    if (!cap) return false;
    out[0] = 0;
    if (!t) return false;
    pthread_rwlock_rdlock(&g_list_lock);
    for (x = g_list; x && x != t; x = x->list_next) {}
    if (x) {
        mg_strlcpy(out, x->name, cap);
        found = true;
    }
    pthread_rwlock_unlock(&g_list_lock);
    return found;
}
void *volatile *mg_thread_note(mg_thread *t) { return &t->note; }

/* (The thread, ending, waits for its holders before its record can go: thread_main.) */
bool mg_thread_hold(mg_thread *t)
{
    if (!t) return false;
    mg_atomic_add(&t->users, 1);
    return true;
}
void mg_thread_let_go(mg_thread *t)
{
    if (t) mg_atomic_add(&t->users, -1);
}

void mg_thread_held_up(mg_thread *t, u64 *waited_ns, u32 *stops, u64 *stopped_ns)
{
    if (!t) t = t_current;
    *waited_ns = t ? t->waited_ns : 0;
    *stops = t ? (u32)t->stops : 0;
    *stopped_ns = t ? t->stopped_ns : 0;
}

static void *thread_main(void *p)
{
    mg_thread *t = (mg_thread *)p;
    t_current = t;
    list_join(t);
    t->fn(t->arg);
    if (g_end_hook) g_end_hook();
#ifdef MG_WP81
    mg_looper_thread_end();
#endif
    list_leave(t);
    while (mg_atomic_cas(&t->users, 0, 0) != 0) sched_yield();
    return NULL;
}

void mg_thread_runs_app_code(void) { }
#if defined(__QNXNTO__)
/*
 * QNX's scheduler is strict, as Windows' is: a ready thread runs before every one of a lower priority, and threads of one
 * priority take the processor in turn, 4 ms each. Every thread of an app ran at the process's priority (10), and nothing an
 * app asked was done: the Play Store's main thread, among 150 threads at that priority, waited for a turn after each call
 * that blocked -- a stat of one of its files took 4 to 50 ms where the host's own costs 0.6, 466 of them 17 s in 10 s on
 * the BlackBerry Leap. So a level above normal is that many priorities above the process's (the app's UI thread, its render
 * thread, its audio). One below normal is the process's still: below it, a thread is never run while those above it keep
 * both processors busy -- not as Linux's nice values, which give each a share -- and the layer has spins (a Java object's
 * thin lock, a guest's FILE) that wait for a thread to go on. A thread mg_thread_start starts runs at the process's
 * priority, not its creator's (QNX's threads inherit it). The flag no-thread-priorities: none of it (mg_run.c).
 */
static int g_prio_base = 10;
static bool g_prio_off;

__attribute__((constructor)) static void prio_base_init(void)
{
    struct sched_param p;
    int policy;
    if (pthread_getschedparam(pthread_self(), &policy, &p) == 0) g_prio_base = p.sched_priority;
}

bool mg_thread_set_priority(mg_thread *t, int level)
{
    struct sched_param p;
    int policy, want;
    pthread_t pt = t ? t->t : pthread_self();
    if (level < -2) level = -2;
    if (level > 3) level = 3;
    if (t) t->level = level;
    else if (t_current) t_current->level = level;
    if (g_prio_off) return false;
    want = g_prio_base + (level > 0 ? level : 0);
    if (pthread_getschedparam(pt, &policy, &p) != 0) return false;
    if (p.sched_priority == want) return true;
    p.sched_priority = want;
    return pthread_setschedparam(pt, policy, &p) == 0;
}

void mg_thread_priorities_off(void) { g_prio_off = true; }

int mg_thread_lift_begin(void)
{
    struct sched_param p;
    int policy, was;
    if (g_prio_off || pthread_getschedparam(pthread_self(), &policy, &p) != 0 || p.sched_priority > g_prio_base) return -1;
    was = p.sched_priority;
    p.sched_priority = g_prio_base + 1;
    return pthread_setschedparam(pthread_self(), policy, &p) == 0 ? was : -1;
}

void mg_thread_lift_end(int was)
{
    struct sched_param p;
    int policy;
    if (was < 0 || pthread_getschedparam(pthread_self(), &policy, &p) != 0) return;
    p.sched_priority = was;
    pthread_setschedparam(pthread_self(), policy, &p);
}
#else
bool mg_thread_set_priority(mg_thread *t, int level)
{
    (void)t;
    (void)level;
    return false;
}
void mg_thread_priorities_off(void) { }
int mg_thread_lift_begin(void) { return -1; }
void mg_thread_lift_end(int was) { (void)was; }
#endif
void mg_thread_watch_starved(u64 after_ns) { (void)after_ns; }
void mg_thread_set_app(mg_thread *t) { (void)t; }
int mg_thread_priority(mg_thread *t, u32 *lifts)
{
    mg_thread *of = t ? t : t_current;
    if (lifts) *lifts = 0;
    return of ? of->level : 0;
}
bool mg_thread_ran_by_priority(u64 ran[MG_PRIO_RAN])
{
    memset(ran, 0, sizeof(u64) * MG_PRIO_RAN);
    return false;
}
/* (Linux's scheduler gives a thread of a higher nice value a share of the processor: a lock's holder is never kept from it.) */
u32 mg_thread_lock_lifts(void) { return 0; }
bool mg_machine_cpu_ns(u64 *idle, u64 *all)
{
    *idle = *all = 0;
    return false;
}

bool mg_thread_prefer_fast_cores(mg_thread *t, bool on)
{
    (void)t;
    (void)on;
    return false;
}

bool mg_host_has_fast_cores(void) { return false; }
bool mg_host_fast_cores_hard(void) { return false; }

int mg_host_unwind(const mg_thread_regs *regs, const void *stack, mg_addr at, size_t len, mg_addr *out, int max)
{
    (void)regs;
    (void)stack;
    (void)at;
    (void)len;
    (void)out;
    (void)max;
    return 0;
}

u64 mg_thread_cpu_ns(mg_thread *t)
{
    clockid_t c = CLOCK_THREAD_CPUTIME_ID;
    struct timespec ts;
    if (t && pthread_getcpuclockid(t->t, &c) != 0) return 0;
    if (clock_gettime(c, &ts) != 0) return 0;
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

u64 mg_process_cpu_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return 0;
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

u64 mg_thread_cycles(mg_thread *t) { return mg_thread_cpu_ns(t); }
u32 mg_thread_wakes(mg_thread *t) { return t ? (u32)t->wakes : 0; }

/* (A thread's clock here is user and kernel time together.) */
bool mg_thread_cpu_parts(mg_thread *t, u64 *user, u64 *kernel)
{
    *user = mg_thread_cpu_ns(t);
    *kernel = 0;
    return false;
}

mg_thread *mg_thread_current(void)
{
    if (!t_current) {
        t_current = (mg_thread *)mg_alloc(sizeof(*t_current));
        t_current->t = pthread_self();
    }
    return t_current;
}

/* A signal of the host's own carries the interruption; its handler looks at where the thread was. */
#define INTERRUPT_SIGNAL (SIGRTMIN + 6)
static void (*g_interrupt_fn)(void);
static bool (*g_interrupt_in_guest)(mg_addr pc);

static volatile i32 g_interrupts_asked, g_interrupts_done;
/* The patcher's word for a register (mg_guest_scratch_where, below with the guest thread pointer), which on_interrupt keeps. */
#if defined(MG_HOST_ANDROID)
/* (On an Android device the three words are pthread keys' values, found by mg_android_slots_init: mg_host_android.h.) */
static mg_addr g_no_word;
static inline mg_addr *android_word(int slot)
{
    uintptr_t *w = mg_android_slot(slot);
    return w ? (mg_addr *)w : &g_no_word;
}
#define g_guest_scratch (*android_word(MG_ANDROID_SLOT_SCRATCH))
#else
static __thread mg_addr g_guest_scratch __attribute__((tls_model("initial-exec")));
#endif

void mg_thread_interrupt_report(char *out, size_t size)
{
    snprintf(out, size, "%d asked for, %d found the thread in guest code", (int)g_interrupts_asked, (int)g_interrupts_done);
}

/*
 * QNX keeps neither the VFP/NEON registers (d0-d31) nor FPSCR of a thread across a signal handler: what the handler's own code
 * leaves in them is what the interrupted code finds when it goes on (probe/neonprobe.c on the BlackBerry Leap: q0-q15 set to
 * zero in a handler were zero after it). A memcpy that had loaded a few q registers and faulted on the next load -- a page of
 * a library's text not filled yet (ld/mg_ld_text.c), filled by on_signal, whose code uses NEON (memset, memcpy, pread) --
 * stored garbage: Chromium's WebView read zeros in the text of its own SkSL modules, "Unable to load module sksl_shared", at
 * every page it drew, and Google's sign-in page ended Play Store. Every handler of the layer's on QNX keeps them, as Linux's
 * and Windows' kernels do (the collector's stop and the interruptions come at any instruction too).
 */
#if defined(__QNXNTO__) && defined(__arm__)
typedef struct vfp_regs {
    u64 d[32];
    u32 fpscr;
} vfp_regs;
#define VFP_KEEP(v)                                                                                       \
    do {                                                                                                  \
        u64 *p_ = (v)->d;                                                                                 \
        u32 f_;                                                                                           \
        __asm__ volatile(".fpu neon\n\tvstmia %0!, {d0-d15}\n\tvstmia %0!, {d16-d31}" : "+r"(p_) : : "memory");      \
        __asm__ volatile("vmrs %0, fpscr" : "=r"(f_));                                                    \
        (v)->fpscr = f_;                                                                                  \
    } while (0)
#define VFP_BACK(v)                                                                                       \
    do {                                                                                                  \
        const u64 *p_ = (v)->d;                                                                           \
        __asm__ volatile("vmsr fpscr, %0" : : "r"((v)->fpscr));                                           \
        __asm__ volatile(".fpu neon\n\tvldmia %0!, {d0-d15}\n\tvldmia %0!, {d16-d31}" : "+r"(p_) : : "memory");      \
    } while (0)
#define VFP_KEPT_HANDLER(name)                                                                            \
    static void name##_body(int sig, siginfo_t *si, void *ctx);                                          \
    static void name(int sig, siginfo_t *si, void *ctx)                                                   \
    {                                                                                                     \
        vfp_regs v_;                                                                                      \
        VFP_KEEP(&v_);                                                                                    \
        name##_body(sig, si, ctx);                                                                        \
        VFP_BACK(&v_);                                                                                    \
    }
#define VFP_BODY(name) name##_body
#else
#define VFP_KEPT_HANDLER(name)
#define VFP_BODY(name) name
#endif

VFP_KEPT_HANDLER(on_interrupt)
static void VFP_BODY(on_interrupt)(int sig, siginfo_t *si, void *ctx)
{
    int saved = errno;
    (void)sig; (void)si;
    /* (Where the thread was, in each processor's own context: the handler runs on its stack, below what it held.) */
#if defined(__QNXNTO__) && defined(__arm__)
    mg_addr pc = (mg_addr)(((ucontext_t *)ctx)->uc_mcontext.cpu.gpr[ARM_REG_PC] & ~1u);
#elif defined(__arm__)
    mg_addr pc = (mg_addr)(((ucontext_t *)ctx)->uc_mcontext.arm_pc & ~1u);
#elif defined(__x86_64__)
    mg_addr pc = (mg_addr)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP];
#elif defined(__i386__)
    mg_addr pc = (mg_addr)((ucontext_t *)ctx)->uc_mcontext.gregs[REG_EIP];
#elif defined(__aarch64__)
    mg_addr pc = (mg_addr)((ucontext_t *)ctx)->uc_mcontext.pc;
#else
    mg_addr pc = 0;
    (void)ctx;
#endif
    if (pc && g_interrupt_fn && g_interrupt_in_guest && g_interrupt_in_guest(pc)) {
        /* (The patcher's word for a register: the thread may have been in the middle of a piece of island that keeps one
           there, and what runs here may use the word too.) */
        mg_addr scratch = g_guest_scratch;
        mg_atomic_add(&g_interrupts_done, 1);
        g_interrupt_fn();
        g_guest_scratch = scratch;
    }
    errno = saved;
}

void mg_thread_set_interrupt(void (*fn)(void), bool (*in_guest_code)(mg_addr pc))
{
    struct sigaction sa;
    g_interrupt_fn = fn;
    g_interrupt_in_guest = in_guest_code;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_interrupt;
    /* NODEFER: `fn` may wait (a handler that parks its thread), and another interruption has to get through meanwhile. */
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(INTERRUPT_SIGNAL, &sa, NULL);
}

/*
 * Stopping a thread for the collector: a signal whose handler saves the registers the thread was stopped with, says so in
 * the thread's own flag, and waits for the other signal (sigsuspend, which a handler may call) until it is told to go on,
 * and clears the flag as it goes on: mg_thread_resume returns only once the handler has left its wait, so that the next
 * mg_thread_suspend cannot find it still there. A flag of each thread's (they were two semaphores for all) lets the
 * collector's helpers stop and resume several threads at once.
 */
#define SUSPEND_SIGNAL (SIGRTMIN + 7)
#define RESUME_SIGNAL (SIGRTMIN + 8)
static pthread_once_t g_suspend_once = PTHREAD_ONCE_INIT;

static void on_resume(int sig) { (void)sig; }

VFP_KEPT_HANDLER(on_suspend)
static void VFP_BODY(on_suspend)(int sig, siginfo_t *si, void *ctx)
{
    int saved = errno;
    mg_thread *t = t_current;
    sigset_t wait_for;
    (void)sig; (void)si;
    if (!t) {
        errno = saved;
        return;
    }
#if defined(__QNXNTO__) && defined(__arm__)
    {
        /* QNX ARM: r0..r15 in cpu.gpr[], the status word in cpu.spsr (arm/context.h). */
        const ARM_CPU_REGISTERS *g = &((ucontext_t *)ctx)->uc_mcontext.cpu;
        int i;
        t->regs.sp = g->gpr[ARM_REG_SP];
        t->regs.pc = g->gpr[ARM_REG_PC];
        t->regs.flags = (u32)g->spsr;
        for (i = 0; i < 14; i++) t->regs.r[i] = g->gpr[i]; /* r0..r12 and lr (r13 in r's order) */
        t->regs.r[13] = g->gpr[ARM_REG_LR];
        t->regs.n = 14;
    }
#elif defined(__arm__)
    {
        const mcontext_t *m = &((ucontext_t *)ctx)->uc_mcontext;
        t->regs.sp = m->arm_sp;
        t->regs.pc = m->arm_pc;
        t->regs.flags = (u32)m->arm_cpsr;
        t->regs.r[0] = m->arm_r0; t->regs.r[1] = m->arm_r1; t->regs.r[2] = m->arm_r2; t->regs.r[3] = m->arm_r3; t->regs.r[4] = m->arm_r4;
        t->regs.r[5] = m->arm_r5; t->regs.r[6] = m->arm_r6; t->regs.r[7] = m->arm_r7; t->regs.r[8] = m->arm_r8; t->regs.r[9] = m->arm_r9;
        t->regs.r[10] = m->arm_r10; t->regs.r[11] = m->arm_fp; t->regs.r[12] = m->arm_ip; t->regs.r[13] = m->arm_lr;
        t->regs.n = 14;
    }
#elif defined(__x86_64__)
    {
        const greg_t *g = ((ucontext_t *)ctx)->uc_mcontext.gregs;
        static const int which[] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13,
                                     REG_R14, REG_R15 };
        int i;
        t->regs.sp = (mg_addr)g[REG_RSP];
        t->regs.pc = (mg_addr)g[REG_RIP];
        t->regs.flags = (u32)g[REG_EFL];
        for (i = 0; i < (int)MG_COUNT(which); i++) t->regs.r[i] = (mg_addr)g[which[i]];
        t->regs.n = (int)MG_COUNT(which);
    }
#elif defined(__aarch64__)
    {
        /* (x0..x28, fp and lr: regs[] of the kernel's sigcontext, bionic's and glibc's alike.) */
        const mcontext_t *m = &((ucontext_t *)ctx)->uc_mcontext;
        int i;
        t->regs.sp = (mg_addr)m->sp;
        t->regs.pc = (mg_addr)m->pc;
        t->regs.flags = (u32)m->pstate;
        for (i = 0; i < 31; i++) t->regs.r[i] = (mg_addr)m->regs[i];
        t->regs.n = 31;
    }
#else
    (void)ctx;
    t->regs.n = 0;
    t->regs.sp = (mg_addr)&wait_for;
#endif
#if defined(__BIONIC__) && !defined(__LP64__)
    /*
     * 32-bit bionic (before API 28, which has sigset64_t): sigset_t is 32 bits, and these real-time signals are past it
     * (bionic's SIGRTMIN is 35). sigfillset in the handler's mask does not hold RESUME_SIGNAL back, which can then come
     * between the test of go_on and sigsuspend and be lost, the thread waiting for ever and its resumer with it (the
     * ARM-state suspension test hung so under qemu-arm, MG_HOST_ANDROID). The wait is the flag's own instead: a futex on
     * go_on, a millisecond at a time, which a resume's signal also ends (EINTR). (bionic's 32-bit timespec is the kernel's.)
     */
    (void)wait_for;
    mg_atomic_xchg(&t->stopped, 1);
    while (!t->go_on) {
        struct timespec ts = { 0, 1000000 };
        syscall(SYS_futex, &t->go_on, 0 /* FUTEX_WAIT */, 0, &ts, NULL, 0);
    }
    mg_atomic_xchg(&t->stopped, 0);
#else
    sigfillset(&wait_for);
    sigdelset(&wait_for, RESUME_SIGNAL);
    mg_atomic_xchg(&t->stopped, 1);
    while (!t->go_on) sigsuspend(&wait_for);
    mg_atomic_xchg(&t->stopped, 0);
#endif
    errno = saved;
}

static void suspend_setup(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_suspend;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigfillset(&sa.sa_mask);
    sigaction(SUSPEND_SIGNAL, &sa, NULL);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_resume;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(RESUME_SIGNAL, &sa, NULL);
}

/*
 * Until thread t's flag `stopped` is `want`: it has to run for that, its signal's handler. On QNX the scheduler goes by
 * priority alone, and sched_yield lets only a thread of this one's priority or higher run: a thread of a lower one, the
 * collector and its helper spinning on both of the Leap's processors, waited -- a stop of Play Store's 445 and 662 ms. So,
 * after a few turns, t is given this thread's priority while it is waited for, and this one sleeps a little between looks.
 */
static void flag_wait(mg_thread *t, int want)
{
    int spins = 0;
#if defined(__QNXNTO__)
    struct sched_param was, mine;
    int policy = 0, mine_policy;
    bool boosted = false;
#endif
    while (mg_atomic_cas(&t->stopped, want, want) != want) {
        if (++spins < 64) {
            sched_yield();
            continue;
        }
#if defined(__QNXNTO__)
        if (spins == 64 && pthread_getschedparam(t->t, &policy, &was) == 0 && pthread_getschedparam(pthread_self(), &mine_policy, &mine) == 0 &&
            was.sched_priority < mine.sched_priority) {
            struct sched_param up = was;
            up.sched_priority = mine.sched_priority;
            boosted = pthread_setschedparam(t->t, policy, &up) == 0;
        }
        {
            struct timespec ts = { 0, 50000 };
            nanosleep(&ts, NULL);
        }
#else
        sched_yield();
#endif
    }
#if defined(__QNXNTO__)
    if (boosted) pthread_setschedparam(t->t, policy, &was);
#endif
}

bool mg_thread_suspend(mg_thread *t, mg_thread_regs *out)
{
    memset(out, 0, sizeof(*out));
    if (!t || pthread_equal(t->t, pthread_self())) return false;
    u64 from;
    pthread_once(&g_suspend_once, suspend_setup);
    from = mg_time_monotonic_ns();
    t->go_on = 0;
    if (pthread_kill(t->t, SUSPEND_SIGNAL) != 0) return false;
    /* (An interlocked read: the registers were saved before the flag was set.) */
    flag_wait(t, 1);
    *out = t->regs;
    out->kernel = -1;
    t->stop_from = from;
    mg_atomic_add(&t->stops, 1);
    return true;
}

void mg_thread_resume(mg_thread *t)
{
    if (!t) return;
    if (t->stop_from) t->stopped_ns += mg_time_monotonic_ns() - t->stop_from;
    mg_atomic_xchg(&t->go_on, 1);
    if (pthread_kill(t->t, RESUME_SIGNAL) != 0) return;
    flag_wait(t, 0);
}

void mg_thread_suspend_report(char *out, size_t size) { snprintf(out, size, "registers as the signal's handler found them"); }

/* (x18 is nobody's here: mg_host.h.) */
void mg_thread_set_x18_report(void (*fn)(mg_addr pc, mg_addr x18, mg_addr teb, u32 thread, u32 stops)) { (void)fn; }

/* No hardware breakpoints here (ptrace's, another process's, are no use from inside): see mg_host.h. */
bool mg_breakpoints_available(void) { return false; }
bool mg_breakpoints_stop(void) { return false; }
bool mg_breakpoint_add(mg_addr at)
{
    (void)at;
    return false;
}
int mg_breakpoint_count(void) { return 0; }
bool mg_breakpoints_arm(mg_thread *t)
{
    (void)t;
    return true;
}
const char *mg_breakpoints_why(void) { return ""; }

/* (Whether it found the thread in guest code is not known here: true means only that it was asked.) */
bool mg_thread_interrupt(mg_thread *t)
{
    if (!t || !g_interrupt_fn) return false;
    mg_atomic_add(&g_interrupts_asked, 1);
    return pthread_kill(t->t, INTERRUPT_SIGNAL) == 0;
}

/* (The stack is not looked at here: mg_host.h. The core moves the guest's handler itself.) */
bool mg_thread_interrupt_on(mg_thread *t, mg_addr stack_lo, mg_addr stack_hi)
{
    (void)stack_lo;
    (void)stack_hi;
    return mg_thread_interrupt(t);
}

mg_thread *mg_thread_start(mg_thread_fn fn, void *arg, size_t stack_size, const char *name)
{
    mg_thread *t = (mg_thread *)mg_alloc(sizeof(*t));
    pthread_attr_t a;
    if (name) snprintf(t->name, sizeof(t->name), "%s", name);
    t->fn = fn;
    t->arg = arg;
    pthread_attr_init(&a);
    if (stack_size) pthread_attr_setstacksize(&a, stack_size < 65536 ? 65536 : stack_size);
#if defined(__QNXNTO__)
    {
        /* (At the process's priority, whatever its creator's is now: mg_thread_set_priority.) */
        struct sched_param sp;
        int policy;
        if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0 && sp.sched_priority != g_prio_base) {
            sp.sched_priority = g_prio_base;
            pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
            pthread_attr_setschedpolicy(&a, policy);
            pthread_attr_setschedparam(&a, &sp);
        }
    }
#endif
    if (pthread_create(&t->t, &a, thread_main, t) != 0) {
        pthread_attr_destroy(&a);
        free(t);
        return NULL;
    }
    pthread_attr_destroy(&a);
    return t;
}

void mg_thread_join(mg_thread *t)
{
    WAIT_BEGIN_ON(MG_WAIT_JOIN, NULL, t, t);
    pthread_join(t->t, NULL);
    WAIT_END();
    free(t);
}

void mg_thread_detach(mg_thread *t)
{
    /* The thread's main still reads t; it is small and lives as long as the process. */
    pthread_detach(t->t);
}

void mg_thread_exit(void)
{
    if (g_end_hook) g_end_hook();
#ifdef MG_WP81
    mg_looper_thread_end();
#endif
    list_leave(t_current);
    pthread_exit(NULL);
}
#if defined(__QNXNTO__)
u32 mg_thread_self_id(void) { return (u32)gettid(); }
#else
u32 mg_thread_self_id(void) { return (u32)syscall(SYS_gettid); }
#endif
u32 mg_thread_id(const mg_thread *t) { (void)t; return 0; }

int mg_thread_snapshot_id(u32 id, mg_thread_regs *regs, mg_addr *words, int max_words)
{
    (void)id;
    (void)words;
    (void)max_words;
    memset(regs, 0, sizeof(*regs));
    return -1;
}
void mg_thread_yield(void) { sched_yield(); }

void mg_host_timer_fine(bool want) { (void)want; }

void mg_sleep_ns(u64 ns)
{
    struct timespec ts;
    WAIT_BEGIN_ON(MG_WAIT_SLEEP, NULL, NULL, NULL);
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
    WAIT_END();
}

int mg_cpu_current(void)
{
#if defined(__QNXNTO__)
    /* (No sched_getcpu on QNX: the CPU page of the processor the thread runs on says which it is.) */
    const int cpu = (int)_cpupage_ptr->cpu;
#else
    const int cpu = sched_getcpu();
#endif
    return cpu > 0 ? cpu : 0;
}

int mg_cpu_count(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

#if defined(__QNXNTO__) && defined(__arm__)
/* QNX has no getauxval; BB10 SoCs are Krait/Cortex-A (MSM8960 etc.), which have Thumb hardware divide (SDIV/UDIV). */
bool mg_cpu_arm_divide(void) { return true; }
#elif defined(__arm__)
#include <sys/auxv.h>
/* HWCAP_IDIVT, which qemu-arm sets as the processor it plays has it: not for -cpu cortex-a9, a Surface RT's. */
bool mg_cpu_arm_divide(void) { return (getauxval(AT_HWCAP) & (1ul << 18)) != 0; }
#endif

void mg_lock_init(mg_lock *l) { pthread_mutex_init(&l->m, NULL); }

/* (A lock another thread holds is a wait, mg_thread_waiting; who takes it is written down, `owner`, the holder a wait names.) */
void mg_lock_acquire(mg_lock *l)
{
    if (pthread_mutex_trylock(&l->m) != 0) {
        WAIT_BEGIN_ON(MG_WAIT_LOCK, l->name, l, l->owner);
        pthread_mutex_lock(&l->m);
        WAIT_END();
    }
    l->owner = t_current;
}
bool mg_lock_try(mg_lock *l)
{
    if (pthread_mutex_trylock(&l->m) != 0) return false;
    l->owner = t_current;
    return true;
}
void mg_lock_release(mg_lock *l) { pthread_mutex_unlock(&l->m); }

void mg_cond_init(mg_cond *c)
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
#if defined(MG_HOST_ANDROID)
    c->monotonic = mg_android_condattr_monotonic(&a);
#else
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    c->monotonic = true;
#endif
    pthread_cond_init(&c->c, &a);
    pthread_condattr_destroy(&a);
}

void mg_cond_wait(mg_cond *c, mg_lock *l)
{
    WAIT_BEGIN_ON(MG_WAIT_COND, l->name, c, NULL);
    pthread_cond_wait(&c->c, &l->m);
    WAIT_END();
    l->owner = t_current;
}

bool mg_cond_wait_ns(mg_cond *c, mg_lock *l, u64 ns)
{
    /* A statically initialised condition waits on the realtime clock; one made by mg_cond_init on the monotonic one. */
    struct timespec ts;
    int r;
    WAIT_BEGIN_ON(MG_WAIT_COND, l->name, c, NULL);
    clock_gettime(c->monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ns / 1000000000ull);
    ts.tv_nsec += (long)(ns % 1000000000ull);
    if (ts.tv_nsec >= 1000000000l) { ts.tv_nsec -= 1000000000l; ts.tv_sec++; }
#if defined(MG_HOST_ANDROID)
    r = mg_android_cond_timedwait(&c->c, &l->m, &ts, c->monotonic);
#else
    r = pthread_cond_timedwait(&c->c, &l->m, &ts);
#endif
    WAIT_END();
    l->owner = t_current;
    return r == 0;
}

void mg_cond_signal(mg_cond *c) { pthread_cond_signal(&c->c); }
void mg_cond_broadcast(mg_cond *c) { pthread_cond_broadcast(&c->c); }

i32 mg_atomic_cas(volatile i32 *p, i32 expect, i32 value) { return __sync_val_compare_and_swap(p, expect, value); }
i32 mg_atomic_add(volatile i32 *p, i32 delta) { return __sync_add_and_fetch(p, delta); }
i32 mg_atomic_xchg(volatile i32 *p, i32 value) { return __atomic_exchange_n(p, value, __ATOMIC_SEQ_CST); }
void *mg_atomic_cas_ptr(void *volatile *p, void *expect, void *value) { return __sync_val_compare_and_swap(p, expect, value); }
i64 mg_atomic_cas64(volatile i64 *p, i64 expect, i64 value) { return __sync_val_compare_and_swap(p, expect, value); }

/*
 * SYS_futex takes the kernel's timespec of two longs (on 32-bit ARM its old one, seconds in 32 bits), not the C library's
 * struct timespec: where that has 64-bit seconds on 32-bit ARM (_TIME_BITS=64, which Ubuntu's armhf compiler defines by
 * default), the kernel read the low half of the seconds as the seconds and the high half as the nanoseconds, and every
 * wait shorter than a second ended at once. The seconds are kept to 31 bits.
 */
#if defined(__QNXNTO__)
/*
 * QNX has no futex syscall. A fixed table of 64 buckets, each a mutex and a monotonic-clock condition, stands in: the
 * address is hashed to a bucket, the wait checks *addr under the bucket lock and sleeps on its condition, and the wake
 * broadcasts the bucket. Several addresses share a bucket, so a wake can touch unrelated waiters -- a spurious wake, which
 * the contract allows (the caller rechecks *addr). Correct, if not as sharp as a per-address kernel futex.
 */
#define FUTEX_BUCKETS 64
static struct {
    pthread_mutex_t m;
    pthread_cond_t c;
} g_futex[FUTEX_BUCKETS];
static pthread_once_t g_futex_once = PTHREAD_ONCE_INIT;

static void futex_setup(void)
{
    pthread_condattr_t a;
    int i;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    for (i = 0; i < FUTEX_BUCKETS; i++) {
        pthread_mutex_init(&g_futex[i].m, NULL);
        pthread_cond_init(&g_futex[i].c, &a);
    }
    pthread_condattr_destroy(&a);
}

bool mg_futex_wait(volatile i32 *addr, i32 expect, u64 timeout_ns)
{
    unsigned b;
    bool timed_out = false;
    pthread_once(&g_futex_once, futex_setup);
    b = (unsigned)(((uintptr_t)addr >> 2) & (FUTEX_BUCKETS - 1));
    pthread_mutex_lock(&g_futex[b].m);
    /* Contract (mg_host.h): return false ONLY when the timeout ran out; true on
     * a value mismatch (no wait), a wake, or spuriously. */
    if (*addr == expect) {
        if (timeout_ns == 0 || timeout_ns == (u64)-1) {
            pthread_cond_wait(&g_futex[b].c, &g_futex[b].m);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += (time_t)(timeout_ns / 1000000000ull);
            ts.tv_nsec += (long)(timeout_ns % 1000000000ull);
            if (ts.tv_nsec >= 1000000000l) { ts.tv_nsec -= 1000000000l; ts.tv_sec++; }
            timed_out = (pthread_cond_timedwait(&g_futex[b].c, &g_futex[b].m, &ts) == ETIMEDOUT);
        }
    }
    pthread_mutex_unlock(&g_futex[b].m);
    return !timed_out;
}

void mg_futex_wake(volatile i32 *addr, bool all)
{
    unsigned b;
    (void)all; /* the bucket is broadcast either way; a shared bucket cannot wake exactly one address */
    pthread_once(&g_futex_once, futex_setup);
    b = (unsigned)(((uintptr_t)addr >> 2) & (FUTEX_BUCKETS - 1));
    pthread_mutex_lock(&g_futex[b].m);
    pthread_cond_broadcast(&g_futex[b].c);
    pthread_mutex_unlock(&g_futex[b].m);
}
#else
bool mg_futex_wait(volatile i32 *addr, i32 expect, u64 timeout_ns)
{
    struct { long tv_sec, tv_nsec; } ts;
    u64 sec = timeout_ns / 1000000000ull;
    long r;
    int err;
    WAIT_BEGIN_ON(MG_WAIT_FUTEX, NULL, (const void *)addr, NULL);
    ts.tv_sec = (long)(sec > 0x7FFFFFFFull ? 0x7FFFFFFFull : sec);
    ts.tv_nsec = (long)(timeout_ns % 1000000000ull);
    r = syscall(SYS_futex, addr, 0 /* FUTEX_WAIT */, expect, timeout_ns ? &ts : NULL, NULL, 0);
    err = errno;
    WAIT_END();
    return !(r < 0 && err == ETIMEDOUT);
}

void mg_futex_wake(volatile i32 *addr, bool all)
{
    syscall(SYS_futex, addr, 1 /* FUTEX_WAKE */, all ? 0x7FFFFFFF : 1, NULL, NULL, 0);
}
#endif

/*
 * A stack for the thread's faults, of their own (sigaltstack), which the fault handler is taken on (SA_ONSTACK,
 * mg_fault_set_handler). On the thread's own stack the kernel lays the handler's frame below the stack pointer: a fault
 * at the first touch of a page of that stack which is not there -- a goroutine's stack is a piece of Go's heap, whose free
 * pages Go's runtime gives back with madvise (bionic/mg_libc_mem.c) -- has the frame due on that same page, which the
 * kernel cannot write, and the process ended at once, with no word of the core's (exit 139: a Go library's 1000
 * goroutines with 64 KB frames, in 3 of 10 runs). Its lowest page is a guard; it goes with the thread (the key's
 * destructor), or stays with the first one.
 */
#if defined(__QNXNTO__)
/*
 * QNX: SA_ONSTACK is not supported by this libc (signal.h marks it "not supported yet") and sigaltstack has no working
 * symbol, so there is no alternate fault stack. Fault handlers run on the thread's own stack, which is how guard-page
 * SIGSEGV delivery and resume were proven on the device (probe/mg_probe.c). fault_stack_take is a no-op here.
 */
static void fault_stack_take(void) { }
#else
enum { FAULT_STACK = 128 * 1024, FAULT_STACK_GUARD = 4096 };
static pthread_key_t g_fault_stack_key;
static pthread_once_t g_fault_stack_once = PTHREAD_ONCE_INIT;
static __thread bool t_fault_stack;

static void fault_stack_gone(void *base)
{
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);
    munmap(base, FAULT_STACK_GUARD + FAULT_STACK);
}

static void fault_stack_key(void) { pthread_key_create(&g_fault_stack_key, fault_stack_gone); }

static void fault_stack_take(void)
{
    stack_t ss;
    u8 *base;
    if (t_fault_stack) return;
    t_fault_stack = true;
    pthread_once(&g_fault_stack_once, fault_stack_key);
    base = (u8 *)mmap(NULL, FAULT_STACK_GUARD + FAULT_STACK, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MG_RESERVE_EXTRA, -1, 0);
    if (base == (u8 *)MAP_FAILED) return;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = base + FAULT_STACK_GUARD;
    ss.ss_size = FAULT_STACK;
    if (mprotect(ss.ss_sp, FAULT_STACK, PROT_READ | PROT_WRITE) != 0 || sigaltstack(&ss, NULL) != 0) {
        munmap(base, FAULT_STACK_GUARD + FAULT_STACK);
        return;
    }
    pthread_setspecific(g_fault_stack_key, base);
}
#endif

/* A thread's stack is all there from the start here (and the first thread's grows wherever it is touched); its faults get a stack of their own. */
void mg_thread_whole_stack(void) { fault_stack_take(); }

/* Nothing of the host's own goes by a thread's stack limits here. */
void mg_thread_stack_limits(void *lo, void *hi, void **was_lo, void **was_hi)
{
    (void)lo;
    (void)hi;
    if (was_lo) *was_lo = NULL;
    if (was_hi) *was_hi = NULL;
}

/* A stack of the core's the thread runs on (mg_host.h): what mg_thread_stack_bounds says while it is told, NULL for none. */
static __thread void *t_told_lo, *t_told_hi;

bool mg_thread_stack_can_tell(void) { return true; }

void mg_thread_stack_tell(void *lo, void *limit, void *hi, mg_stack_told *was)
{
    (void)limit;
    if (was) {
        was->lo = was->limit = t_told_lo;
        was->hi = t_told_hi;
    }
    t_told_lo = lo;
    t_told_hi = hi;
}

void mg_thread_stack_untell(const mg_stack_told *was)
{
    t_told_lo = was->lo;
    t_told_hi = was->hi;
}

#if defined(__QNXNTO__)
/*
 * QNX has no pthread_getattr_np, and procfs's DCMD_PROC_TIDSTATUS answers ENOTTY on the Leap. But a thread's own struct
 * _thread_local_storage says where its stack begins (__stackaddr, its lowest address), and is itself the stack's top
 * words: the kernel puts it there (measured: the main thread's 512 KB from 0x1085e000 with the struct at 0x108dde70; a
 * pthread of 256 KB likewise). So the stack is [__stackaddr, the page above the struct).
 */
void mg_thread_stack_bounds(void **lo, void **hi)
{
    struct _thread_local_storage *t = __tls();
    uintptr_t top = (uintptr_t)(t + 1);
    *lo = *hi = NULL;
    if (t_told_hi) {
        *lo = t_told_lo;
        *hi = t_told_hi;
        return;
    }
    if (!t || !t->__stackaddr || (uintptr_t)t->__stackaddr >= top) return;
    *lo = t->__stackaddr;
    *hi = (void *)((top + MG_PAGE - 1) & ~(uintptr_t)(MG_PAGE - 1));
}
#else
void mg_thread_stack_bounds(void **lo, void **hi)
{
    pthread_attr_t a;
    void *base = NULL;
    size_t size = 0;
    *lo = *hi = NULL;
    if (t_told_hi) {
        *lo = t_told_lo;
        *hi = t_told_hi;
        return;
    }
    if (pthread_getattr_np(pthread_self(), &a) != 0) return;
    if (pthread_attr_getstack(&a, &base, &size) == 0) {
        *lo = base;
        *hi = (u8 *)base + size;
    }
    pthread_attr_destroy(&a);
}
#endif

u32 mg_tls_alloc(void)
{
    pthread_key_t k;
    if (pthread_key_create(&k, NULL) != 0) mg_fatal("out of thread-local slots");
    return (u32)k;
}
void *mg_tls_get(u32 key) { return pthread_getspecific((pthread_key_t)key); }
void mg_tls_set(u32 key, void *value) { pthread_setspecific((pthread_key_t)key, value); }

u32 mg_tls_alloc_ending(void (*end)(void *value))
{
    pthread_key_t k;
    if (pthread_key_create(&k, end) != 0) mg_fatal("out of thread-local slots");
    return (u32)k;
}
void mg_tls_set_ending(u32 key, void *value) { pthread_setspecific((pthread_key_t)key, value); }
const char *mg_heap_kind(void) { return "the C library's own heap"; }

/* ------------------------------------------------- the guest thread pointer */

/*
 * initial-exec: a fixed offset from the thread pointer in every thread, which is what the emitted load relies on. On
 * x86_64, ARM64 and x86 the stack guard has one too (mg_host.h): the patched reads of the guest's canary load it from
 * there, as they load the thread pointer from g_guest_tp.
 */
#if defined(MG_HOST_ANDROID)
#define g_guest_tp (*(void **)android_word(MG_ANDROID_SLOT_TP))
#define g_guest_guard (*android_word(MG_ANDROID_SLOT_GUARD))
#else
static __thread void *g_guest_tp __attribute__((tls_model("initial-exec")));
static __thread mg_addr g_guest_guard __attribute__((tls_model("initial-exec")));
#endif

#if defined(MG_HOST_ANDROID)
void mg_guest_tp_set(void *tp)
{
    uintptr_t *w;
    mg_android_slots_init(NULL, 0);
    /* (The thread's block made here where the words are one: this thread runs guest code from now on.) */
    w = mg_android_slot_make(MG_ANDROID_SLOT_TP);
    if (w) *w = (uintptr_t)tp;
    else g_no_word = (mg_addr)tp;
}
void *mg_guest_tp_get(void) { return g_guest_tp; }
#elif defined(__QNXNTO__) && defined(__arm__)
/*
 * QNX ARM: neither of the above is reachable from a thread register. The compiler's __thread is emulated here (a call of
 * __emutls_get_address, no fixed offset from anything), and cp15 c13 holds nothing per thread: TPIDRURW is not saved and
 * restored across a switch (measured on the Leap: a thread read another's value), TPIDRURO reads a constant. What QNX
 * keeps per thread is its struct _thread_local_storage (<sys/storage.h>), and the current one is always the first word of
 * the CPU's page (`_cpupage_ptr->tls`: one address in every thread of the process; on SMP each core's own page is mapped
 * at it, and the kernel writes the word at each switch) -- __tls() is exactly that load. pthread_getspecific(key) is then
 * `tls->__keydata[key]` (libc's own, disassembled: with key < tls->__numkeys). So the guest's thread pointer is kept as
 * a pthread key's value, and a patched read is three loads from a fixed address: cpupage -> tls -> __keydata -> [key].
 *
 * A thread that never set it has no array to read (or a shorter one): the patched read would fault, where on Linux it
 * reads NULL. No thread runs Android code before mg_guest_tp_set (ld/mg_tls.c), so none reads it unset.
 */
#include <stddef.h>
#include <sys/storage.h>
#include <sys/syspage.h>

static pthread_key_t g_guest_tp_key;
static volatile int g_guest_tp_keyed; /* 1 when the key was made, -1 when it could not be */
static pthread_once_t g_guest_tp_once = PTHREAD_ONCE_INIT;

static void guest_tp_key_make(void) { g_guest_tp_keyed = pthread_key_create(&g_guest_tp_key, NULL) == 0 ? 1 : -1; }

void mg_guest_tp_set(void *tp)
{
    pthread_once(&g_guest_tp_once, guest_tp_key_make);
    if (g_guest_tp_keyed > 0) pthread_setspecific(g_guest_tp_key, tp);
    g_guest_tp = tp;
}

/* (The fault handler calls this too: pthread_getspecific is the three loads above and a compare.) */
void *mg_guest_tp_get(void) { return g_guest_tp_keyed > 0 ? pthread_getspecific(g_guest_tp_key) : NULL; }

bool mg_guest_tp_chain(mg_addr *start, u32 *offsets, int *count)
{
    struct cpupage_entry *cp = _cpupage_ptr;
    struct _thread_local_storage *tls = __tls();
    pthread_once(&g_guest_tp_once, guest_tp_key_make);
    if (g_guest_tp_keyed <= 0 || !cp || (void *)cp->tls != (void *)tls) return false;
    if ((u32)g_guest_tp_key * 4 > 4095) return false;
    *start = (mg_addr)&cp->tls;
    offsets[0] = (u32)offsetof(struct _thread_local_storage, __keydata);
    offsets[1] = (u32)g_guest_tp_key * 4;
    *count = 2;
    return true;
}
#else
void mg_guest_tp_set(void *tp) { g_guest_tp = tp; }
void *mg_guest_tp_get(void) { return g_guest_tp; }
#endif

#if !defined(MG_HOST_ANDROID) && !(defined(__QNXNTO__) && defined(__arm__))
/* glibc's own thread pointer: where TLS of the initial-exec model is found from (below it on the x86s, above on ARM). */
static char *glibc_tp(void)
{
#if defined(__x86_64__)
    char *tp;
    __asm__ volatile("movq %%fs:0, %0" : "=r"(tp));
    return tp;
#elif defined(__i386__)
    char *tp;
    __asm__ volatile("movl %%gs:0, %0" : "=r"(tp));
    return tp;
#else
    return (char *)__builtin_thread_pointer();
#endif
}
#endif

#if defined(__QNXNTO__) && defined(__arm__)
/*
 * QNX ARM: no slot is reached from cp15 c13 (see mg_guest_tp_chain above: c13 is not per thread, __thread is emulated).
 * The guest's thread pointer is found through mg_guest_tp_chain instead; the others have no place.
 */
static bool slot_where(void *var, u32 *opc2, u32 *offset)
{
    (void)var; (void)opc2; (void)offset;
    return false;
}
#else
/* The place of one of the two, as mg_host.h says it: glibc's segment (x86) or TPIDR_EL0 (ARM64), and the offset from it. */
#if !defined(MG_HOST_ANDROID)
static bool slot_where(void *var, u32 *opc2, u32 *offset)
{
    intptr_t off = (intptr_t)((char *)var - glibc_tp());
#if defined(__arm__)
    if (off < 0 || off > 4095) return false;
    *opc2 = 3;
#elif defined(__x86_64__)
    if (off < INT32_MIN || off > INT32_MAX) return false;
    *opc2 = 0x64;
#elif defined(__i386__)
    *opc2 = 0x65;
#elif defined(__aarch64__)
    /* (An ldr's unsigned offset, scaled by eight: what the patched load can reach.) */
    if (off < 0 || off > 32760 || (off & 7)) return false;
    *opc2 = 0;
#else
    (void)off; (void)opc2; (void)offset;
    return false;
#endif
    *offset = (u32)off;
    return true;
}
#endif
#endif

#if defined(MG_HOST_ANDROID)
/* (The words' places are mg_host_android.c's to say: by the thread pointer, or TPIDRURW's block on 32-bit ARM.) */
static bool android_where(int slot, u32 *opc2, u32 *offset)
{
    unsigned o = 0, off = 0;
    char why[200];
    if (!mg_android_slots_init(why, sizeof(why))) {
        static int said;
        if (!said++) mg_err("host: the words of the patched code have no place on this device: %s", why);
        return false;
    }
    {
        static int told;
        if (!told++) mg_info("host: the words of the patched code: %s", mg_android_slots_kind());
    }
    if (!mg_android_slot_where(slot, &o, &off)) return false;
    *opc2 = o;
    *offset = off;
    return true;
}
#define SLOT_WHERE(slot, word) android_where(slot, opc2, offset)
bool mg_guest_tp_where(u32 *opc2, u32 *offset) { return SLOT_WHERE(MG_ANDROID_SLOT_TP, g_guest_tp); }
#else
bool mg_guest_tp_where(u32 *opc2, u32 *offset) { return slot_where(&g_guest_tp, opc2, offset); }
#endif
/* (TPIDR_EL0 and the segments are glibc's own here: mg_host.h.) */
bool mg_guest_tp_native(void) { return false; }

bool mg_guest_guard_where(u32 *opc2, u32 *offset)
{
#if defined(__arm__)
    (void)opc2; (void)offset;
    return false;
#else
#if defined(MG_HOST_ANDROID)
    return SLOT_WHERE(MG_ANDROID_SLOT_GUARD, g_guest_guard);
#else
    return slot_where(&g_guest_guard, opc2, offset);
#endif
#endif
}

#if defined(MG_HOST_ANDROID)
void mg_guest_guard_set(mg_addr guard)
{
    uintptr_t *w = mg_android_slot_make(MG_ANDROID_SLOT_GUARD);
    if (w) *w = (uintptr_t)guard;
}
#else
void mg_guest_guard_set(mg_addr guard) { g_guest_guard = guard; }
#endif

#if defined(MG_HOST_ANDROID)
bool mg_guest_scratch_where(u32 *opc2, u32 *offset) { return SLOT_WHERE(MG_ANDROID_SLOT_SCRATCH, g_guest_scratch); }
#else
bool mg_guest_scratch_where(u32 *opc2, u32 *offset) { return slot_where(&g_guest_scratch, opc2, offset); }
#endif

/* ----------------------------------------------------------------- faults */

static mg_fault_handler g_fault_handler;

VFP_KEPT_HANDLER(on_signal)
static void VFP_BODY(on_signal)(int sig, siginfo_t *si, void *ctx)
{
    mg_fault f;
    memset(&f, 0, sizeof(f));
    f.kind = sig == SIGILL ? MG_FAULT_ILLEGAL : (sig == SIGSEGV || sig == SIGBUS) ? MG_FAULT_ACCESS : MG_FAULT_OTHER;
    /* A trap (bkpt: a compiler's __builtin_trap, Chromium's CHECK) is given the number Windows gives a breakpoint, which the
       core's report names; the other signals keep their own. */
    f.code = sig == SIGTRAP ? 0x80000003u : (u32)sig;
    f.address = (mg_addr)si->si_addr;
#if defined(__QNXNTO__) && defined(__arm__)
    {
        /* QNX ARM: r0..r15 live in cpu.gpr[] (r0..pc consecutive) and the status word in cpu.spsr (arm/context.h). */
        ucontext_t *uc = (ucontext_t *)ctx;
        mg_addr pc = (mg_addr)(uc->uc_mcontext.cpu.gpr[ARM_REG_PC] & ~(mg_addr)1);
        f.regs = (mg_addr *)&uc->uc_mcontext.cpu.gpr[0];
        f.cpsr = (u32 *)&uc->uc_mcontext.cpu.spsr;
        /*
         * An instruction fetch: at the pc, or a 32-bit Thumb instruction across the end of a page, its second halfword at
         * the next page's first byte, the pc 2 bytes before it (libcrypto.so's at +0x91ffe on the Leap, its next page a
         * text's not filled yet: taken for a write, it ended Play Store).
         */
        f.exec = sig == SIGSEGV && (f.address == pc || ((uc->uc_mcontext.cpu.spsr & 0x20) && f.address == pc + 2 && !(f.address & 0xFFF)));
        /* A store into a watched page not written yet (the write watch above): noted, and done again. */
        if (sig == SIGSEGV && !f.exec && g_nwatched && watch_fault(f.address)) return;
        /*
         * QNX's mcontext has no fault status register to say a write. A fault that is no fetch at an address that can be
         * read is a write (write_unknown: the page could be read, so it was not for want of reading); where it cannot be
         * read, a read -- what a text filled as touched is repaired for first; should it have been a write, the access
         * faults again, the page readable then, and is taken for one. Readable is as the kernel finds it for write(2) out
         * of it (async-signal-safe).
         */
        f.write = false;
        if (sig == SIGSEGV && !f.exec) {
            int fds[2];
            if (pipe(fds) == 0) {
                f.write_unknown = write(fds[1], (const void *)f.address, 1) == 1;
                close(fds[0]);
                close(fds[1]);
            }
        }
    }
    if (g_fault_handler && g_fault_handler(&f)) return;
#elif defined(__arm__)
    {
        ucontext_t *uc = (ucontext_t *)ctx;
        f.regs = (mg_addr *)&uc->uc_mcontext.arm_r0;
        f.cpsr = (u32 *)&uc->uc_mcontext.arm_cpsr;
        /* error_code is the fault status register: bit 11 says the access was a write. */
        f.write = (uc->uc_mcontext.error_code & (1u << 11)) != 0;
        /*
         * An instruction fetch: at the pc, or -- a 32-bit Thumb instruction across the end of a page, its second halfword on
         * the next -- at that page's first byte, the pc 2 bytes before it. libAppGuard.so (Ark ReCode's) ran one at +0x2affe
         * while the page after it, code it had unpacked and not yet run, was writable alone: a read, as this said, which no
         * one repairs, and the app ended where the page would have been walked and made executable (mg_mmap_fix_fault).
         */
        {
            u32 pc = (u32)uc->uc_mcontext.arm_pc & ~1u;
            f.exec = sig == SIGSEGV && (f.address == pc || ((uc->uc_mcontext.arm_cpsr & 0x20) && f.address == pc + 2 && !(f.address & 0xFFF)));
        }
#if MG_WATCH_BY_PROTECTION
        /* A store into a watched page not written yet (the write watch above): noted, and done again. */
        if (sig == SIGSEGV && !f.exec && g_nwatched && watch_fault(f.address)) return;
#endif
        /*
         * qemu-user gives no fault status (error_code 0) and so never says a write. A fault that is no fetch at an address
         * that can be read may be a write: said so (write_unknown), and taken for one where the page is written and run by
         * turns (mg_core.c) -- not where a page was filled by another thread meanwhile, as eight threads fill a library's
         * text as they touch it. libAppGuard.so (Ark ReCode's) makes its own code writable and executable and writes it,
         * its page flipped to executable by then, and the write, taken for a read, ended the app. Readable is as the
         * kernel finds it for write(2) out of it (async-signal-safe), asked only when the status is 0.
         */
        if (sig == SIGSEGV && !f.write && !f.exec && uc->uc_mcontext.error_code == 0) {
            int fds[2];
            if (pipe(fds) == 0) {
                f.write_unknown = write(fds[1], (const void *)f.address, 1) == 1;
                close(fds[0]);
                close(fds[1]);
            }
        }
    }
    if (g_fault_handler && g_fault_handler(&f)) return;
#elif defined(__x86_64__) || defined(__i386__)
    {
        /* The general registers in the instructions' order (mg_host.h), copied out of glibc's and back. */
        ucontext_t *uc = (ucontext_t *)ctx;
        greg_t *g = uc->uc_mcontext.gregs;
#if defined(__x86_64__)
        static const int which[MG_REG_COUNT] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI, REG_R8, REG_R9,
                                                 REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15, REG_RIP };
#else
        static const int which[MG_REG_COUNT] = { REG_EAX, REG_ECX, REG_EDX, REG_EBX, REG_ESP, REG_EBP, REG_ESI, REG_EDI, REG_EIP };
#endif
        mg_addr regs[MG_REG_COUNT];
        u32 flags = (u32)g[REG_EFL];
        int i;
        bool resume;
        for (i = 0; i < MG_REG_COUNT; i++) regs[i] = (mg_addr)g[which[i]];
        f.regs = regs;
        f.cpsr = &flags;
        /* The page fault's error code: bit 1 a write, bit 4 an instruction's fetch. */
        f.write = (g[REG_ERR] & 2) != 0;
        f.exec = sig == SIGSEGV && (g[REG_ERR] & 16) != 0;
#if MG_WATCH_BY_PROTECTION
        if (sig == SIGSEGV && f.write && g_nwatched && watch_fault(f.address)) return;
#endif
        resume = g_fault_handler && g_fault_handler(&f);
        if (resume) {
            for (i = 0; i < MG_REG_COUNT; i++) g[which[i]] = (greg_t)regs[i];
            g[REG_EFL] = (greg_t)flags;
            return;
        }
    }
#elif defined(__aarch64__)
    {
        /* x0..x30, sp and pc are consecutive in the kernel's sigcontext; pstate is a word of its own. */
        ucontext_t *uc = (ucontext_t *)ctx;
        u32 flags = (u32)uc->uc_mcontext.pstate;
        f.regs = (mg_addr *)uc->uc_mcontext.regs;
        f.cpsr = &flags;
        f.exec = sig == SIGSEGV && f.address == (mg_addr)uc->uc_mcontext.pc;
#if MG_WATCH_BY_PROTECTION
        /* (A fault in a watched page left read-only is a store: it can be read.) */
        if (sig == SIGSEGV && !f.exec && g_nwatched && watch_fault(f.address)) return;
#endif
        if (g_fault_handler && g_fault_handler(&f)) {
            uc->uc_mcontext.pstate = (uc->uc_mcontext.pstate & ~(u64)0xffffffffu) | flags;
            return;
        }
    }
#else
    (void)ctx;
    if (g_fault_handler && g_fault_handler(&f)) return;
#endif
    /* Not ours: die the way the signal would have. */
    signal(sig, SIG_DFL);
    raise(sig);
}

void mg_fault_resume_at(mg_fault *f, mg_addr target)
{
    if (!f->regs) return;
#if defined(__arm__)
    f->regs[15] = (u32)(target & ~(mg_addr)1);
    if (f->cpsr) *f->cpsr = (target & 1) ? (*f->cpsr | 0x20u) : (*f->cpsr & ~0x20u);
#else
    f->regs[MG_REG_PC] = target;
#endif
}

void mg_fault_set_handler(mg_fault_handler h)
{
    struct sigaction sa;
    g_fault_handler = h;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_signal;
    /* ONSTACK: on the thread's stack for faults where it has one (mg_thread_whole_stack), this thread's from now on. QNX has
       no SA_ONSTACK (and no alternate fault stack); its handlers run on the thread's own stack, proven to resume faults. */
#if defined(__QNXNTO__)
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
#else
    sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_ONSTACK;
#endif
    sigemptyset(&sa.sa_mask);
    fault_stack_take();
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    /* And a trap, which Android code ends with on purpose: reported where it was, as on the phone, before the process goes. */
    sigaction(SIGTRAP, &sa, NULL);
}

/* ------------------------------------------------------------------- time */

u64 mg_time_monotonic_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

u64 mg_time_ticks(void) { return mg_time_monotonic_ns(); }
u64 mg_ticks_ns(u64 ticks) { return ticks; }

u64 mg_time_realtime_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
}

i32 mg_time_utc_offset(i64 unix_seconds, bool *dst)
{
    time_t t = (time_t)unix_seconds;
    struct tm tm;
    localtime_r(&t, &tm);
    if (dst) *dst = tm.tm_isdst > 0;
    return (i32)tm.tm_gmtoff;
}

/* ------------------------------------------------------------------ files */

struct mg_file {
    int fd;
    char *written;                     /* QNX: the path of a file opened for writing, whose kept stat its writes forget */
};

#if defined(__QNXNTO__)
/*
 * A path's stat kept half a second (mg_path_stat), its answer or its error: on the Leap a stat or an access of a path in
 * /accounts costs 0.55 to 0.75 ms (6 ms in /var/rootdata; probe/statbench.c), and an app asks the same ones again and
 * again -- Play Store's start, its own folders' and the services' current_config.fb hundreds of times in a minute. What
 * this process changes is forgotten at once: a write, a truncation or the close of a file opened for writing forgets its
 * path; making, removing, renaming a path, its times or its mode, or opening a file to create or truncate it, forget
 * everything. What another process changes (the services' shared folder) is seen half a second later at most.
 */
#define STAT_KEPT 512
#define STAT_KEPT_NS 500000000ull
typedef struct stat_kept {
    u32 hash, gen;
    u64 at_ns;
    bool ok;
    int err;
    mg_stat st;
    char path[180];
} stat_kept;
static stat_kept g_stat_kept[STAT_KEPT];
static pthread_mutex_t g_stat_kept_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile u32 g_stat_gen = 1;

static u32 path_hash(const char *p)
{
    u32 h = 2166136261u;
    while (*p) h = (h ^ (u8)*p++) * 16777619u;
    return h;
}

static void stat_forget_all(void) { __sync_fetch_and_add(&g_stat_gen, 1); }

static void stat_forget(const char *path)
{
    stat_kept *e;
    u32 h;
    if (!path) return;
    h = path_hash(path);
    e = &g_stat_kept[h % STAT_KEPT];
    pthread_mutex_lock(&g_stat_kept_lock);
    if (e->hash == h && !strcmp(e->path, path)) e->at_ns = 0;
    pthread_mutex_unlock(&g_stat_kept_lock);
}

/* 1: kept and copied out (its answer in *ok); 0: not kept. */
static int stat_look(const char *path, u32 h, mg_stat *st, int *err, bool *ok)
{
    stat_kept *e = &g_stat_kept[h % STAT_KEPT];
    int r = 0;
    pthread_mutex_lock(&g_stat_kept_lock);
    if (e->at_ns && e->hash == h && e->gen == g_stat_gen && mg_time_monotonic_ns() - e->at_ns < STAT_KEPT_NS && !strcmp(e->path, path)) {
        *ok = e->ok;
        if (e->ok && st) *st = e->st;
        if (!e->ok && err) *err = e->err;
        r = 1;
    }
    pthread_mutex_unlock(&g_stat_kept_lock);
    return r;
}

static void stat_keep(const char *path, u32 h, u32 gen, u64 at, bool ok, const mg_stat *st, int err)
{
    stat_kept *e = &g_stat_kept[h % STAT_KEPT];
    pthread_mutex_lock(&g_stat_kept_lock);
    e->hash = h;
    e->gen = gen;
    e->at_ns = at;
    e->ok = ok;
    e->err = err;
    if (ok) e->st = *st;
    strcpy(e->path, path);
    pthread_mutex_unlock(&g_stat_kept_lock);
}
#else
static void stat_forget_all(void) {}
static void stat_forget(const char *path) { (void)path; }
#endif

void *mg_file_map(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped)
{
    u64 aligned = offset & ~(u64)(sysconf(_SC_PAGESIZE) - 1);
    size_t delta = (size_t)(offset - aligned);
    void *v;
    if (!f || !size) return NULL;
    v = mmap(NULL, size + delta, PROT_READ, MAP_SHARED, f->fd, (off_t)aligned);
    if (v == MAP_FAILED) return NULL;
    views_count(size + delta, 1);
    *base = v;
    *mapped = size + delta;
    return (u8 *)v + delta;
}

void *mg_file_map_cow(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped)
{
    u64 aligned = offset & ~(u64)(sysconf(_SC_PAGESIZE) - 1);
    size_t delta = (size_t)(offset - aligned);
    void *v;
    if (!f || !size) return NULL;
    v = mmap(NULL, size + delta, PROT_READ, MAP_PRIVATE, f->fd, (off_t)aligned);
    if (v == MAP_FAILED) return NULL;
    views_count(size + delta, 1);
    *base = v;
    *mapped = size + delta;
    return (u8 *)v + delta;
}

void *mg_file_map_shared(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped)
{
    u64 aligned = offset & ~(u64)(sysconf(_SC_PAGESIZE) - 1);
    size_t delta = (size_t)(offset - aligned);
    void *v;
    if (!f || !size) return NULL;
    v = mmap(NULL, size + delta, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, (off_t)aligned);
    if (v == MAP_FAILED) return NULL;
    views_count(size + delta, 1);
    *base = v;
    *mapped = size + delta;
    return (u8 *)v + delta;
}

/* (The whole range reserved, the two views put in it, and the stretch between them given back: nothing else can come between.) */
void *mg_file_map_holed(mg_file *f, u64 offset, size_t size, size_t *hole_lo, size_t *hole_hi, void *bases[2], size_t sizes[2])
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    const u64 aligned = offset & ~(u64)(page - 1);
    const size_t delta = (size_t)(offset - aligned), whole = size + delta;
    size_t head, tail_at;
    u8 *r;
    if (!f || !size || *hole_lo >= *hole_hi || *hole_hi >= size) return NULL;
    head = (delta + *hole_lo + page - 1) & ~(page - 1);
    tail_at = (delta + *hole_hi) & ~(page - 1);
    if (tail_at <= head || tail_at >= whole) return NULL;
    r = (u8 *)mmap(NULL, whole, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r == (u8 *)MAP_FAILED) return NULL;
    if (mmap(r, head, PROT_READ, MAP_SHARED | MAP_FIXED, f->fd, (off_t)aligned) == MAP_FAILED
        || mmap(r + tail_at, whole - tail_at, PROT_READ, MAP_SHARED | MAP_FIXED, f->fd, (off_t)(aligned + tail_at)) == MAP_FAILED) {
        munmap(r, whole);
        return NULL;
    }
    munmap(r + head, tail_at - head);
    views_count(head, 1);
    views_count(whole - tail_at, 1);
    bases[0] = r;
    sizes[0] = head;
    bases[1] = r + tail_at;
    sizes[1] = whole - tail_at;
    *hole_lo = head - delta;
    *hole_hi = tail_at - delta;
    return r + delta;
}

#if defined(__QNXNTO__)
/* [offset, offset + len) of the file read into `to`. */
static bool read_into(mg_file *f, u64 offset, u8 *to, size_t len)
{
    size_t done = 0;
    while (done < len) {
        ssize_t r = pread(f->fd, to + done, len - done > ((size_t)4 << 20) ? ((size_t)4 << 20) : len - done, (off_t)(offset + done));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        done += (size_t)r;
    }
    return true;
}

void *mg_file_read_view(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped)
{
    const u64 aligned = offset & ~(u64)(sysconf(_SC_PAGESIZE) - 1);
    const size_t delta = (size_t)(offset - aligned);
    u8 *v;
    if (!f || !size) return NULL;
    v = (u8 *)mmap(NULL, size + delta, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (v == (u8 *)MAP_FAILED) return NULL;
    if (!read_into(f, aligned, v, size + delta)) {
        munmap(v, size + delta);
        return mg_file_map(f, offset, size, base, mapped);
    }
    mprotect(v, size + delta, PROT_READ);
    views_count(size + delta, 1);
    *base = v;
    *mapped = size + delta;
    return v + delta;
}

void *mg_file_read_view_holed(mg_file *f, u64 offset, size_t size, size_t *hole_lo, size_t *hole_hi, void *bases[2], size_t sizes[2])
{
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    const u64 aligned = offset & ~(u64)(page - 1);
    const size_t delta = (size_t)(offset - aligned), whole = size + delta;
    size_t head, tail_at;
    u8 *r;
    if (!f || !size || *hole_lo >= *hole_hi || *hole_hi >= size) return NULL;
    head = (delta + *hole_lo + page - 1) & ~(page - 1);
    tail_at = (delta + *hole_hi) & ~(page - 1);
    if (tail_at <= head || tail_at >= whole) return NULL;
    r = (u8 *)mmap(NULL, whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (r == (u8 *)MAP_FAILED) return NULL;
    if (!read_into(f, aligned, r, head) || !read_into(f, aligned + tail_at, r + tail_at, whole - tail_at)) {
        munmap(r, whole);
        return mg_file_map_holed(f, offset, size, hole_lo, hole_hi, bases, sizes);
    }
    munmap(r + head, tail_at - head);
    mprotect(r, head, PROT_READ);
    mprotect(r + tail_at, whole - tail_at, PROT_READ);
    views_count(head, 1);
    views_count(whole - tail_at, 1);
    bases[0] = r;
    sizes[0] = head;
    bases[1] = r + tail_at;
    sizes[1] = whole - tail_at;
    *hole_lo = head - delta;
    *hole_hi = tail_at - delta;
    return r + delta;
}
#else
void *mg_file_read_view(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped) { return mg_file_map(f, offset, size, base, mapped); }
void *mg_file_read_view_holed(mg_file *f, u64 offset, size_t size, size_t *hole_lo, size_t *hole_hi, void *bases[2], size_t sizes[2])
{
    return mg_file_map_holed(f, offset, size, hole_lo, hole_hi, bases, sizes);
}
#endif

void *mg_file_map_code(const char *path, size_t *size)
{
    struct stat st;
    void *v;
    int fd = path ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return NULL;
    if (fstat(fd, &st) || st.st_size <= 0 || (u64)st.st_size > 0x7FFFFFFFu) {
        close(fd);
        return NULL;
    }
    v = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    close(fd);
    if (v == MAP_FAILED) return NULL;
    views_count((size_t)st.st_size, 1);
    *size = (size_t)st.st_size;
    return v;
}

/*
 * A call of the host's made again while a signal broke into it (EINTR): the layer's own signals stop and go on threads
 * (the collector's, the processor's profile), and an open, a stat, a rename... that one met failed with EINTR -- an I/O
 * error to the app, as err_of has no name for it. Play Store's value stores, Google Play services' databases and
 * preferences found "open failed: EIO" a dozen times a minute on the BlackBerry Leap (QNX).
 */
#define AGAIN(call) ({ __typeof__(call) again_r_; do again_r_ = (call); while (again_r_ < 0 && errno == EINTR); again_r_; })

static int err_of(int e)
{
    switch (e) {
    case 0: return MG_E_OK;
    case ENOENT: return MG_E_NOENT;
    case EACCES: case EPERM: case EROFS: return MG_E_ACCESS;
    case EEXIST: return MG_E_EXIST;
    case ENOTDIR: return MG_E_NOTDIR;
    case EISDIR: return MG_E_ISDIR;
    case ENOSPC: return MG_E_NOSPC;
    case EINVAL: return MG_E_INVAL;
    case ENOTEMPTY: return MG_E_NOTEMPTY;
    case EBUSY: return MG_E_BUSY;
    case EXDEV: return MG_E_XDEV;
    default: return MG_E_IO;
    }
}
#define SET_ERR() do { if (err) *err = err_of(errno); } while (0)

/* A foreign path's descriptor (mg_host.h: its owner hands over the descriptor plus one); -1 with *err set. */
static int foreign_fd(const char *path, int flags, int kind, int *err)
{
    void *h = mg_foreign_open(path, flags, kind, err);
    return h ? (int)(intptr_t)h - 1 : -1;
}

/* (Files by handle are Windows' alone: an app container's picked files.) */
bool mg_file_by_handle(const char *path, void *(*open)(void *user), void *user)
{
    (void)path; (void)open; (void)user;
    return false;
}

mg_file *mg_file_open(const char *path, int flags, int *err)
{
    int o = 0, fd;
    mg_file *f;
    if (mg_path_is_foreign(path)) {
        fd = foreign_fd(path, flags, MG_FOREIGN_FILE, err);
        if (fd < 0) return NULL;
    } else {
        if ((flags & MG_O_READ) && (flags & MG_O_WRITE)) o = O_RDWR;
        else if (flags & MG_O_WRITE) o = O_WRONLY;
        else o = O_RDONLY;
        if (flags & MG_O_CREATE) o |= O_CREAT;
        if (flags & MG_O_TRUNC) o |= O_TRUNC;
        if (flags & MG_O_APPEND) o |= O_APPEND;
        if (flags & MG_O_EXCL) o |= O_EXCL;
        fd = AGAIN(open(path, o | O_CLOEXEC, 0666));
        if (fd < 0) { SET_ERR(); return NULL; }
    }
    {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
            close(fd);
            if (err) *err = MG_E_ISDIR;
            return NULL;
        }
    }
    f = (mg_file *)mg_alloc(sizeof(*f));
    f->fd = fd;
    f->written = NULL;
#if defined(__QNXNTO__)
    if (flags & (MG_O_CREATE | MG_O_TRUNC)) stat_forget_all();
    if (flags & MG_O_WRITE) {
        f->written = strdup(path);
        stat_forget(path);
    }
#endif
    if (err) *err = MG_E_OK;
    return f;
}

static void locks_close(mg_file *f);

void mg_file_close(mg_file *f)
{
    if (!f) return;
    locks_close(f);
#if defined(__QNXNTO__)
    if (f->written) {
        stat_forget(f->written);
        free(f->written);
    }
#endif
    free(f);
}

/*
 * QNX: a read into watched memory (the collector's watch of written pages, mprotect'ed) that found a page shut again. The
 * pages are opened before the read (BEFORE_SYSTEM_WRITE), but the collector, which runs alongside the app, shuts them anew
 * when it starts looking for the pages written: a read waiting on the disk meanwhile then wrote into a page it could not,
 * and QNX's kernel answers EFAULT where a store of the app's would have faulted and been let through. Play Store's
 * RandomAccessFile.readLong of its counters' files failed so, "read failed: EIO", every few seconds on the BlackBerry Leap.
 * The pages are opened again and the read made again, from where it began (a read's offset has moved by then), 8 times
 * at most.
 */
#if defined(__QNXNTO__)
static bool read_again(void *buf, size_t n, int *tries)
{
    if (errno != EFAULT || !g_nwatched || !watch_overlaps(buf, n) || ++*tries > 8) return false;
    watch_system_write(buf, n);
    return true;
}
#endif

i64 mg_file_read(mg_file *f, void *buf, size_t n, int *err)
{
    ssize_t r;
#if defined(__QNXNTO__)
    int tries = 0;
    const off_t at = g_nwatched && watch_overlaps(buf, n) ? lseek(f->fd, 0, SEEK_CUR) : (off_t)-1;
#endif
    BEFORE_SYSTEM_WRITE(buf, n);
    for (;;) {
        do r = read(f->fd, buf, n); while (r < 0 && errno == EINTR);
#if defined(__QNXNTO__)
        if (r < 0 && at >= 0 && read_again(buf, n, &tries) && lseek(f->fd, at, SEEK_SET) == at) continue;
#endif
        break;
    }
    if (r < 0) SET_ERR();
    return r;
}

i64 mg_file_write(mg_file *f, const void *buf, size_t n, int *err)
{
    ssize_t r;
    BEFORE_SYSTEM_READ(buf, n);
    do r = write(f->fd, buf, n); while (r < 0 && errno == EINTR);
    if (r < 0) SET_ERR();
    if (f->written) stat_forget(f->written);
    return r;
}

i64 mg_file_pread(mg_file *f, void *buf, size_t n, u64 offset, int *err)
{
    ssize_t r;
    BEFORE_SYSTEM_WRITE(buf, n);
#if defined(__QNXNTO__)
    int tries = 0;
#endif
    for (;;) {
        do r = pread(f->fd, buf, n, (off_t)offset); while (r < 0 && errno == EINTR);
#if defined(__QNXNTO__)
        if (r < 0 && read_again(buf, n, &tries)) continue;
#endif
        break;
    }
    if (r < 0) SET_ERR();
    return r;
}

i64 mg_file_pwrite(mg_file *f, const void *buf, size_t n, u64 offset, int *err)
{
    ssize_t r;
    BEFORE_SYSTEM_READ(buf, n);
    do r = pwrite(f->fd, buf, n, (off_t)offset); while (r < 0 && errno == EINTR);
    if (r < 0) SET_ERR();
    if (f->written) stat_forget(f->written);
    return r;
}

i64 mg_file_seek(mg_file *f, i64 offset, int whence, int *err)
{
    off_t r = lseek(f->fd, (off_t)offset, whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) SET_ERR();
    return (i64)r;
}

bool mg_file_truncate(mg_file *f, u64 size, int *err)
{
    bool ok = ftruncate(f->fd, (off_t)size) == 0;
    if (!ok) SET_ERR();
    if (f->written) stat_forget(f->written);
    else stat_forget_all();
    return ok;
}

bool mg_file_sync(mg_file *f) { return fsync(f->fd) == 0; }

/*
 * Linux's locks of an open file description (F_OFD_SETLK): each open's own and binding every other, of this process too,
 * as Windows' handles' locks are -- and not let go when another descriptor of the file is closed, as POSIX's per-process
 * locks are. A kernel or emulator without them gets the per-process kind (F_SETLK), with the process's own book of its
 * holders (below).
 */
#ifndef F_OFD_SETLK
#define F_OFD_GETLK 36
#define F_OFD_SETLK 37
#endif
#if defined(MG_TEST_PROCESS_LOCKS)
static int g_ofd = 0;                  /* (A test build: the per-process kind and the book below, as an old kernel has.) */
#else
static int g_ofd = 1;                  /* 1 the OFD kind, 0 the per-process kind once the first was refused */
#endif
/*
 * 32-bit bionic's struct flock has 32-bit offsets, and _FILE_OFFSET_BITS does not change it before API 21. Its fcntl is the
 * kernel's fcntl64, whose OFD locks take a flock64 alone: given the 32-bit structure they were refused (EINVAL), and two
 * connections of one process to a database did not see each other's locks (MG_HOST_ANDROID's tests, armeabi-v7a). The
 * 64-bit structure and its commands are named there; everywhere else the structure is that already.
 */
#if defined(__BIONIC__) && !defined(__LP64__)
typedef struct flock64 mg_flock;
#define MG_F_SETLK F_SETLK64
#define MG_F_GETLK F_GETLK64
#else
typedef struct flock mg_flock;
#define MG_F_SETLK F_SETLK
#define MG_F_GETLK F_GETLK
#endif

/*
 * Where the kernel has no OFD locks (before Linux 3.15: the phones of Android 4.4 to 6, docs/ANDROID.md), the per-process
 * kind binds other processes only, and closing any descriptor of a file lets go of every lock of the process on it. Two
 * connections of one process to a database then did not see each other's locks, and one connection's close dropped the
 * other's (an Xperia Z Ultra, Android 5.1, kernel 3.4: the tests' SQLite locks). So the process keeps its own book of who
 * holds what, by file (device and inode) and by mg_file: the book decides between this process's holders, and the kernel
 * is given the union of their locks, for the other processes; a close gives back to the kernel what the others hold.
 */
typedef struct held_lock {
    struct held_lock *next;
    const mg_file *owner;
    dev_t dev;
    ino_t ino;
    u64 start, end; /* [start, end); end UINT64_MAX: to the end of the file and past it */
    bool exclusive;
} held_lock;

static held_lock *g_held;
static pthread_mutex_t g_held_lock = PTHREAD_MUTEX_INITIALIZER;

static int kernel_lock(int fd, int cmd, short type, u64 start, u64 end)
{
    mg_flock l;
    memset(&l, 0, sizeof(l));
    l.l_type = type;
    l.l_whence = SEEK_SET;
    l.l_start = (off_t)start;
    l.l_len = end == UINT64_MAX ? 0 : (off_t)(end - start);
    return fcntl(fd, cmd, &l);
}

/* Takes away an owner's locks over [start, end) of its file, cutting the ones that reach past it. */
static void held_cut(const mg_file *owner, dev_t dev, ino_t ino, u64 start, u64 end)
{
    held_lock **pp = &g_held;
    while (*pp) {
        held_lock *h = *pp;
        if (h->owner != owner || h->dev != dev || h->ino != ino || h->end <= start || h->start >= end) {
            pp = &h->next;
            continue;
        }
        if (h->start < start && h->end > end) {
            /* (Split: the part after the range is a lock of its own.) */
            held_lock *after = (held_lock *)malloc(sizeof(*after));
            if (after) {
                *after = *h;
                after->start = end;
                after->next = h->next;
                h->next = after;
            }
            h->end = start;
            pp = &h->next;
        } else if (h->start < start) {
            h->end = start;
            pp = &h->next;
        } else if (h->end > end) {
            h->start = end;
            pp = &h->next;
        } else {
            *pp = h->next;
            free(h);
        }
    }
}

/* Whether a holder other than `owner` has a lock over [start, end) of the file that one `exclusive` or not would meet. */
static bool held_by_other(const mg_file *owner, dev_t dev, ino_t ino, u64 start, u64 end, bool exclusive)
{
    const held_lock *h;
    for (h = g_held; h; h = h->next)
        if (h->owner != owner && h->dev == dev && h->ino == ino && h->start < end && h->end > start && (exclusive || h->exclusive))
            return true;
    return false;
}

/* Gives back to the kernel the parts of [start, end) no other holder has: what they hold stays, as they hold it. */
static void kernel_unlock_free_parts(int fd, const mg_file *owner, dev_t dev, ino_t ino, u64 start, u64 end)
{
    while (start < end) {
        u64 next_held = end, held_end;
        const held_lock *h;
        /* The first other lock reaching into [start, end), and how far the locks from there on hold it without a gap. */
        for (h = g_held; h; h = h->next)
            if (h->owner != owner && h->dev == dev && h->ino == ino && h->end > start && h->start < next_held) next_held = h->start > start ? h->start : start;
        if (next_held > start) {
            kernel_lock(fd, MG_F_SETLK, F_UNLCK, start, next_held);
            start = next_held;
            continue;
        }
        held_end = start;
        for (;;) {
            u64 reach = held_end;
            for (h = g_held; h; h = h->next)
                if (h->owner != owner && h->dev == dev && h->ino == ino && h->start <= held_end && h->end > reach) reach = h->end;
            if (reach == held_end) break;
            held_end = reach;
        }
        start = held_end;
    }
}

static bool file_id(int fd, dev_t *dev, ino_t *ino)
{
    struct stat st;
    if (fstat(fd, &st) != 0) return false;
    *dev = st.st_dev;
    *ino = st.st_ino;
    return true;
}

static bool lock_failed(int *err)
{
    if (errno == EAGAIN || errno == EACCES) {
        if (err) *err = MG_E_BUSY;
        return false;
    }
    /* (A file system without locks: as if granted.) */
    if (errno == ENOLCK || errno == EOPNOTSUPP || errno == EINVAL) return true;
    if (err) *err = errno == EBADF ? MG_E_ACCESS : MG_E_IO;
    return false;
}

bool mg_file_lock(mg_file *f, u64 offset, u64 length, bool exclusive, int *err)
{
    const u64 end = length == 0 || offset + length < offset ? UINT64_MAX : offset + length;
    dev_t dev;
    ino_t ino;
    held_lock *h;
    bool ok;
    if (g_ofd) {
        if (kernel_lock(f->fd, F_OFD_SETLK, exclusive ? F_WRLCK : F_RDLCK, offset, end) == 0) return true;
        if (errno != EINVAL) return lock_failed(err);
        g_ofd = 0;
    }
    if (!file_id(f->fd, &dev, &ino)) {
        if (err) *err = MG_E_IO;
        return false;
    }
    pthread_mutex_lock(&g_held_lock);
    if (held_by_other(f, dev, ino, offset, end, exclusive)) {
        pthread_mutex_unlock(&g_held_lock);
        if (err) *err = MG_E_BUSY;
        return false;
    }
    if (kernel_lock(f->fd, MG_F_SETLK, exclusive ? F_WRLCK : F_RDLCK, offset, end) != 0) {
        ok = lock_failed(err);
        pthread_mutex_unlock(&g_held_lock);
        return ok;
    }
    /* (As a process's lock does, the new one replaces what this holder had there.) */
    held_cut(f, dev, ino, offset, end);
    h = (held_lock *)malloc(sizeof(*h));
    if (h) {
        h->owner = f;
        h->dev = dev;
        h->ino = ino;
        h->start = offset;
        h->end = end;
        h->exclusive = exclusive;
        h->next = g_held;
        g_held = h;
    }
    pthread_mutex_unlock(&g_held_lock);
    return true;
}

void mg_file_unlock(mg_file *f, u64 offset, u64 length)
{
    const u64 end = length == 0 || offset + length < offset ? UINT64_MAX : offset + length;
    dev_t dev;
    ino_t ino;
    if (g_ofd) {
        if (kernel_lock(f->fd, F_OFD_SETLK, F_UNLCK, offset, end) == 0 || errno != EINVAL) return;
        g_ofd = 0;
    }
    if (!file_id(f->fd, &dev, &ino)) return;
    pthread_mutex_lock(&g_held_lock);
    held_cut(f, dev, ino, offset, end);
    kernel_unlock_free_parts(f->fd, f, dev, ino, offset, end);
    pthread_mutex_unlock(&g_held_lock);
}

bool mg_file_locked_elsewhere(mg_file *f, u64 offset, u64 length)
{
    const u64 end = length == 0 || offset + length < offset ? UINT64_MAX : offset + length;
    mg_flock l;
    dev_t dev;
    ino_t ino;
    bool held;
    memset(&l, 0, sizeof(l));
    l.l_type = F_WRLCK;
    l.l_whence = SEEK_SET;
    l.l_start = (off_t)offset;
    l.l_len = end == UINT64_MAX ? 0 : (off_t)length;
    if (g_ofd) {
        if (fcntl(f->fd, F_OFD_GETLK, &l) == 0) return l.l_type != F_UNLCK;
        if (errno != EINVAL) return false;
        g_ofd = 0;
        l.l_type = F_WRLCK;
        l.l_pid = 0;
    }
    /* Another holder of this process, by the book; another process, by the kernel (which leaves this one's out). */
    if (file_id(f->fd, &dev, &ino)) {
        pthread_mutex_lock(&g_held_lock);
        held = held_by_other(f, dev, ino, offset, end, true);
        pthread_mutex_unlock(&g_held_lock);
        if (held) return true;
    }
    if (fcntl(f->fd, MG_F_GETLK, &l) != 0) return false;
    return l.l_type != F_UNLCK;
}

/*
 * A channel's file between two processes (mg_host.h): Linux's locks of an open file description alone, which each open of
 * the file holds as its own and lets go when it is closed or its process ends; a wait is F_OFD_SETLKW (an interruption by a
 * signal waits again), a wait by time F_OFD_SETLK tried every millisecond. Where the kernel has none, no channel: the
 * per-process kind lets go of every lock of the process on the file when any of its descriptors is closed.
 */
#ifndef F_OFD_SETLKW
#define F_OFD_SETLKW 38
#endif
struct mg_xfile {
    int fd;
};

static int xfile_lock(int fd, int cmd, short type, u64 at)
{
    mg_flock l;
    memset(&l, 0, sizeof(l));
    l.l_type = type;
    l.l_whence = SEEK_SET;
    l.l_start = (off_t)at;
    l.l_len = 1;
    return fcntl(fd, cmd, &l);
}

mg_xfile *mg_xfile_open(const char *path, u64 size, int *err)
{
#if defined(__QNXNTO__)
    (void)path;
    (void)size;
    if (err) *err = MG_E_INVAL;
    return NULL;
#else
    struct stat st;
    mg_xfile *f;
    mg_flock l;
    int fd = AGAIN(open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600));
    if (fd < 0) {
        if (err) *err = err_of(errno);
        return NULL;
    }
    /* (The kernel's OFD locks, asked once: GETLK on a byte answers EINVAL where there are none.) */
    memset(&l, 0, sizeof(l));
    l.l_type = F_WRLCK;
    l.l_whence = SEEK_SET;
    l.l_len = 1;
    if (fcntl(fd, F_OFD_GETLK, &l) != 0) {
        close(fd);
        if (err) *err = MG_E_INVAL;
        return NULL;
    }
    if (fstat(fd, &st) == 0 && (u64)st.st_size < size && ftruncate(fd, (off_t)size) != 0) {
        if (err) *err = err_of(errno);
        close(fd);
        return NULL;
    }
    f = (mg_xfile *)mg_alloc(sizeof(*f));
    f->fd = fd;
    if (err) *err = MG_E_OK;
    return f;
#endif
}

void mg_xfile_close(mg_xfile *f)
{
    if (!f) return;
    close(f->fd);
    free(f);
}

bool mg_xfile_take(mg_xfile *f, u64 at, u32 timeout_ms)
{
    u64 until;
    if (timeout_ms == MG_XFILE_FOREVER) {
        for (;;) {
            if (xfile_lock(f->fd, F_OFD_SETLKW, F_WRLCK, at) == 0) return true;
            if (errno != EINTR) return false;
        }
    }
    until = mg_time_monotonic_ns() + (u64)timeout_ms * 1000000ull;
    for (;;) {
        if (xfile_lock(f->fd, F_OFD_SETLK, F_WRLCK, at) == 0) return true;
        if (errno != EAGAIN && errno != EACCES && errno != EINTR) return false;
        if (mg_time_monotonic_ns() >= until) return false;
        mg_sleep_ns(1000000ull);
    }
}

void mg_xfile_give(mg_xfile *f, u64 at) { xfile_lock(f->fd, F_OFD_SETLK, F_UNLCK, at); }

void *mg_xfile_map(mg_xfile *f, size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

void mg_xfile_unmap(void *at, size_t size)
{
    if (at) munmap(at, size);
}

u32 mg_process_self_id(void) { return (u32)getpid(); }

/*
 * A file's close, where the locks are the process's: the kernel lets go of all of them on the file, so the other holders'
 * are given to it again (through a descriptor of theirs that stays open).
 */
static void locks_close(mg_file *f)
{
    dev_t dev;
    ino_t ino;
    const held_lock *h;
    if (g_ofd || !file_id(f->fd, &dev, &ino)) {
        close(f->fd);
        return;
    }
    pthread_mutex_lock(&g_held_lock);
    held_cut(f, dev, ino, 0, UINT64_MAX);
    close(f->fd);
    for (h = g_held; h; h = h->next) {
        if (h->dev == dev && h->ino == ino) kernel_lock(h->owner->fd, MG_F_SETLK, h->exclusive ? F_WRLCK : F_RDLCK, h->start, h->end);
    }
    pthread_mutex_unlock(&g_held_lock);
}

static void fill_stat(const struct stat *s, mg_stat *st)
{
    st->is_dir = S_ISDIR(s->st_mode);
    st->read_only = !st->is_dir && !(s->st_mode & S_IWUSR);
    st->size = (u64)s->st_size;
#if defined(__QNXNTO__)
    /* QNX's struct stat has no st_mtim/st_atim/st_ctim timespec members; it
     * carries whole-second time_t fields only. Nanoseconds are lost. */
    st->mtime_ns = (i64)s->st_mtime * 1000000000ll;
    st->atime_ns = (i64)s->st_atime * 1000000000ll;
    st->ctime_ns = (i64)s->st_ctime * 1000000000ll;
#else
    st->mtime_ns = (i64)s->st_mtim.tv_sec * 1000000000ll + s->st_mtim.tv_nsec;
    st->atime_ns = (i64)s->st_atim.tv_sec * 1000000000ll + s->st_atim.tv_nsec;
    st->ctime_ns = (i64)s->st_ctim.tv_sec * 1000000000ll + s->st_ctim.tv_nsec;
#endif
    st->id = (u64)s->st_ino;
}

bool mg_file_stat(mg_file *f, mg_stat *st)
{
    struct stat s;
    if (fstat(f->fd, &s) != 0) return false;
    fill_stat(&s, st);
    return true;
}

bool mg_path_stat(const char *path, mg_stat *st, int *err)
{
    struct stat s;
#if defined(__QNXNTO__)
    u32 h = 0, gen = 0;
    u64 at = 0;
    bool kept_ok = false;
    const bool keep = path && strlen(path) < sizeof(g_stat_kept[0].path) && !mg_path_is_foreign(path);
    if (keep) {
        int kerr = 0;
        h = path_hash(path);
        if (stat_look(path, h, st, &kerr, &kept_ok)) {
            if (!kept_ok && err) *err = kerr;
            return kept_ok;
        }
        /* (The generation and time before the stat: a change made meanwhile leaves this answer already old.) */
        gen = g_stat_gen;
        at = mg_time_monotonic_ns();
        if (AGAIN(stat(path, &s)) != 0) {
            int e = err_of(errno);
            if (err) *err = e;
            stat_keep(path, h, gen, at, false, NULL, e);
            return false;
        }
        fill_stat(&s, st);
        stat_keep(path, h, gen, at, true, st, 0);
        return true;
    }
#endif
    if (mg_path_is_foreign(path)) {
        int fd = foreign_fd(path, MG_O_READ, MG_FOREIGN_ANY, err), r;
        if (fd < 0) return false;
        r = fstat(fd, &s);
        if (r != 0) SET_ERR();
        close(fd);
        if (r != 0) return false;
    } else if (AGAIN(stat(path, &s)) != 0) {
        SET_ERR();
        return false;
    }
    fill_stat(&s, st);
    return true;
}

static bool path_set_times_now(const char *path, i64 atime_ns, i64 mtime_ns, int *err)
{
#if defined(__QNXNTO__)
    /*
     * QNX has no utimensat/futimens/UTIME_OMIT: utimes(path) for a path of the host's, a KEEP side filled from the current
     * stat. A foreign path is no path of the host's: its owner's descriptor, and futime on it -- whole seconds, which is
     * all QNX's stat says of a file's times anyway. A folder of a root is left as it is (as on Linux).
     */
    if (mg_path_is_foreign(path)) {
        struct utimbuf ub;
        struct stat cur;
        int fd = foreign_fd(path, MG_O_WRITE, MG_FOREIGN_FILE, err), r;
        if (fd < 0) {
            if (err && *err == MG_E_ISDIR) {
                *err = 0;
                return true;
            }
            return false;
        }
        if ((atime_ns == MG_TIME_KEEP || mtime_ns == MG_TIME_KEEP) && fstat(fd, &cur) != 0) memset(&cur, 0, sizeof(cur));
        ub.actime = atime_ns == MG_TIME_KEEP ? cur.st_atime : (time_t)(atime_ns >= 0 ? atime_ns / 1000000000ll : (atime_ns - 999999999ll) / 1000000000ll);
        ub.modtime = mtime_ns == MG_TIME_KEEP ? cur.st_mtime : (time_t)(mtime_ns >= 0 ? mtime_ns / 1000000000ll : (mtime_ns - 999999999ll) / 1000000000ll);
        r = futime(fd, &ub);
        if (r != 0) SET_ERR();
        close(fd);
        return r == 0;
    }
    {
        struct timeval tv[2];
        i64 t[2] = { atime_ns, mtime_ns };
        struct stat cur; int have_cur = 0, i;
        for (i = 0; i < 2; i++) {
            if (t[i] == MG_TIME_KEEP) {
                if (!have_cur) have_cur = (stat(path, &cur) == 0) ? 1 : -1;
                tv[i].tv_sec = have_cur == 1 ? (i == 0 ? cur.st_atime : cur.st_mtime) : 0;
                tv[i].tv_usec = 0;
            } else {
                tv[i].tv_sec = (time_t)(t[i] / 1000000000ll);
                tv[i].tv_usec = (long)((t[i] % 1000000000ll) / 1000ll);
                if (tv[i].tv_usec < 0) { tv[i].tv_usec += 1000000l; tv[i].tv_sec--; }
            }
        }
        if (utimes(path, tv) != 0) { SET_ERR(); return false; }
        return true;
    }
#else
    struct timespec ts[2];
    i64 t[2] = { atime_ns, mtime_ns };
    int i, r;
    for (i = 0; i < 2; i++) {
        if (t[i] == MG_TIME_KEEP) {
            ts[i].tv_sec = 0;
            ts[i].tv_nsec = UTIME_OMIT;
        } else {
            ts[i].tv_sec = (time_t)(t[i] / 1000000000ll);
            ts[i].tv_nsec = (long)(t[i] % 1000000000ll);
            if (ts[i].tv_nsec < 0) {
                ts[i].tv_nsec += 1000000000l;
                ts[i].tv_sec--;
            }
        }
    }
    if (mg_path_is_foreign(path)) {
        int fd = foreign_fd(path, MG_O_WRITE, MG_FOREIGN_FILE, err);
        if (fd < 0) {
            if (err && *err == MG_E_ISDIR) {
                *err = 0;
                return true;
            }
            return false;
        }
        r = futimens(fd, ts);
        if (r != 0) SET_ERR();
        close(fd);
        return r == 0;
    }
    if (utimensat(AT_FDCWD, path, ts, 0) != 0) {
        SET_ERR();
        return false;
    }
    return true;
#endif
}

bool mg_path_set_times(const char *path, i64 atime_ns, i64 mtime_ns, int *err)
{
    bool ok = path_set_times_now(path, atime_ns, mtime_ns, err);
    stat_forget_all();
    return ok;
}

static bool path_mkdir_now(const char *path, int *err)
{
    if (mg_path_is_foreign(path)) return mg_foreign_mkdir(path, err);
    if (AGAIN(mkdir(path, 0777)) != 0) { SET_ERR(); return false; }
    return true;
}

bool mg_path_mkdir(const char *path, int *err)
{
    bool ok = path_mkdir_now(path, err);
    stat_forget_all();
    return ok;
}

static bool path_remove_now(const char *path, int *err)
{
    if (mg_path_is_foreign(path)) return mg_foreign_remove(path, false, err);
#if defined(__QNXNTO__)
    {
        /*
         * QNX's unlink of a folder is EPERM (EACCES to the app), not EISDIR -- and root's may even take an empty one away,
         * which a remove of a file must never do. So a folder is told apart first.
         */
        struct stat s;
        if (lstat(path, &s) == 0 && S_ISDIR(s.st_mode)) {
            if (err) *err = MG_E_ISDIR;
            return false;
        }
    }
#endif
    if (AGAIN(unlink(path)) != 0) { SET_ERR(); return false; }
    return true;
}

bool mg_path_remove(const char *path, int *err)
{
    bool ok = path_remove_now(path, err);
    stat_forget_all();
    return ok;
}

/* (unlink takes a name away at once here, whoever has the file open.) */
void mg_path_add_trash(const char *dir) { (void)dir; }

static bool path_rmdir_now(const char *path, int *err)
{
    if (mg_path_is_foreign(path)) return mg_foreign_remove(path, true, err);
    if (rmdir(path) != 0) { SET_ERR(); return false; }
    return true;
}

bool mg_path_rmdir(const char *path, int *err)
{
    bool ok = path_rmdir_now(path, err);
    stat_forget_all();
    return ok;
}

static bool path_rename_now(const char *from, const char *to, int *err)
{
    if (mg_path_is_foreign(from) || mg_path_is_foreign(to)) return mg_foreign_rename(from, to, err);
#if defined(__QNXNTO__)
    if (AGAIN(rename(from, to)) != 0) {
        /*
         * POSIX's rename of a folder replaces one that is there and empty; QNX's refuses (EEXIST). The empty one is taken
         * away and the rename made again; one with something in it stays, and the rename fails as POSIX says (ENOTEMPTY).
         */
        struct stat a, b;
        int e = errno;
        if ((e == EEXIST || e == ENOTEMPTY || e == EBUSY) && lstat(from, &a) == 0 && S_ISDIR(a.st_mode) && lstat(to, &b) == 0 && S_ISDIR(b.st_mode)) {
            if (rmdir(to) != 0) {
                if (err) *err = MG_E_NOTEMPTY;
                return false;
            }
            if (rename(from, to) == 0) return true;
            e = errno;
        }
        errno = e;
        SET_ERR();
        return false;
    }
#else
    if (AGAIN(rename(from, to)) != 0) { SET_ERR(); return false; }
#endif
    return true;
}

bool mg_path_rename(const char *from, const char *to, int *err)
{
    bool ok = path_rename_now(from, to, err);
    stat_forget_all();
    return ok;
}

/* chmod's write bits as the owner's write bit (the other bits as they were). A foreign file keeps whatever its owner gives it. */
static bool path_set_writable_now(const char *path, bool writable, int *err)
{
    struct stat s;
    if (mg_path_is_foreign(path)) return true;
    if (AGAIN(stat(path, &s)) != 0) { SET_ERR(); return false; }
    if (S_ISDIR(s.st_mode)) return true;
    if (chmod(path, writable ? (s.st_mode & 07777) | S_IWUSR : (s.st_mode & 07777) & ~(mode_t)(S_IWUSR | S_IWGRP | S_IWOTH)) != 0) {
        SET_ERR();
        return false;
    }
    return true;
}

bool mg_path_set_writable(const char *path, bool writable, int *err)
{
    bool ok = path_set_writable_now(path, writable, err);
    stat_forget_all();
    return ok;
}

#if defined(__QNXNTO__)
/*
 * A directory's descriptor, a foreign one's from its owner: MG_E_NOTDIR when what is there is no directory (an open of a
 * file succeeds here, where opendir would have refused it).
 */
static int qnx_dir_open(const char *path, bool foreign, int *err)
{
    struct stat s;
    int dfd = foreign ? foreign_fd(path, MG_O_READ, MG_FOREIGN_DIR, err) : open(path, O_RDONLY | O_CLOEXEC);
    if (dfd < 0) {
        if (!foreign) SET_ERR();
        return -1;
    }
    if (fstat(dfd, &s) == 0 && !S_ISDIR(s.st_mode)) {
        close(dfd);
        if (err) *err = MG_E_NOTDIR;
        return -1;
    }
    return dfd;
}

typedef void (*qnx_entry_fn)(const char *name, const mg_stat *st, void *ctx);

/*
 * Each entry of a directory but . and .., with its stat (NULL for one gone meanwhile): QNX 6.6 has no fstatat, but a read
 * of a directory's descriptor with _readx(_IO_XFLAG_DIR_EXTRA_HINT) brings each entry's stat along after its name
 * (struct dirent_extra_stat; the QNX6 file system gives _DTYPE_LSTAT for every entry, measured: probe/dirextra.c). An
 * entry without one, or a link (an lstat, where the entry's target is wanted), is asked by its path: through its owner
 * for a foreign folder. A foreign name is given back as the app named it (mg_name_from_host).
 */
static void qnx_dir_each(int dfd, const char *path, bool foreign, qnx_entry_fn fn, void *ctx)
{
    u64 buf[1024];
    ssize_t n;
    while ((n = _readx(dfd, buf, sizeof buf, _IO_XTYPE_NONE | _IO_XFLAG_DIR_EXTRA_HINT, NULL, 0)) > 0) {
        ssize_t off = 0;
        off_t prev = -1, before;
        while (off < n) {
            struct dirent *d = (struct dirent *)((u8 *)buf + off);
            struct dirent_extra *x;
            const struct stat *got = NULL;
            mg_stat st;
            bool have = false;
            char *name;
            if (d->d_reclen <= 0) break;
            off += d->d_reclen;
            /* (A seek to an entry's d_offset reads on from the entry after it: the one before's is where this one is.) */
            before = prev;
            prev = d->d_offset;
            if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..")) continue;
            for (x = _DEXTRA_FIRST(d); _DEXTRA_VALID(x, d); x = _DEXTRA_NEXT(x)) {
                const struct stat *xs = &((const struct dirent_extra_stat *)x)->d_stat;
                if (x->d_type == _DTYPE_STAT || (x->d_type == _DTYPE_LSTAT && !S_ISLNK(xs->st_mode))) {
                    got = xs;
                    break;
                }
            }
            /*
             * The last entry of a read can come without its stat, when the buffer had no room left for it (measured: one
             * in 300). Read again from that entry instead, where it comes first and whole (measured: probe/dirextra.c).
             */
            if (!got && off == n && before >= 0 && lseek(dfd, before, SEEK_SET) == before) break;
            memset(&st, 0, sizeof(st));
            if (got) {
                fill_stat(got, &st);
                have = true;
            } else if (foreign) {
                char sub[PATH_MAX];
                int se = 0;
                have = (size_t)snprintf(sub, sizeof sub, "%s/%s", path, d->d_name) < sizeof sub && mg_path_stat(sub, &st, &se);
            } else {
                struct stat s;
                if (qnx_stat_in(path, d->d_name, &s) == 0) {
                    fill_stat(&s, &st);
                    have = true;
                }
            }
            name = mg_strdup(d->d_name);
            if (foreign) mg_name_from_host(name);
            fn(name, have ? &st : NULL, ctx);
            free(name);
        }
    }
}

typedef struct { mg_dir_cb cb; void *user; } list_ctx;
static void list_entry(const char *name, const mg_stat *st, void *ctx)
{
    list_ctx *c = (list_ctx *)ctx;
    c->cb(name, st && st->is_dir, c->user);
}

typedef struct { mg_dir_stat_cb cb; void *user; } list_stat_ctx;
/* (An entry gone between the read and its stat is left out, as Linux's fstatat leaves it.) */
static void list_stat_entry(const char *name, const mg_stat *st, void *ctx)
{
    list_stat_ctx *c = (list_stat_ctx *)ctx;
    mg_stat copy;
    if (!st) return;
    copy = *st;
    if (copy.is_dir) copy.size = 0;
    c->cb(name, &copy, c->user);
}
#endif

bool mg_path_list(const char *path, mg_dir_cb cb, void *user, int *err)
{
    DIR *d;
    struct dirent *e;
    bool foreign = mg_path_is_foreign(path);
#if defined(__QNXNTO__)
    {
        /* QNX 6.6 has no fdopendir and no fstatat: the directory's descriptor read whole (qnx_dir_each). */
        list_ctx c;
        int dfd = qnx_dir_open(path, foreign, err);
        if (dfd < 0) return false;
        c.cb = cb;
        c.user = user;
        qnx_dir_each(dfd, path, foreign, list_entry, &c);
        close(dfd);
        return true;
    }
    (void)d;
    (void)e;
#else
    if (foreign) {
        /* A foreign directory is read through the descriptor its owner hands over, which the DIR then owns. */
        int fd = foreign_fd(path, MG_O_READ, MG_FOREIGN_DIR, err);
        if (fd < 0) return false;
        d = fdopendir(fd);
        if (!d) {
            SET_ERR();
            close(fd);
            return false;
        }
    } else {
        d = opendir(path);
        if (!d) { SET_ERR(); return false; }
    }
#endif
    while ((e = readdir(d)) != NULL) {
        bool is_dir;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
#if defined(__QNXNTO__)
        /* QNX's struct dirent carries no d_type; stat the entry by full path. */
        {
            struct stat s;
            is_dir = qnx_stat_in(path, e->d_name, &s) == 0 && S_ISDIR(s.st_mode);
        }
#else
        is_dir = e->d_type == DT_DIR;
        if (e->d_type == DT_UNKNOWN || e->d_type == DT_LNK) {
            /* (Asked of the directory itself, not by path: a foreign one has no path to ask by.) */
            struct stat s;
            is_dir = fstatat(dirfd(d), e->d_name, &s, 0) == 0 && S_ISDIR(s.st_mode);
        }
#endif
        if (foreign) {
            /* Its names were given to its owner as Windows takes them (mg_host.h); the app has them back as it named them. */
            char *name = mg_strdup(e->d_name);
            mg_name_from_host(name);
            cb(name, is_dir, user);
            free(name);
            continue;
        }
        cb(e->d_name, is_dir, user);
    }
    closedir(d);
    return true;
}

/* (Here each entry is asked of the directory, fstatat: what Linux's listing gives is the names alone, and a stat by the
   directory's descriptor costs no lookup of the path.) An entry gone between the two is left out. */
bool mg_path_list_stat(const char *path, mg_dir_stat_cb cb, void *user, int *err)
{
    DIR *d;
    struct dirent *e;
    bool foreign = mg_path_is_foreign(path);
#if defined(__QNXNTO__)
    {
        /*
         * QNX: the directory itself by its descriptor, the entries' stats from one read of it (qnx_dir_each) -- a foreign
         * folder's owner is asked once, for the descriptor, as fdopendir and fstatat let Linux do it.
         */
        struct stat s;
        mg_stat st;
        list_stat_ctx c;
        int dfd = qnx_dir_open(path, foreign, err);
        if (dfd < 0) return false;
        if (fstat(dfd, &s) == 0) {
            memset(&st, 0, sizeof(st));
            fill_stat(&s, &st);
            st.size = 0;
            st.id = (u64)s.st_ino ^ ((u64)s.st_dev << 40);
            if (!st.id) st.id = 1;
            cb(".", &st, user);
        }
        c.cb = cb;
        c.user = user;
        qnx_dir_each(dfd, path, foreign, list_stat_entry, &c);
        close(dfd);
        return true;
    }
    (void)d;
    (void)e;
#else
    if (foreign) {
        int fd = foreign_fd(path, MG_O_READ, MG_FOREIGN_DIR, err);
        if (fd < 0) return false;
        d = fdopendir(fd);
        if (!d) {
            SET_ERR();
            close(fd);
            return false;
        }
    } else {
        d = opendir(path);
        if (!d) { SET_ERR(); return false; }
    }
#endif
    {
        /* The directory itself first, its id its device's and its inode's. */
        struct stat s;
        mg_stat st;
        if (fstat(dirfd(d), &s) == 0) {
            memset(&st, 0, sizeof(st));
            fill_stat(&s, &st);
            st.size = 0;
            st.id = (u64)s.st_ino ^ ((u64)s.st_dev << 40);
            if (!st.id) st.id = 1;
            cb(".", &st, user);
        }
    }
    while ((e = readdir(d)) != NULL) {
        struct stat s;
        mg_stat st;
        char *name;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
#if defined(__QNXNTO__)
        if (qnx_stat_in(path, e->d_name, &s) != 0) continue;
#else
        if (fstatat(dirfd(d), e->d_name, &s, 0) != 0) continue;
#endif
        memset(&st, 0, sizeof(st));
        fill_stat(&s, &st);
        if (st.is_dir) st.size = 0;
        name = mg_strdup(e->d_name);
        if (foreign) mg_name_from_host(name);
        cb(name, &st, user);
        free(name);
    }
    closedir(d);
    return true;
}

bool mg_map_open(mg_map *m, const char *path)
{
    struct stat s;
    int fd = mg_path_is_foreign(path) ? foreign_fd(path, MG_O_READ, MG_FOREIGN_FILE, NULL) : open(path, O_RDONLY | O_CLOEXEC);
    void *p;
    memset(m, 0, sizeof(*m));
    if (fd < 0) return false;
    if (fstat(fd, &s) != 0 || s.st_size <= 0) { close(fd); return false; }
    p = mmap(NULL, (size_t)s.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return false;
    m->data = (const u8 *)p;
    m->size = (u64)s.st_size;
    return true;
}

bool mg_path_space(const char *path, u64 *total, u64 *available)
{
    struct statvfs s;
    if (mg_path_is_foreign(path) || statvfs(path, &s) != 0) return false;
    *total = (u64)s.f_blocks * s.f_frsize;
    *available = (u64)s.f_bavail * s.f_frsize;
    return true;
}

void mg_map_close(mg_map *m)
{
    if (m->data) munmap((void *)m->data, (size_t)m->size);
    memset(m, 0, sizeof(*m));
}

/* ---------------------------------------------------------------- sockets
 *
 * Non-blocking BSD sockets. One thread of the host's waits on all of them at
 * once, edge-triggered (epoll with EPOLLET): every change of any socket's
 * state wakes it, and it tells whoever mg_sock_set_notify named. What holds
 * at a given moment is poll()'s answer with no wait.
 */
struct mg_sock {
    int fd;
    int family, type;
    /*
     * SO_REUSEPORT where the kernel has none (before Linux 3.9: the phones of Android 4.4 and some of 5): asked for, kept
     * here, and a datagram socket shares its port by SO_REUSEADDR, as Linux's UDP does with it and Windows' host does
     * (issue #90); reuseaddr is what the app asked of that one.
     */
    bool reuseport, reuseaddr;
#if defined(__QNXNTO__)
    struct mg_sock *peer;              /* the other end of a loopback connection in this process (pair_*), or NULL */
    struct mg_sock *next_waiting;      /* in g_pair_waiting while its connection may be accepted here */
    u8 local[16];                      /* its own address, as pair_key makes it, while waiting */
    u16 local_port;
#endif
};

static volatile int g_no_reuseport;    /* 1 once the kernel refused SO_REUSEPORT */


#if defined(__QNXNTO__)
/*
 * Loopback connections within the process. Linux puts what is sent over loopback TCP in the receiver's queue before send
 * returns; QNX's io-pkt does it on a thread of its own a moment later, so code that sends and at once asks whether the
 * other end is readable (a select over both, mg_net_tests.c:896) is told no. Both ends of such a connection are known
 * here when both are this process's: a connect to a loopback address leaves the socket waiting (g_pair_waiting) with its
 * own address, and an accept whose peer is that address pairs the two. A send on one of a pair then waits, at most 20 ms
 * and usually a few microseconds, until the other end is readable -- as Linux has it by then.
 */
static pthread_mutex_t g_pair_lock = PTHREAD_MUTEX_INITIALIZER;
static mg_sock *g_pair_waiting;

/* An address as one key: IPv4 and IPv4 mapped into IPv6 alike; false for one that is not loopback. */
static bool pair_key(const struct sockaddr *sa, u8 key[16], u16 *port)
{
    memset(key, 0, 16);
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *a = (const struct sockaddr_in *)sa;
        memcpy(key + 12, &a->sin_addr, 4);
        *port = a->sin_port;
        return key[12] == 127;
    }
    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)sa;
        static const u8 mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff }, one[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
        *port = a->sin6_port;
        if (!memcmp(&a->sin6_addr, mapped, 12)) {
            memcpy(key + 12, (const u8 *)&a->sin6_addr + 12, 4);
            return key[12] == 127;
        }
        memcpy(key, &a->sin6_addr, 16);
        return !memcmp(key, one, 16);
    }
    return false;
}

static void pair_unwait_locked(mg_sock *k)
{
    mg_sock **at;
    for (at = &g_pair_waiting; *at; at = &(*at)->next_waiting)
        if (*at == k) {
            *at = k->next_waiting;
            k->next_waiting = NULL;
            return;
        }
}

/* After a connect of a stream socket: waiting to be paired, when it went to a loopback address. */
static void pair_connecting(mg_sock *k, const struct sockaddr *to)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    u8 key[16];
    u16 port;
    if (k->type != MG_SOCK_STREAM || !pair_key(to, key, &port)) return;
    if (getsockname(k->fd, (struct sockaddr *)&ss, &len) != 0 || !pair_key((const struct sockaddr *)&ss, k->local, &k->local_port)) return;
    pthread_mutex_lock(&g_pair_lock);
    pair_unwait_locked(k);
    k->next_waiting = g_pair_waiting;
    g_pair_waiting = k;
    pthread_mutex_unlock(&g_pair_lock);
}

/* An accepted connection whose peer is a socket of this process waiting: the two paired. */
static void pair_accepted(mg_sock *a, const struct sockaddr *peer)
{
    u8 key[16];
    u16 port;
    mg_sock *k;
    if (a->type != MG_SOCK_STREAM || !pair_key(peer, key, &port)) return;
    pthread_mutex_lock(&g_pair_lock);
    for (k = g_pair_waiting; k; k = k->next_waiting)
        if (k->local_port == port && !memcmp(k->local, key, 16)) {
            pair_unwait_locked(k);
            k->peer = a;
            a->peer = k;
            break;
        }
    pthread_mutex_unlock(&g_pair_lock);
}

static void pair_forget(mg_sock *k)
{
    pthread_mutex_lock(&g_pair_lock);
    pair_unwait_locked(k);
    if (k->peer) k->peer->peer = NULL;
    k->peer = NULL;
    pthread_mutex_unlock(&g_pair_lock);
}

/* After a send on one of a pair: the other end readable, or 20 ms gone. */
static void pair_delivered(mg_sock *k)
{
    struct pollfd p;
    int fd = -1;
    pthread_mutex_lock(&g_pair_lock);
    if (k->peer) fd = k->peer->fd;
    pthread_mutex_unlock(&g_pair_lock);
    if (fd < 0) return;
    p.fd = fd;
    p.events = POLLIN;
    p.revents = 0;
    (void)poll(&p, 1, 20);
}
#endif

static pthread_once_t g_watch_once = PTHREAD_ONCE_INIT;
static void (*volatile g_sock_notify)(void);
void mg_sock_set_notify(void (*changed)(void)) { g_sock_notify = changed; }

#if defined(__QNXNTO__)
/*
 * QNX has no epoll. A watcher thread poll()s every registered socket (level-triggered) and calls changed() after any
 * wakeup. A self-pipe lets mg_sock_open / mg_sock_close wake the poll so a new or closed socket is picked up at once; the
 * registry (g_watch_fds) is the list of live socket fds, rebuilt into the pollfd set each loop. Level-triggered poll may
 * would return at once for as long as a socket stays ready (and one that can be written to nearly always is): the watcher
 * would spin on a core. So EPOLLET is done by hand: each socket has the events still to be told of (g_watch_armed), and
 * one that came is no longer asked for until somebody finds it not there -- mg_sock_ready, which every wait on a socket
 * calls first, under the descriptors' lock, asks for what it did not find again (watch_arm). An error or a hang-up, which
 * poll reports whatever is asked, takes the socket out of the wait until then.
 */
#define WATCH_EVENTS (POLLIN | POLLOUT | POLLPRI | POLLRDHUP)
static mg_lock g_watch_lock;
static int *g_watch_fds, *g_watch_armed;
static int g_watch_n, g_watch_cap;
static int g_watch_wake[2] = { -1, -1 };

#ifndef POLLRDHUP
#define POLLRDHUP 0
#endif

static void watch_wake(void)
{
    char b = 1;
    if (g_watch_wake[1] >= 0) { ssize_t r = write(g_watch_wake[1], &b, 1); (void)r; }
}

static void watch_add(int fd)
{
    mg_lock_acquire(&g_watch_lock);
    if (g_watch_n == g_watch_cap) {
        g_watch_cap = g_watch_cap ? g_watch_cap * 2 : 16;
        g_watch_fds = (int *)mg_realloc(g_watch_fds, sizeof(int) * (size_t)g_watch_cap);
        g_watch_armed = (int *)mg_realloc(g_watch_armed, sizeof(int) * (size_t)g_watch_cap);
    }
    g_watch_armed[g_watch_n] = WATCH_EVENTS;
    g_watch_fds[g_watch_n++] = fd;
    mg_lock_release(&g_watch_lock);
    watch_wake();
}

static void watch_del(int fd)
{
    int i;
    mg_lock_acquire(&g_watch_lock);
    for (i = 0; i < g_watch_n; i++)
        if (g_watch_fds[i] == fd) {
            g_watch_n--;
            g_watch_fds[i] = g_watch_fds[g_watch_n];
            g_watch_armed[i] = g_watch_armed[g_watch_n];
            break;
        }
    mg_lock_release(&g_watch_lock);
    watch_wake();
}

/* Events of a socket to be told of again (those mg_sock_ready did not find); the watcher woken if that is news. */
static void watch_arm(int fd, int events)
{
    int i;
    bool news = false;
    mg_lock_acquire(&g_watch_lock);
    for (i = 0; i < g_watch_n; i++)
        if (g_watch_fds[i] == fd) {
            news = (g_watch_armed[i] | events) != g_watch_armed[i];
            g_watch_armed[i] |= events;
            break;
        }
    mg_lock_release(&g_watch_lock);
    if (news) watch_wake();
}

static void *watch_main(void *arg)
{
    struct pollfd *pf = NULL;
    int cap = 0;
    sigset_t all;
    (void)arg;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    for (;;) {
        int n = 0, i, r;
        mg_lock_acquire(&g_watch_lock);
        if (g_watch_n + 1 > cap) {
            cap = g_watch_n + 1 + 16;
            pf = (struct pollfd *)mg_realloc(pf, sizeof(*pf) * (size_t)cap);
        }
        pf[n].fd = g_watch_wake[0];
        pf[n].events = POLLIN;
        pf[n].revents = 0;
        n++;
        for (i = 0; i < g_watch_n; i++) {
            if (!g_watch_armed[i]) continue;
            pf[n].fd = g_watch_fds[i];
            pf[n].events = (short)g_watch_armed[i];
            pf[n].revents = 0;
            n++;
        }
        mg_lock_release(&g_watch_lock);
        r = poll(pf, (nfds_t)n, -1);
        if (r > 0) {
            /* What came is not asked for again until it is found gone (watch_arm). */
            mg_lock_acquire(&g_watch_lock);
            for (i = 1; i < n; i++) {
                int k;
                if (!pf[i].revents) continue;
                for (k = 0; k < g_watch_n; k++)
                    if (g_watch_fds[k] == pf[i].fd) {
                        if (pf[i].revents & (POLLERR | POLLHUP | POLLNVAL)) g_watch_armed[k] = 0;
                        else g_watch_armed[k] &= ~(int)pf[i].revents;
                        break;
                    }
            }
            mg_lock_release(&g_watch_lock);
        }
        if (r < 0 && errno != EINTR) {
            mg_err("host: the wait on the sockets failed (errno %d): nobody waiting on a socket is told of a change any more", errno);
            return NULL;
        }
        if (pf[0].revents & POLLIN) {
            char buf[64];
            while (read(g_watch_wake[0], buf, sizeof(buf)) > 0) { }
        }
        if (r > 0 && g_sock_notify) g_sock_notify();
    }
}

static void watch_start(void)
{
    pthread_t t;
    pthread_attr_t a;
    mg_lock_init(&g_watch_lock);
    if (pipe(g_watch_wake) != 0) {
        mg_err("host: the socket watcher's wake pipe could not be made (errno %d)", errno);
        g_watch_wake[0] = g_watch_wake[1] = -1;
    } else {
        fcntl(g_watch_wake[0], F_SETFL, fcntl(g_watch_wake[0], F_GETFL, 0) | O_NONBLOCK);
        fcntl(g_watch_wake[0], F_SETFD, FD_CLOEXEC);
        fcntl(g_watch_wake[1], F_SETFD, FD_CLOEXEC);
    }
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, watch_main, NULL) != 0) mg_err("host: the thread that waits on the sockets could not be started");
    pthread_attr_destroy(&a);
}
#else
static int g_watch_fd = -1;

static void *watch_main(void *arg)
{
    struct epoll_event ev[32];
    sigset_t all;
    (void)arg;
    /* (The signals the layer sends are for the app's threads.) */
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    for (;;) {
        int n = epoll_wait(g_watch_fd, ev, 32, -1);
        if (n < 0 && errno != EINTR) {
            mg_err("host: the wait on the sockets failed (errno %d): nobody waiting on a socket is told of a change any more", errno);
            return NULL;
        }
        if (n > 0 && g_sock_notify) g_sock_notify();
    }
}

static void watch_start(void)
{
    pthread_t t;
    pthread_attr_t a;
    g_watch_fd = epoll_create1(EPOLL_CLOEXEC);
    if (g_watch_fd < 0) {
        mg_err("host: epoll_create1 failed (errno %d): nobody waiting on a socket is told of a change", errno);
        return;
    }
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, watch_main, NULL) != 0) mg_err("host: the thread that waits on the sockets could not be started");
    pthread_attr_destroy(&a);
}
#endif

static int net_err(int e)
{
    switch (e) {
    case 0: return MG_NE_OK;
    case EAGAIN: return MG_NE_AGAIN;
    case EINPROGRESS: return MG_NE_INPROGRESS;
    case EALREADY: return MG_NE_ALREADY;
    case EISCONN: return MG_NE_ISCONN;
    case ENOTCONN: return MG_NE_NOTCONN;
    case ECONNREFUSED: return MG_NE_CONNREFUSED;
    case ECONNRESET: return MG_NE_CONNRESET;
    case ECONNABORTED: return MG_NE_CONNABORTED;
    case ETIMEDOUT: return MG_NE_TIMEDOUT;
    case ENETUNREACH: return MG_NE_NETUNREACH;
    case EHOSTUNREACH: case EHOSTDOWN: return MG_NE_HOSTUNREACH;
    case ENETDOWN: return MG_NE_NETDOWN;
    case ENETRESET: return MG_NE_NETRESET;
    case EADDRINUSE: return MG_NE_ADDRINUSE;
    case EADDRNOTAVAIL: return MG_NE_ADDRNOTAVAIL;
    case EAFNOSUPPORT: case EPFNOSUPPORT: return MG_NE_AFNOSUPPORT;
    case EPROTONOSUPPORT: case EPROTOTYPE: return MG_NE_PROTONOSUPPORT;
    case ESOCKTNOSUPPORT: return MG_NE_SOCKTNOSUPPORT;
    case EOPNOTSUPP: return MG_NE_OPNOTSUPP;
    case ENOPROTOOPT: return MG_NE_NOPROTOOPT;
    case EINVAL: return MG_NE_INVAL;
    case EACCES: case EPERM: return MG_NE_ACCES;
    case EMSGSIZE: return MG_NE_MSGSIZE;
    case ENOBUFS: case ENOMEM: return MG_NE_NOBUFS;
    case EMFILE: case ENFILE: return MG_NE_MFILE;
    case ESHUTDOWN: return MG_NE_SHUTDOWN;
    case EPIPE: return MG_NE_PIPE;
    case EDESTADDRREQ: return MG_NE_DESTADDRREQ;
    case EFAULT: return MG_NE_FAULT;
    default: return MG_NE_IO;
    }
}

static socklen_t addr_to_native(const mg_sockaddr *a, struct sockaddr_storage *ss)
{
    memset(ss, 0, sizeof(*ss));
    if (a->family == MG_AF_INET) {
        struct sockaddr_in *in = (struct sockaddr_in *)ss;
        in->sin_family = AF_INET;
        in->sin_port = htons(a->port);
        memcpy(&in->sin_addr, a->addr, 4);
        return sizeof(*in);
    }
    if (a->family == MG_AF_INET6) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)ss;
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(a->port);
        in6->sin6_flowinfo = a->flowinfo;
        memcpy(&in6->sin6_addr, a->addr, 16);
        in6->sin6_scope_id = a->scope_id;
        return sizeof(*in6);
    }
    return 0;
}

static void addr_from_native(const struct sockaddr *sa, socklen_t len, mg_sockaddr *a)
{
    memset(a, 0, sizeof(*a));
    if (!sa) return;
    if (sa->sa_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in = (const struct sockaddr_in *)sa;
        a->family = MG_AF_INET;
        a->port = ntohs(in->sin_port);
        memcpy(a->addr, &in->sin_addr, 4);
    } else if (sa->sa_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *)sa;
        a->family = MG_AF_INET6;
        a->port = ntohs(in6->sin6_port);
        a->flowinfo = in6->sin6_flowinfo;
        memcpy(a->addr, &in6->sin6_addr, 16);
        a->scope_id = in6->sin6_scope_id;
    }
}

static mg_sock *sock_wrap(int fd, int family, int type)
{
    mg_sock *k = (mg_sock *)mg_alloc(sizeof(*k));
#if defined(__QNXNTO__)
    /* QNX socket()/accept4() ignore SOCK_NONBLOCK/SOCK_CLOEXEC (defined 0);
     * apply them here so every wrapped socket is non-blocking + close-on-exec. */
    {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl != -1) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
#endif
    pthread_once(&g_watch_once, watch_start);
#if defined(__QNXNTO__)
    watch_add(fd);
#else
    {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLOUT | EPOLLPRI | EPOLLRDHUP | EPOLLET;
        if (g_watch_fd >= 0) epoll_ctl(g_watch_fd, EPOLL_CTL_ADD, fd, &ev);
    }
#endif
    k->fd = fd;
    k->family = family;
    k->type = type;
    k->reuseport = k->reuseaddr = false;
    return k;
}

mg_sock *mg_sock_open(int family, int type, int protocol, int *err)
{
    int af = family == MG_AF_INET ? AF_INET : family == MG_AF_INET6 ? AF_INET6 : 0;
    int st = type == MG_SOCK_STREAM ? SOCK_STREAM : type == MG_SOCK_DGRAM ? SOCK_DGRAM : type == MG_SOCK_RAW ? SOCK_RAW : 0, fd;
    if (!af || !st) {
        *err = !af ? MG_NE_AFNOSUPPORT : MG_NE_SOCKTNOSUPPORT;
        return NULL;
    }
    fd = socket(af, st | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
    if (fd < 0) {
        *err = net_err(errno);
        return NULL;
    }
    if (af == AF_INET6) {
        int off = 0;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
    }
    return sock_wrap(fd, family, type);
}

void mg_sock_close(mg_sock *k)
{
    if (!k) return;
#if defined(__QNXNTO__)
    pair_forget(k);
    watch_del(k->fd);
#else
    if (g_watch_fd >= 0) epoll_ctl(g_watch_fd, EPOLL_CTL_DEL, k->fd, NULL);
#endif
    close(k->fd);
    free(k);
}

bool mg_sock_bind(mg_sock *k, const mg_sockaddr *a, int *err)
{
    struct sockaddr_storage ss;
    socklen_t len = addr_to_native(a, &ss);
    if (!len) {
        *err = MG_NE_AFNOSUPPORT;
        return false;
    }
    if (bind(k->fd, (const struct sockaddr *)&ss, len) != 0) {
        *err = net_err(errno);
        return false;
    }
    return true;
}

bool mg_sock_listen(mg_sock *k, int backlog, int *err)
{
    if (listen(k->fd, backlog < 1 ? 1 : backlog) != 0) {
        *err = net_err(errno);
        return false;
    }
    return true;
}

mg_sock *mg_sock_accept(mg_sock *k, mg_sockaddr *peer, int *err)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
#if defined(__QNXNTO__)
    int fd = accept(k->fd, (struct sockaddr *)&ss, &len);  /* sock_wrap sets O_NONBLOCK+FD_CLOEXEC */
#else
    int fd = accept4(k->fd, (struct sockaddr *)&ss, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#endif
    if (fd < 0) {
        *err = net_err(errno == EWOULDBLOCK ? EAGAIN : errno);
        return NULL;
    }
    if (peer) addr_from_native((const struct sockaddr *)&ss, len, peer);
#if defined(__QNXNTO__)
    {
        mg_sock *a = sock_wrap(fd, k->family, k->type);
        if (a) pair_accepted(a, (const struct sockaddr *)&ss);
        return a;
    }
#else
    return sock_wrap(fd, k->family, k->type);
#endif
}

bool mg_sock_connect(mg_sock *k, const mg_sockaddr *a, int *err)
{
    struct sockaddr_storage ss;
    socklen_t len;
    if (!a->family) {
        memset(&ss, 0, sizeof(ss));
        ss.ss_family = AF_UNSPEC;
        len = sizeof(struct sockaddr);
    } else if (!(len = addr_to_native(a, &ss))) {
        *err = MG_NE_AFNOSUPPORT;
        return false;
    }
    if (connect(k->fd, (const struct sockaddr *)&ss, len) == 0) {
#if defined(__QNXNTO__)
        pair_connecting(k, (const struct sockaddr *)&ss);
#endif
        return true;
    }
    *err = net_err(errno);
#if defined(__QNXNTO__)
    if (errno == EINPROGRESS) pair_connecting(k, (const struct sockaddr *)&ss);
#endif
    return false;
}

static int native_flags(int flags)
{
    return ((flags & MG_MSG_PEEK) ? MSG_PEEK : 0) | ((flags & MG_MSG_OOB) ? MSG_OOB : 0) | ((flags & MG_MSG_DONTROUTE) ? MSG_DONTROUTE : 0);
}

i32 mg_sock_send(mg_sock *k, const void *buf, u32 n, int flags, const mg_sockaddr *to, int *err)
{
    struct sockaddr_storage ss;
    socklen_t len = 0;
    ssize_t r;
    BEFORE_SYSTEM_READ(buf, n);
    if (to && !(len = addr_to_native(to, &ss))) {
        *err = MG_NE_AFNOSUPPORT;
        return -1;
    }
    r = sendto(k->fd, buf, n, native_flags(flags) | MSG_NOSIGNAL | MSG_DONTWAIT, to ? (const struct sockaddr *)&ss : NULL, len);
    if (r < 0) {
        *err = net_err(errno == EWOULDBLOCK ? EAGAIN : errno);
        return -1;
    }
#if defined(__QNXNTO__)
    if (r > 0 && k->peer) pair_delivered(k);
#endif
    return (i32)r;
}

i32 mg_sock_recv(mg_sock *k, void *buf, u32 n, int flags, mg_sockaddr *from, int *said, int *err)
{
    struct sockaddr_storage ss;
    struct iovec iov;
    struct msghdr m;
    ssize_t r;
    memset(&m, 0, sizeof(m));
    memset(&ss, 0, sizeof(ss));
    BEFORE_SYSTEM_WRITE(buf, n);
    iov.iov_base = buf;
    iov.iov_len = n;
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    if (from) {
        m.msg_name = &ss;
        m.msg_namelen = sizeof(ss);
    }
    if (said) *said = 0;
    r = recvmsg(k->fd, &m, native_flags(flags) | MSG_DONTWAIT);
    if (r < 0) {
        *err = net_err(errno == EWOULDBLOCK ? EAGAIN : errno);
        return -1;
    }
    if (said && (m.msg_flags & MSG_TRUNC)) *said = MG_MSG_TRUNCATED;
    if (from) addr_from_native((const struct sockaddr *)&ss, m.msg_namelen, from);
    return (i32)r;
}

bool mg_sock_shutdown(mg_sock *k, int how, int *err)
{
    if (shutdown(k->fd, how == 0 ? SHUT_RD : how == 1 ? SHUT_WR : SHUT_RDWR) != 0) {
        *err = net_err(errno);
        return false;
    }
    return true;
}

bool mg_sock_name(mg_sock *k, bool peer, mg_sockaddr *a, int *err)
{
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    int r = peer ? getpeername(k->fd, (struct sockaddr *)&ss, &len) : getsockname(k->fd, (struct sockaddr *)&ss, &len);
    if (r != 0) {
        *err = net_err(errno);
        return false;
    }
    addr_from_native((const struct sockaddr *)&ss, len, a);
    if (!a->family) a->family = k->family;
    return true;
}

int mg_sock_ready(mg_sock *k)
{
    struct pollfd p;
    int out = 0;
    bool rdhup = false;
    p.fd = k->fd;
    p.events = POLLIN | POLLOUT | POLLPRI | POLLRDHUP;
    p.revents = 0;
#if defined(__QNXNTO__)
    if (poll(&p, 1, 0) < 0) p.revents = 0;
    /* What is not there now is to be told of when it comes (the watcher's EPOLLET by hand). */
    if (!(p.revents & (POLLERR | POLLHUP | POLLNVAL))) watch_arm(k->fd, WATCH_EVENTS & ~(int)p.revents);
    /*
     * QNX's stack (NetBSD's) has no POLLRDHUP and no POLLERR for a socket: a stream whose peer is done, and one with an
     * error pending (a connection refused), are only readable. A peek tells which: 0 is the end of the stream, an error
     * other than "nothing yet" or "not connected" (a listener's) is the pending one -- left pending, as MSG_PEEK leaves
     * so_error there for SO_ERROR to say.
     */
    if ((p.revents & POLLIN) && k->type == MG_SOCK_STREAM) {
        char b;
        ssize_t got = recv(k->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
        if (got == 0) rdhup = true;
        else if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOTCONN && errno != EINVAL && errno != EOPNOTSUPP && errno != EINTR)
            p.revents |= POLLERR;
    }
    if (!p.revents) return 0;
#else
    if (poll(&p, 1, 0) <= 0) return 0;
#endif
    if (p.revents & (POLLIN | POLLPRI)) out |= MG_SOCK_IN;
    if (p.revents & POLLOUT) out |= MG_SOCK_OUT;
    if (p.revents & POLLERR) out |= MG_SOCK_ERR;
    if (p.revents & POLLHUP) out |= MG_SOCK_HUP;
    if ((p.revents & POLLRDHUP) || rdhup) out |= MG_SOCK_RDHUP;
    return out;
}

int mg_sock_error(mg_sock *k)
{
    int e = 0;
    socklen_t len = sizeof(e);
    if (getsockopt(k->fd, SOL_SOCKET, SO_ERROR, &e, &len) != 0) return MG_NE_OK;
    return net_err(e);
}

i32 mg_sock_pending(mg_sock *k)
{
    int n = 0;
    return ioctl(k->fd, FIONREAD, &n) == 0 ? n : 0;
}

bool mg_sock_at_mark(mg_sock *k)
{
    int at = 0;
    return ioctl(k->fd, SIOCATMARK, &at) == 0 && at;
}

static int option_of(int option, int *level)
{
    *level = SOL_SOCKET;
    switch (option) {
    case MG_SO_REUSEADDR: return SO_REUSEADDR;
    case MG_SO_KEEPALIVE: return SO_KEEPALIVE;
    case MG_SO_BROADCAST: return SO_BROADCAST;
    case MG_SO_OOBINLINE: return SO_OOBINLINE;
    case MG_SO_RCVBUF: return SO_RCVBUF;
    case MG_SO_SNDBUF: return SO_SNDBUF;
    case MG_SO_DONTROUTE: return SO_DONTROUTE;
    case MG_SO_LINGER: return SO_LINGER;
#ifdef SO_REUSEPORT
    case MG_SO_REUSEPORT: return SO_REUSEPORT;
#endif
    }
    *level = IPPROTO_TCP;
    switch (option) {
    case MG_TCP_NODELAY: return TCP_NODELAY;
    case MG_TCP_KEEPIDLE: return TCP_KEEPIDLE;
    case MG_TCP_KEEPINTVL: return TCP_KEEPINTVL;
    case MG_TCP_KEEPCNT: return TCP_KEEPCNT;
    case MG_TCP_MAXSEG: return TCP_MAXSEG;
    }
    *level = IPPROTO_IP;
    switch (option) {
    case MG_IP_TOS: return IP_TOS;
    case MG_IP_TTL: return IP_TTL;
    case MG_IP_MULTICAST_TTL: return IP_MULTICAST_TTL;
    case MG_IP_MULTICAST_LOOP: return IP_MULTICAST_LOOP;
    case MG_IP_MULTICAST_IF: return IP_MULTICAST_IF;
    }
    *level = IPPROTO_IPV6;
    switch (option) {
    case MG_IPV6_V6ONLY: return IPV6_V6ONLY;
    case MG_IPV6_UNICAST_HOPS: return IPV6_UNICAST_HOPS;
    case MG_IPV6_MULTICAST_HOPS: return IPV6_MULTICAST_HOPS;
    case MG_IPV6_MULTICAST_LOOP: return IPV6_MULTICAST_LOOP;
    case MG_IPV6_MULTICAST_IF: return IPV6_MULTICAST_IF;
    case MG_IPV6_TCLASS: return IPV6_TCLASS;
    }
    return -1;
}

bool mg_sock_set(mg_sock *k, int option, int value, int *err)
{
    int level, name = option_of(option, &level), r, shared;
    if (name < 0) {
        *err = MG_NE_NOPROTOOPT;
        return false;
    }
    if (option == MG_SO_REUSEPORT && !g_no_reuseport) {
        if (setsockopt(k->fd, level, name, &value, sizeof(value)) == 0) return true;
        if (errno != ENOPROTOOPT) {
            *err = net_err(errno);
            return false;
        }
        g_no_reuseport = 1;
    }
    if (option == MG_SO_REUSEPORT || (option == MG_SO_REUSEADDR && g_no_reuseport)) {
        if (option == MG_SO_REUSEPORT) k->reuseport = value != 0;
        else k->reuseaddr = value != 0;
        shared = k->reuseaddr || (k->reuseport && k->type == MG_SOCK_DGRAM);
        if (setsockopt(k->fd, SOL_SOCKET, SO_REUSEADDR, &shared, sizeof(shared)) != 0) {
            *err = net_err(errno);
            return false;
        }
        return true;
    }
    if (option == MG_SO_REUSEADDR) k->reuseaddr = value != 0;
    if (option == MG_SO_LINGER) {
        struct linger lg;
        lg.l_onoff = value >= 0;
        lg.l_linger = value < 0 ? 0 : value;
        r = setsockopt(k->fd, level, name, &lg, sizeof(lg));
    } else if (option == MG_IP_MULTICAST_IF) {
        struct in_addr a;
        memcpy(&a, &value, 4);
        r = setsockopt(k->fd, level, name, &a, sizeof(a));
    } else {
        r = setsockopt(k->fd, level, name, &value, sizeof(value));
#if defined(__QNXNTO__) && defined(SO_REUSEPORT)
        /*
         * Linux lets datagram sockets that all ask for SO_REUSEADDR share a port (mDNS receivers on 5353); QNX's BSD stack
         * shares a unicast one only with SO_REUSEPORT. Asked for both there.
         */
        if (r == 0 && option == MG_SO_REUSEADDR && k->type == MG_SOCK_DGRAM)
            r = setsockopt(k->fd, SOL_SOCKET, SO_REUSEPORT, &value, sizeof(value));
#endif
    }
    if (r != 0) {
        *err = net_err(errno);
        return false;
    }
    return true;
}

bool mg_sock_get(mg_sock *k, int option, int *value, int *err)
{
    int level, name = option_of(option, &level), v = 0;
    socklen_t len = sizeof(v);
    if (name < 0) {
        *err = MG_NE_NOPROTOOPT;
        return false;
    }
    if (g_no_reuseport && (option == MG_SO_REUSEPORT || option == MG_SO_REUSEADDR)) {
        /* (As asked: the kernel's SO_REUSEADDR may stand for SO_REUSEPORT, above.) */
        *value = option == MG_SO_REUSEPORT ? k->reuseport : k->reuseaddr;
        return true;
    }
    if (option == MG_SO_LINGER) {
        struct linger lg;
        len = sizeof(lg);
        memset(&lg, 0, sizeof(lg));
        if (getsockopt(k->fd, level, name, &lg, &len) != 0) {
            *err = net_err(errno);
            return false;
        }
        *value = lg.l_onoff ? lg.l_linger : -1;
        return true;
    }
    if (getsockopt(k->fd, level, name, &v, &len) != 0) {
        *err = net_err(errno);
        return false;
    }
    *value = len == 1 ? (v & 0xFF) : v;
    return true;
}

bool mg_sock_multicast(mg_sock *k, bool join, const mg_sockaddr *group, const mg_sockaddr *iface, u32 index, int *err)
{
    int r;
    if (group->family == MG_AF_INET) {
#if defined(__QNXNTO__)
        /* QNX has no struct ip_mreqn (no imr_ifindex); use ip_mreq with the
         * interface address (or INADDR_ANY) instead of an interface index. */
        struct ip_mreq m;
        memset(&m, 0, sizeof(m));
        memcpy(&m.imr_multiaddr, group->addr, 4);
        if (iface && iface->family == MG_AF_INET) memcpy(&m.imr_interface, iface->addr, 4);
        (void)index;
#else
        struct ip_mreqn m;
        memset(&m, 0, sizeof(m));
        memcpy(&m.imr_multiaddr, group->addr, 4);
        if (iface && iface->family == MG_AF_INET) memcpy(&m.imr_address, iface->addr, 4);
        m.imr_ifindex = (int)index;
#endif
        r = setsockopt(k->fd, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, &m, sizeof(m));
    } else if (group->family == MG_AF_INET6) {
        struct ipv6_mreq m;
        memset(&m, 0, sizeof(m));
        memcpy(&m.ipv6mr_multiaddr, group->addr, 16);
        m.ipv6mr_interface = index;
        r = setsockopt(k->fd, IPPROTO_IPV6, join ? IPV6_ADD_MEMBERSHIP : IPV6_DROP_MEMBERSHIP, &m, sizeof(m));
    } else {
        *err = MG_NE_AFNOSUPPORT;
        return false;
    }
    if (r != 0) {
        *err = net_err(errno);
        return false;
    }
    return true;
}

/* ---------------------------------------------------- names and interfaces */

static int eai_of(int e)
{
    switch (e) {
    case EAI_NONAME: return MG_EAI_NONAME;
    case EAI_AGAIN: return MG_EAI_AGAIN;
    case EAI_FAIL: return MG_EAI_FAIL;
#ifdef EAI_NODATA
    case EAI_NODATA: return MG_EAI_NODATA;
#endif
    case EAI_FAMILY: return MG_EAI_FAMILY;
    case EAI_MEMORY: return MG_EAI_MEMORY;
    case EAI_SYSTEM: return MG_EAI_SYSTEM;
    default: return MG_EAI_FAIL;
    }
}

#ifdef __BIONIC__
/*
 * Linux's resolution where this host is a program of bionic's: the arm64 tests' (tools/build-tests.sh arm64 links them with
 * the NDK's static libc and runs them on Linux under qemu-aarch64). Bionic's getaddrinfo asks Android's netd
 * (/dev/socket/dnsproxyd) and then its own resolver, whose name servers netd would have given it; Linux has neither, and
 * every name -- "localhost" too, whose file bionic looks for at /system/etc/hosts -- came back EAI_NODATA (ECONNREFUSED):
 * the DnsResolver test's "localhost" had no A record under arm64 alone, from its first run. Here a name is looked for as
 * glibc does: /etc/hosts first, then the name servers of /etc/resolv.conf over UDP, an A and an AAAA question as the family
 * asks; NXDOMAIN is no such name, an answer without addresses no data, and no server that answered "could not tell".
 */
static void linux_add(mg_sockaddr **out, int *got, int *cap, int family, const void *addr)
{
    mg_sockaddr a;
    int i;
    memset(&a, 0, sizeof(a));
    a.family = family;
    memcpy(a.addr, addr, family == MG_AF_INET ? 4 : 16);
    for (i = 0; i < *got; i++)
        if ((*out)[i].family == a.family && !memcmp((*out)[i].addr, a.addr, sizeof(a.addr))) return;
    if (*got == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *out = (mg_sockaddr *)mg_realloc(*out, sizeof(**out) * (size_t)*cap);
    }
    (*out)[(*got)++] = a;
}

/* The name without a dot at its end, for comparing. */
static void linux_bare_name(const char *name, char *out, size_t size)
{
    size_t n;
    mg_strlcpy(out, name, size);
    n = strlen(out);
    if (n > 1 && out[n - 1] == '.') out[n - 1] = 0;
}

/* /etc/hosts: every address of a line that names `name` (any letters' case), of the family asked; whether any line named it. */
static bool linux_hosts(const char *name, int family, mg_sockaddr **out, int *got, int *cap, char **canonical)
{
    char line[512], want[256];
    bool named = false;
    FILE *f = fopen("/etc/hosts", "r");
    if (!f) return false;
    linux_bare_name(name, want, sizeof(want));
    while (fgets(line, sizeof(line), f)) {
        char *save = NULL, *tok, *hash = strchr(line, '#'), *first = NULL;
        unsigned char bin[16];
        int fam;
        bool match = false;
        if (hash) *hash = 0;
        tok = strtok_r(line, " \t\r\n", &save);
        if (!tok) continue;
        if (inet_pton(AF_INET, tok, bin) == 1) fam = MG_AF_INET;
        else if (inet_pton(AF_INET6, tok, bin) == 1) fam = MG_AF_INET6;
        else continue;
        while ((tok = strtok_r(NULL, " \t\r\n", &save)) != NULL) {
            if (!first) first = tok;
            if (!strcasecmp(tok, want)) match = true;
        }
        if (!match) continue;
        named = true;
        if (canonical && !*canonical && first) *canonical = mg_strdup(first);
        if (!family || family == fam) linux_add(out, got, cap, fam, bin);
    }
    fclose(f);
    return named;
}

/* A question of `type` for `name` as a resolver sends it; its length, 0 for a name with no form on the wire. */
static int linux_dns_question(const char *name, u16 id, u16 type, u8 *q, int cap)
{
    int at = 12;
    const char *s = name;
    if (cap < 12 + 255 + 4) return 0;
    memset(q, 0, 12);
    q[0] = (u8)(id >> 8);
    q[1] = (u8)id;
    q[2] = 0x01;                                  /* recursion desired */
    q[5] = 1;                                     /* one question */
    while (*s) {
        const char *dot = strchr(s, '.');
        int len = dot ? (int)(dot - s) : (int)strlen(s);
        if (len < 1 || len > 63 || at + 1 + len > 12 + 254) return 0;
        q[at++] = (u8)len;
        memcpy(q + at, s, (size_t)len);
        at += len;
        s += len;
        if (*s == '.') s++;
    }
    q[at++] = 0;
    q[at++] = (u8)(type >> 8);
    q[at++] = (u8)type;
    q[at++] = 0;
    q[at++] = 1;                                  /* IN */
    return at;
}

/* Past a name in a message (labels, or a pointer that ends it); -1 when it runs off the end. */
static int linux_dns_skip_name(const u8 *m, int n, int at)
{
    while (at < n) {
        u8 len = m[at];
        if (!len) return at + 1;
        if ((len & 0xC0) == 0xC0) return at + 2 <= n ? at + 2 : -1;
        at += 1 + len;
    }
    return -1;
}

enum { LINUX_DNS_NONE, LINUX_DNS_FOUND, LINUX_DNS_NODATA, LINUX_DNS_NXDOMAIN };

/* One question to the name servers of /etc/resolv.conf in turn, two tries each, two seconds a try: what the first that answered said. */
static int linux_dns_ask(const char *name, u16 type, mg_sockaddr **out, int *got, int *cap)
{
    char servers[4][48];
    u8 q[300], m[1500];
    int nservers = mg_net_dns_servers(servers, 4), qlen, s, i, tries;
    u16 id = (u16)(mg_time_monotonic_ns() ^ (u64)type);
    qlen = linux_dns_question(name, id, type, q, (int)sizeof(q));
    if (!qlen) return LINUX_DNS_NXDOMAIN;
    for (s = 0; s < nservers; s++) {
        struct sockaddr_storage ss;
        socklen_t sl;
        int fd;
        memset(&ss, 0, sizeof(ss));
        if (inet_pton(AF_INET, servers[s], &((struct sockaddr_in *)&ss)->sin_addr) == 1) {
            ((struct sockaddr_in *)&ss)->sin_family = AF_INET;
            ((struct sockaddr_in *)&ss)->sin_port = htons(53);
            sl = sizeof(struct sockaddr_in);
        } else if (inet_pton(AF_INET6, servers[s], &((struct sockaddr_in6 *)&ss)->sin6_addr) == 1) {
            ((struct sockaddr_in6 *)&ss)->sin6_family = AF_INET6;
            ((struct sockaddr_in6 *)&ss)->sin6_port = htons(53);
            sl = sizeof(struct sockaddr_in6);
        } else {
            continue;
        }
        fd = socket(ss.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) continue;
        for (tries = 0; tries < 2; tries++) {
            struct pollfd p;
            int n, at, an, rcode;
            if (sendto(fd, q, (size_t)qlen, 0, (struct sockaddr *)&ss, sl) != qlen) break;
            p.fd = fd;
            p.events = POLLIN;
            if (poll(&p, 1, 2000) != 1) continue;
            n = (int)recv(fd, m, sizeof(m), 0);
            if (n < 12 || m[0] != q[0] || m[1] != q[1] || !(m[2] & 0x80)) continue;
            close(fd);
            rcode = m[3] & 0xF;
            if (rcode == 3) return LINUX_DNS_NXDOMAIN;
            if (rcode != 0) return LINUX_DNS_NONE;
            an = (m[6] << 8) | m[7];
            at = linux_dns_skip_name(m, n, 12);
            at = at < 0 ? -1 : at + 4;
            for (i = 0; i < an && at >= 0 && at <= n; i++) {
                int rtype, rlen;
                at = linux_dns_skip_name(m, n, at);
                if (at < 0 || at + 10 > n) break;
                rtype = (m[at] << 8) | m[at + 1];
                rlen = (m[at + 8] << 8) | m[at + 9];
                at += 10;
                if (at + rlen > n) break;
                if (rtype == 1 && rlen == 4) linux_add(out, got, cap, MG_AF_INET, m + at);
                else if (rtype == 28 && rlen == 16) linux_add(out, got, cap, MG_AF_INET6, m + at);
                at += rlen;
            }
            return *got ? LINUX_DNS_FOUND : LINUX_DNS_NODATA;
        }
        close(fd);
    }
    return LINUX_DNS_NONE;
}

static int linux_resolve(const char *name, int family, mg_sockaddr **addrs, int *count, char **canonical)
{
    mg_sockaddr *out = NULL;
    int got = 0, cap = 0, a = LINUX_DNS_NODATA, aaaa = LINUX_DNS_NODATA;
    char bare[256];
    if (!linux_hosts(name, family, &out, &got, &cap, canonical)) {
        linux_bare_name(name, bare, sizeof(bare));
        if (family != MG_AF_INET) aaaa = linux_dns_ask(bare, 28, &out, &got, &cap);
        if (family != MG_AF_INET6) a = linux_dns_ask(bare, 1, &out, &got, &cap);
        if (!got) {
            free(out);
            if (a == LINUX_DNS_NXDOMAIN || aaaa == LINUX_DNS_NXDOMAIN) return MG_EAI_NONAME;
            if (a == LINUX_DNS_NONE && aaaa == LINUX_DNS_NONE) return MG_EAI_AGAIN;
            return MG_EAI_NODATA;
        }
        if (canonical && !*canonical) *canonical = mg_strdup(bare);
    } else if (!got) {
        free(out);
        if (canonical) {
            free(*canonical);
            *canonical = NULL;
        }
        return MG_EAI_NODATA;
    }
    *addrs = out;
    *count = got;
    return MG_EAI_OK;
}
#endif

/* The host's resolver as the C library has it: getaddrinfo (glibc's, on Linux). */
static int libc_resolve(const char *name, int family, int flags, mg_sockaddr **addrs, int *count, char **canonical)
{
    struct addrinfo hints, *res = NULL, *ai;
    mg_sockaddr *out = NULL;
    int e, got = 0, cap = 0, i;
    *addrs = NULL;
    *count = 0;
    if (canonical) *canonical = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family == MG_AF_INET ? AF_INET : family == MG_AF_INET6 ? AF_INET6 : AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = ((flags & MG_RESOLVE_CANONICAL) ? AI_CANONNAME : 0) | ((flags & MG_RESOLVE_ADDRCONFIG) ? AI_ADDRCONFIG : 0);
    e = getaddrinfo(name, NULL, &hints, &res);
    if (e) return eai_of(e);
    for (ai = res; ai; ai = ai->ai_next) {
        mg_sockaddr a;
        addr_from_native(ai->ai_addr, ai->ai_addrlen, &a);
        if (!a.family) continue;
        for (i = 0; i < got && memcmp(&out[i], &a, sizeof(a)); i++) { }
        if (i < got) continue;
        if (got == cap) {
            cap = cap ? cap * 2 : 8;
            out = (mg_sockaddr *)mg_realloc(out, sizeof(*out) * (size_t)cap);
        }
        out[got++] = a;
    }
    if (canonical && res && res->ai_canonname) *canonical = mg_strdup(res->ai_canonname);
    freeaddrinfo(res);
    if (!got) {
        free(out);
        if (canonical) {
            free(*canonical);
            *canonical = NULL;
        }
        return MG_EAI_NODATA;
    }
    *addrs = out;
    *count = got;
    return MG_EAI_OK;
}

int mg_net_resolve(const char *name, int family, int flags, mg_sockaddr **addrs, int *count, char **canonical)
{
    *addrs = NULL;
    *count = 0;
    if (canonical) *canonical = NULL;
#ifdef __BIONIC__
#if defined(MG_HOST_ANDROID)
    /*
     * A phone: bionic's own resolver, through netd, which has the phone's networks' name servers. Without it every name
     * was EAI_AGAIN on a phone -- no /etc/resolv.conf there -- and an app said it had no network (VK on an Xperia Z Ultra).
     * Below, a bionic program on plain Linux (the tests under qemu), which has no netd.
     */
    if (mg_android_has_netd()) return libc_resolve(name, family, flags, addrs, count, canonical);
#endif
    (void)flags;
    (void)libc_resolve;
    return linux_resolve(name, family, addrs, count, canonical);
#else
    return libc_resolve(name, family, flags, addrs, count, canonical);
#endif
}

int mg_net_name_of(const mg_sockaddr *a, char *name, size_t size)
{
    struct sockaddr_storage ss;
    socklen_t len = addr_to_native(a, &ss);
    int e;
    if (!len) return MG_EAI_FAMILY;
    e = getnameinfo((const struct sockaddr *)&ss, len, name, (socklen_t)size, NULL, 0, NI_NAMEREQD);
    return e ? eai_of(e) : MG_EAI_OK;
}

/* (`family` the address's: a BSD stack, QNX's, leaves the netmask's own family 0.) */
static int prefix_of(const struct sockaddr *mask, int family)
{
    const u8 *b;
    int n = 0, len, i;
    if (!mask) return 0;
    if (mask->sa_family) family = mask->sa_family;
    if (family == AF_INET) {
        b = (const u8 *)&((const struct sockaddr_in *)mask)->sin_addr;
        len = 4;
    } else if (family == AF_INET6) {
        b = (const u8 *)&((const struct sockaddr_in6 *)mask)->sin6_addr;
        len = 16;
    } else {
        return 0;
    }
    for (i = 0; i < len; i++)
        for (int bit = 7; bit >= 0 && ((b[i] >> bit) & 1); bit--) n++;
    return n;
}

/* The name servers of /etc/resolv.conf, in its order, each once. */
int mg_net_dns_servers(char (*out)[48], int max)
{
    char line[256];
    int n = 0, i;
    FILE *f = fopen("/etc/resolv.conf", "r");
#if defined(MG_HOST_ANDROID)
    /* (A phone has none: its properties name them.) */
    if (!f) return mg_android_dns_servers(out, max);
#endif
    if (!f) return 0;
    while (n < max && fgets(line, sizeof(line), f)) {
        char addr[64];
        unsigned char probe[16];
        bool seen = false;
        if (sscanf(line, " nameserver %63s", addr) != 1) continue;
        if (inet_pton(AF_INET, addr, probe) != 1 && inet_pton(AF_INET6, addr, probe) != 1) continue;
        for (i = 0; i < n && !seen; i++) seen = !strcmp(out[i], addr);
        if (!seen) mg_strlcpy(out[n++], addr, sizeof(out[0]));
    }
    fclose(f);
    return n;
}

static int interfaces_now(mg_netif *out, int max)
{
    struct ifaddrs *list = NULL, *ifa;
    char names[64][IF_NAMESIZE];
    int n = 0, i, probe;
    if (getifaddrs(&list) != 0) return -1;
    probe = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    for (ifa = list; ifa; ifa = ifa->ifa_next) {
        mg_netif *f = NULL;
        if (!ifa->ifa_name) continue;
        for (i = 0; i < n && i < (int)MG_COUNT(names); i++)
            if (!strcmp(names[i], ifa->ifa_name)) break;
        if (i < n && i < max) f = &out[i];
        if (i == n) {
            if (n < (int)MG_COUNT(names)) mg_strlcpy(names[n], ifa->ifa_name, IF_NAMESIZE);
            if (n < max) {
                struct ifreq rq;
                f = &out[n];
                memset(f, 0, sizeof(*f));
                f->index = if_nametoindex(ifa->ifa_name);
                if (ifa->ifa_flags & IFF_LOOPBACK) f->kind = MG_IF_LOOPBACK;
                else if (!strncmp(ifa->ifa_name, "wl", 2)) f->kind = MG_IF_WIFI;
                else if (!strncmp(ifa->ifa_name, "eth", 3) || !strncmp(ifa->ifa_name, "en", 2)) f->kind = MG_IF_ETHERNET;
                else if (!strncmp(ifa->ifa_name, "rmnet", 5) || !strncmp(ifa->ifa_name, "wwan", 4)) f->kind = MG_IF_CELLULAR;
                else if (!strncmp(ifa->ifa_name, "tun", 3) || !strncmp(ifa->ifa_name, "tap", 3) || !strncmp(ifa->ifa_name, "sit", 3)) f->kind = MG_IF_TUNNEL;
                else f->kind = MG_IF_OTHER;
                if (ifa->ifa_flags & IFF_UP) f->flags |= MG_IFF_UP;
                if (ifa->ifa_flags & IFF_RUNNING) f->flags |= MG_IFF_RUNNING;
                if (ifa->ifa_flags & IFF_MULTICAST) f->flags |= MG_IFF_MULTICAST;
                if (ifa->ifa_flags & IFF_BROADCAST) f->flags |= MG_IFF_BROADCAST;
                if (ifa->ifa_flags & IFF_POINTOPOINT) f->flags |= MG_IFF_POINTOPOINT;
                memset(&rq, 0, sizeof(rq));
                mg_strlcpy(rq.ifr_name, ifa->ifa_name, sizeof(rq.ifr_name));
                f->mtu = probe >= 0 && ioctl(probe, SIOCGIFMTU, &rq) == 0 ? (u32)rq.ifr_mtu : 1500;
            }
            n++;
        }
        if (!f || !ifa->ifa_addr) continue;
#if defined(__QNXNTO__)
        if (ifa->ifa_addr->sa_family == AF_LINK) {
            /* BSD link-level address: sockaddr_dl, the hardware address at LLADDR() of length sdl_alen (net/if_dl.h). */
            const struct sockaddr_dl *dl = (const struct sockaddr_dl *)ifa->ifa_addr;
            if (dl->sdl_alen > 0 && (size_t)dl->sdl_alen <= sizeof(f->hw)) {
                memcpy(f->hw, CLLADDR(dl), dl->sdl_alen);
                f->hw_len = dl->sdl_alen;
            }
        } else if (f->naddrs < MG_NETIF_ADDRS) {
#else
        if (ifa->ifa_addr->sa_family == AF_PACKET) {
            const struct sockaddr_ll *ll = (const struct sockaddr_ll *)ifa->ifa_addr;
            if (ll->sll_halen > 0 && ll->sll_halen <= sizeof(f->hw)) {
                memcpy(f->hw, ll->sll_addr, ll->sll_halen);
                f->hw_len = ll->sll_halen;
            }
        } else if (f->naddrs < MG_NETIF_ADDRS) {
#endif
            mg_sockaddr a;
            addr_from_native(ifa->ifa_addr, ifa->ifa_addr->sa_family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in), &a);
            if (!a.family) continue;
            f->addrs[f->naddrs].addr = a;
            f->addrs[f->naddrs].prefix = prefix_of(ifa->ifa_netmask, ifa->ifa_addr ? ifa->ifa_addr->sa_family : 0);
            f->naddrs++;
        }
    }
    if (probe >= 0) close(probe);
    freeifaddrs(list);
    return n;
}

/*
 * The interfaces as they were at most a second ago, as on Windows (mg_host_win32.c): each listing is getifaddrs, an
 * if_nametoindex and an ioctl an interface, and what an app asks of them asks for the whole list (if_nametoindex,
 * NetworkInterface) -- Play Store's main thread spent up to a third of its native time in if_nametoindex and ioctlFlags
 * on the Leap while it started. An interface that comes or goes is seen a second later at most.
 */
#define IFS_KEPT 64
static pthread_mutex_t g_ifs_lock = PTHREAD_MUTEX_INITIALIZER;
static mg_netif g_ifs[IFS_KEPT];
static int g_nifs = -1;
static u64 g_ifs_at;

int mg_net_interfaces(mg_netif *out, int max)
{
    u64 now = mg_time_monotonic_ns();
    int n;
    pthread_mutex_lock(&g_ifs_lock);
    if (g_nifs < 0 || now - g_ifs_at >= 1000000000ull) {
        g_nifs = interfaces_now(g_ifs, IFS_KEPT);
        g_ifs_at = now;
    }
    n = g_nifs;
    if (n > 0 && max > 0) memcpy(out, g_ifs, sizeof(mg_netif) * (size_t)(n < max ? (n < IFS_KEPT ? n : IFS_KEPT) : (max < IFS_KEPT ? max : IFS_KEPT)));
    /* (A failure is asked about again the next time.) */
    if (n < 0) g_nifs = -1;
    pthread_mutex_unlock(&g_ifs_lock);
    /* (More than are kept, for a caller that has room for more: listed for it.) */
    if (n > IFS_KEPT && max > IFS_KEPT) n = interfaces_now(out, max);
    return n;
}

/* ------------------------------------------------------ host shared libraries */

void *mg_dl_open(const char *name) { return dlopen(name, RTLD_NOW | RTLD_LOCAL); }
void *mg_dl_sym(void *lib, const char *name) { return dlsym(lib, name); }
void *mg_dl_open_file(const char *path) { return dlopen(path, RTLD_NOW | RTLD_LOCAL); }
bool mg_host_setenv(const char *name, const char *value) { return setenv(name, value, 1) == 0; }
bool mg_host_getenv(const char *name, char *out, size_t size)
{
    const char *value = getenv(name);
    if (!value || !size) return false;
    mg_strlcpy(out, value, size);
    return true;
}
/* (No DLL of the host's own here has a C runtime of its own to give a standard error to.) */
bool mg_host_stderr_to_log_begin(const char *prefix) { (void)prefix; return false; }
void mg_host_stderr_to_log_end(void) {}
void mg_host_stderr_watch(void (*fn)(const char *line)) { (void)fn; }
void mg_host_exception_counts(u32 out[MG_EXC_KINDS]) { memset(out, 0, sizeof(u32) * MG_EXC_KINDS); }
bool mg_host_core_clocks(char *out, size_t size) { (void)out; (void)size; return false; }

bool mg_host_module_at(mg_addr address, char *name, size_t size, mg_addr *base)
{
    Dl_info info;
    const char *file;
    if (!dladdr((void *)address, &info) || !info.dli_fname) return false;
    file = strrchr(info.dli_fname, '/');
    snprintf(name, size, "%s", file ? file + 1 : info.dli_fname);
    if (base) *base = (mg_addr)info.dli_fbase;
    return true;
}

bool mg_host_export_near(mg_addr address, char *name, size_t size, mg_addr *at)
{
    Dl_info info;
    if (!size || !dladdr((void *)address, &info) || !info.dli_sname || !info.dli_saddr) return false;
    snprintf(name, size, "%s", info.dli_sname);
    if (at) *at = (mg_addr)info.dli_saddr;
    return true;
}

bool mg_host_module_stamp(mg_addr address, u32 *stamp)
{
    (void)address;
    (void)stamp;
    return false;
}

bool mg_host_repair_known_fault(mg_fault *f)
{
    (void)f;
    return false;
}

bool mg_host_module_dump(const char *name, const char *path, mg_addr *base, size_t *size)
{
    (void)name; (void)path; (void)base; (void)size;
    return false;
}

bool mg_host_probe_breakpoints(char *out, size_t size)
{
    snprintf(out, size, "not probed on this host");
    return false;
}

/* ------------------------------------------------------------------- misc */

bool mg_host_address_space(u32 *free_mb, u32 *largest_free_mb, u32 *reserved_mb, u32 *committed_mb)
{
    (void)free_mb; (void)largest_free_mb; (void)reserved_mb; (void)committed_mb;
    return false;
}

/* (The addresses kept in reserve, mg_host.h: anywhere here, the tests' own -- the space is not walked -- reserved with no access.) */
#define RESERVES 4
static struct {
    void *at;
    u32 mb;
} g_reserves[RESERVES];
static u32 g_reserve_count, g_reserve_mb;
static pthread_mutex_t g_reserve_lock = PTHREAD_MUTEX_INITIALIZER;

static bool reserve_take_locked(u32 mb, bool again)
{
    void *p;
    int i;
    if (!mb || mb >= 1024) return false;
    for (i = 0; i < RESERVES && g_reserves[i].at; i++) { }
    if (i == RESERVES) return false;
    p = mmap(NULL, (size_t)mb << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MG_RESERVE_EXTRA, -1, 0);
    if (p == MAP_FAILED) return false;
    g_reserves[i].at = p;
    g_reserves[i].mb = mb;
    mg_info("host: %u MB of addresses kept in reserve%s at %p: given to an allocation that finds no room, and it is tried again there",
            (unsigned)mb, again ? " again" : "", p);
    return true;
}

void mg_host_reserve_want(u32 count, u32 mb)
{
    pthread_mutex_lock(&g_reserve_lock);
    g_reserve_count = count > RESERVES ? RESERVES : count;
    g_reserve_mb = mb;
    pthread_mutex_unlock(&g_reserve_lock);
}

u32 mg_host_reserve_refill(void)
{
    static bool given_once;
    u32 held = 0, taken = 0;
    int i;
    pthread_mutex_lock(&g_reserve_lock);
    for (i = 0; i < RESERVES; i++) held += g_reserves[i].at != NULL;
    while (held + taken < g_reserve_count && reserve_take_locked(g_reserve_mb, given_once)) taken++;
    given_once = true;
    pthread_mutex_unlock(&g_reserve_lock);
    return taken;
}

bool mg_host_reserve_take(u32 mb)
{
    bool ok;
    pthread_mutex_lock(&g_reserve_lock);
    ok = reserve_take_locked(mb, false);
    pthread_mutex_unlock(&g_reserve_lock);
    return ok;
}

bool mg_host_reserve_free_for(u64 bytes, const char *why)
{
    const u32 want = (u32)((bytes + ((u64)8 << 20) + ((u64)8 << 20) - 1) >> 23) * 8;
    u32 mb = 0, left = 0;
    int i, pick = -1;
    void *p = NULL;
    pthread_mutex_lock(&g_reserve_lock);
    for (i = 0; i < RESERVES; i++)
        if (g_reserves[i].at && ((u64)g_reserves[i].mb << 20) >= bytes && (pick < 0 || g_reserves[i].mb < g_reserves[pick].mb)) pick = i;
    if (g_reserve_count && want > g_reserve_mb && want < 1024) g_reserve_mb = want;
    if (pick >= 0) {
        p = g_reserves[pick].at;
        mb = g_reserves[pick].mb;
        munmap(p, (size_t)mb << 20);
        g_reserves[pick].at = NULL;
        g_reserves[pick].mb = 0;
    }
    for (i = 0; i < RESERVES; i++) left += g_reserves[i].mb;
    pthread_mutex_unlock(&g_reserve_lock);
    if (!p) return false;
    mg_info("host: %u MB of addresses kept in reserve given back for %s (%llu KB); %u MB still kept", (unsigned)mb, why ? why : "an allocation",
            (unsigned long long)(bytes >> 10), (unsigned)left);
    return true;
}

/* (As Windows': the block at the reserve's top, made accessible where it lies; the whole megabytes below kept, the rest unmapped.) */
void *mg_host_reserve_carve(u64 bytes, const char *why)
{
    const u64 size = (bytes + 0xFFFF) & ~(u64)0xFFFF;
    const u32 want = (u32)((bytes + ((u64)8 << 20) + ((u64)8 << 20) - 1) >> 23) * 8;
    u32 mb = 0, rest_mb = 0, left = 0;
    int i, pick = -1;
    u8 *at = NULL, *p = NULL;
    if (!bytes) return NULL;
    pthread_mutex_lock(&g_reserve_lock);
    for (i = 0; i < RESERVES; i++)
        if (g_reserves[i].at && ((u64)g_reserves[i].mb << 20) >= size && (pick < 0 || g_reserves[i].mb < g_reserves[pick].mb)) pick = i;
    if (g_reserve_count && want > g_reserve_mb && want < 1024) g_reserve_mb = want;
    if (pick >= 0) {
        at = (u8 *)g_reserves[pick].at;
        mb = g_reserves[pick].mb;
        p = at + ((size_t)mb << 20) - (size_t)size;
        rest_mb = (u32)((((u64)mb << 20) - size) >> 20);
        if (mprotect(p, (size_t)size, PROT_READ | PROT_WRITE) != 0) {
            munmap(at, (size_t)mb << 20);
            p = NULL;
            rest_mb = 0;
        } else if ((u8 *)at + ((size_t)rest_mb << 20) < p) {
            munmap(at + ((size_t)rest_mb << 20), (size_t)(p - (at + ((size_t)rest_mb << 20))));
        }
        g_reserves[pick].at = rest_mb ? at : NULL;
        g_reserves[pick].mb = rest_mb;
    }
    for (i = 0; i < RESERVES; i++) left += g_reserves[i].mb;
    pthread_mutex_unlock(&g_reserve_lock);
    if (!at) return NULL;
    mg_info("host: %u MB of addresses kept in reserve given to %s (%llu KB), at its top: %u MB of it kept in reserve still, %u MB in all",
            (unsigned)mb, why ? why : "an allocation", (unsigned long long)(bytes >> 10), (unsigned)rest_mb, (unsigned)left);
    return p;
}

u32 mg_host_reserve_held(u32 *count)
{
    u32 mb = 0, n = 0;
    int i;
    pthread_mutex_lock(&g_reserve_lock);
    for (i = 0; i < RESERVES; i++)
        if (g_reserves[i].at) {
            mb += g_reserves[i].mb;
            n++;
        }
    pthread_mutex_unlock(&g_reserve_lock);
    if (count) *count = n;
    return mb;
}

u32 mg_thread_live_count(void) { return 0; }

bool mg_host_address_census(mg_host_address_kinds *k, mg_address_whose_fn whose)
{
    (void)k;
    (void)whose;
    return false;
}

u64 mg_host_reserved_in(const void *base, size_t size)
{
    (void)base;
    (void)size;
    return 0;
}

u64 mg_host_combined_bytes(u32 *count)
{
    if (count) *count = 0;
    return 0;
}

bool mg_host_gpu_memory(void *device, u32 *budget_mb, u32 *used_mb)
{
    (void)device; (void)budget_mb; (void)used_mb;
    return false;
}

bool mg_host_gpu_adapter(char *name, size_t size, u32 *vendor)
{
    if (size) name[0] = 0;
    *vendor = 0;
    return false;
}

bool mg_host_keyed_mutex(void *mutex, bool acquire, u32 ms)
{
    (void)mutex; (void)acquire; (void)ms;
    return false;
}

bool mg_host_free_stretches(u32 *mb, int n)
{
    (void)mb; (void)n;
    return false;
}

void mg_host_set_address_whose(mg_address_whose_fn whose) { (void)whose; }

void mg_host_address_map(const char *why, bool always)
{
    (void)why; (void)always;
}

u32 mg_host_d3d11_removed_reason(void *device)
{
    (void)device;
    return 0;
}

bool mg_host_d3d11_options(void *device, bool *constant_buffer_offsets, bool *constant_buffer_partial_updates)
{
    (void)device;
    *constant_buffer_offsets = *constant_buffer_partial_updates = false;
    return false;
}

int mg_host_d3d11_feature_level(void *device)
{
    (void)device;
    return 0;
}

int mg_host_d3d11_hardware_level(void) { return 0; }

void mg_random(void *buf, size_t n)
{
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    size_t got = 0;
    if (fd >= 0) {
        while (got < n) {
            ssize_t r = read(fd, (u8 *)buf + got, n - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
    for (; got < n; got++) ((u8 *)buf)[got] = (u8)rand();
}

void mg_host_print(const char *line)
{
    fputs(line, stderr);
    fputc('\n', stderr);
}

const char *mg_host_name(void)
{
#if defined(__QNXNTO__)
    return "qnx-arm";
#elif defined(__arm__)
    return "linux-arm";
#else
    return "linux";
#endif
}

/* A path's own descriptor plus one, as a foreign path's owner hands one out (mg_host.h): the tests' stand-in of the shell's storage. */
void *mg_host_open_handle(const char *path, int flags, int kind, int *err)
{
    int o = O_RDONLY, fd;
    if (kind == MG_FOREIGN_DIR) {
        o = O_RDONLY | O_DIRECTORY;
    } else if (kind == MG_FOREIGN_FILE) {
        if ((flags & MG_O_READ) && (flags & MG_O_WRITE)) o = O_RDWR;
        else if (flags & MG_O_WRITE) o = O_WRONLY;
        if (flags & MG_O_CREATE) o |= O_CREAT;
        if (flags & MG_O_TRUNC) o |= O_TRUNC;
        if (flags & MG_O_APPEND) o |= O_APPEND;
        if (flags & MG_O_EXCL) o |= O_EXCL;
    }
    fd = AGAIN(open(path, o | O_CLOEXEC, 0666));
    if (fd < 0) {
        switch (errno) {
        case ENOENT: *err = MG_E_NOENT; break;
        case EACCES: case EPERM: *err = MG_E_ACCESS; break;
        case EEXIST: *err = MG_E_EXIST; break;
        case ENOTDIR: *err = MG_E_NOTDIR; break;
        case EISDIR: *err = MG_E_ISDIR; break;
        default: *err = MG_E_IO; break;
        }
        return NULL;
    }
    /* The descriptor plus one, so that no descriptor is NULL. */
    return (void *)(intptr_t)(fd + 1);
}

#endif /* !_WIN32 */
