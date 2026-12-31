#include "mg_ndk.h"

#include <math.h>
#include <stdio.h>

#include "../bionic/mg_bionic.h"
#include "../bionic/mg_fd.h"
#include "../jni/mg_jni.h"
#include "../mg_core.h"
#include "../drivers/mg_java.h"
#include "../run/mg_run.h"
#include "../zip/mg_zip.h"

/* =========================================================== ANativeWindow */

mg_nwindow *mg_nwindow_create(int width, int height)
{
    mg_nwindow *w = (mg_nwindow *)mg_alloc(sizeof(*w));
    w->refs = 1;
    w->width = width;
    w->height = height;
    w->format = 1;                 /* WINDOW_FORMAT_RGBA_8888 */
    return w;
}

void mg_nwindow_acquire(mg_nwindow *w) { if (w) mg_atomic_add(&w->refs, 1); }
void mg_nwindow_release(mg_nwindow *w)
{
    if (!w || mg_atomic_add(&w->refs, -1) != 0) return;
    if (w->ops && w->ops->gone) w->ops->gone(w);
    else free(w);
}

void mg_nwindow_buffer_size(const mg_nwindow *w, int *width, int *height)
{
    int sw = w->width, sh = w->height;
    if (w->ops && w->ops->size) w->ops->size(w, &sw, &sh);
    *width = w->buffer_width > 0 ? w->buffer_width : sw;
    *height = w->buffer_height > 0 ? w->buffer_height : sh;
}

void mg_nwindow_surface_size(const mg_nwindow *w, int *width, int *height)
{
    int sw = w->width, sh = w->height;
    if (w->ops && w->ops->size) w->ops->size(w, &sw, &sh);
    *width = sw;
    *height = sh;
}

bool mg_nwindow_valid(const mg_nwindow *w) { return w && (!w->ops || !w->ops->valid || w->ops->valid(w)); }

/* What Android's window answers once its surface has gone (status_t NO_INIT, -ENODEV): every question and every change refused. */
#define NW_GONE (-19)
#define NW_BAD_VALUE (-22)             /* status_t BAD_VALUE */

static int g_nw_width(mg_nwindow *w) { int a, b; if (!w) return -1; if (!mg_nwindow_valid(w)) return NW_GONE; mg_nwindow_buffer_size(w, &a, &b); return a; }
static int g_nw_height(mg_nwindow *w) { int a, b; if (!w) return -1; if (!mg_nwindow_valid(w)) return NW_GONE; mg_nwindow_buffer_size(w, &a, &b); return b; }
static int g_nw_format(mg_nwindow *w) { return !w ? -1 : !mg_nwindow_valid(w) ? NW_GONE : w->format; }

/*
 * The flag raise-buffers-<N>: a size the app's native code asks its window's buffers for whose longer side is under N pixels
 * is raised to N there, the same shape (its other side even), where the window is that large: what an engine that picks its
 * rendering size by the phone it is told of renders at, if it draws at the size its window says. The size it is asked about
 * after (ANativeWindow_getWidth, the EGL surface's) is the raised one. Asphalt 9 does not: told of a Moto G5 Plus (the flag
 * device-midrange) it asks for 888x499 on the HP Elite x3's 2560x1440, and given 1280x720 it drew its 888x499 into the
 * lower left two thirds of it (its resolution is its GPU profile's render_targetDpi; the flag memory-<MB> chooses its
 * textures instead).
 */
static void raise_buffers_flag(const char *rest, void *user)
{
    long n = strtol(rest, NULL, 10);
    if (n > 0 && n <= 8192) *(int *)user = (int)n;
}

static void raise_buffers(mg_nwindow *w, int *width, int *height)
{
    static int to = -1;
    int sw = w->width, sh = w->height, longer = *width > *height ? *width : *height, nw, nh;
    if (to < 0) {
        int n = 0;
        mg_flags_each("raise-buffers-", raise_buffers_flag, &n);
        to = n;
    }
    if (to <= 0 || *width <= 0 || *height <= 0 || longer >= to) return;
    if (*width >= *height) {
        nw = to;
        nh = (int)(((long long)*height * to / *width + 1) & ~1LL);
    } else {
        nh = to;
        nw = (int)(((long long)*width * to / *height + 1) & ~1LL);
    }
    if (w->ops && w->ops->size) w->ops->size(w, &sw, &sh);
    if (sw > 0 && sh > 0 && (nw > sw || nh > sh)) return;
    mg_info("ndk: the flag raise-buffers-%d: the app's window buffers of %dx%d are %dx%d", to, *width, *height, nw, nh);
    *width = nw;
    *height = nh;
}

static int g_nw_set_geometry(mg_nwindow *w, int width, int height, int format)
{
    if (!w) return -1;
    if (!mg_nwindow_valid(w)) return NW_GONE;
    raise_buffers(w, &width, &height);
    /*
     * The size frames are rendered at from the next buffer on: an EGL surface made after this has it, and on a window of a
     * SurfaceView's one made before has it from its next swap on, as on Android.
     */
    w->buffer_width = width;
    w->buffer_height = height;
    if (format) w->format = format;
    return 0;
}

static int g_nw_lock(mg_nwindow *w, void *buffer, void *dirty)
{
    if (w && w->ops && w->ops->lock) return w->ops->lock(w, buffer, (i32 *)dirty);
    mg_note_once("ANativeWindow_lock: the app's whole window is drawn with OpenGL ES alone here; a software buffer is refused");
    return -1;
}
/*
 * Pictures posted to native windows (ANativeWindow_unlockAndPost) over 10 s, said for each window while they come: a video
 * player that converts its frames itself and posts them into a TextureView's window (TikTok Lite's own) shows its frame
 * rate on the screen here. At most 6 windows a time.
 */
static mg_lock g_posts_lock = MG_LOCK_INIT;
static struct { const mg_nwindow *window; int w, h; i32 n; } g_posts[6];
static u64 g_posts_since_ns;

static void posts_count(const mg_nwindow *win)
{
    u64 now = mg_time_monotonic_ns();
    int i, free_at = -1;
    mg_lock_acquire(&g_posts_lock);
    for (i = 0; i < 6; i++) {
        if (g_posts[i].window == win) break;
        if (!g_posts[i].window && free_at < 0) free_at = i;
    }
    if (i == 6 && free_at >= 0) i = free_at, g_posts[i].window = win, g_posts[i].n = 0;
    if (i < 6) g_posts[i].n++, g_posts[i].w = win->width, g_posts[i].h = win->height;
    if (!g_posts_since_ns) g_posts_since_ns = now;
    if (now - g_posts_since_ns >= 10000000000ull) {
        char line[400];
        size_t k = 0;
        double secs = (double)(now - g_posts_since_ns) / 1e9;
        for (i = 0; i < 6; i++) {
            if (!g_posts[i].window) continue;
            if (g_posts[i].n && k < sizeof(line) - 60)
                k += (size_t)snprintf(line + k, sizeof(line) - k, "%s%dx%d %.1f a second", k ? ", " : "", g_posts[i].w, g_posts[i].h, g_posts[i].n / secs);
            if (!g_posts[i].n) g_posts[i].window = NULL;
            g_posts[i].n = 0;
        }
        line[k] = 0;
        g_posts_since_ns = now;
        mg_lock_release(&g_posts_lock);
        if (k) mg_info("ndk: window posts 10 s: %s", line);
        return;
    }
    mg_lock_release(&g_posts_lock);
}

static int g_nw_unlock(mg_nwindow *w)
{
    if (!w || !w->ops || !w->ops->unlock) return -1;
    posts_count(w);
    return w->ops->unlock(w);
}
static int g_nw_ok(mg_nwindow *w) { (void)w; return 0; }
/*
 * The buffers' dataspace (Android 9: ANativeWindow_setBuffersDataSpace, getBuffersDataSpace; 14: getBuffersDefaultDataSpace),
 * kept and said back; the pictures are shown as they are. Facebook's AV1 decoder looks the setter up with dlsym and does
 * without, but said in the log at each video that it found nothing. And what a window is told of frame rates (11, 12, 14)
 * and asked to allocate ahead (11) changes nothing here.
 */
static int g_nw_set_dataspace(mg_nwindow *w, i32 dataspace)
{
    if (!w) return NW_BAD_VALUE;
    if (!mg_nwindow_valid(w)) return NW_GONE;
    w->dataspace = dataspace;
    return 0;
}
static i32 g_nw_dataspace(mg_nwindow *w) { return !w ? NW_BAD_VALUE : !mg_nwindow_valid(w) ? NW_GONE : w->dataspace; }
static i32 g_nw_default_dataspace(mg_nwindow *w) { return !w ? NW_BAD_VALUE : !mg_nwindow_valid(w) ? NW_GONE : 0; }
static void g_nw_allocate(mg_nwindow *w) { (void)w; }
/* (ANativeWindow_fromSurface is drivers/mg_java_ndk.c's: a driver's Surface carries its window, a SurfaceView's has one made.) */

/* ================================================================= ALooper */

#define POLL_WAKE (-1)
#define POLL_CALLBACK (-2)
#define POLL_TIMEOUT (-3)
#define POLL_ERROR (-4)

typedef struct looper_fd {
    int fd, ident, events;
    mg_addr callback;
    void *data;
} looper_fd;

typedef struct mg_looper {
    volatile i32 refs;
    int wake_fd;
    volatile i32 woken;                /* ALooper_wake asked for since the poll last looked (the descriptor is a kick as well) */
    mg_lock lock;
    looper_fd *fds;
    int nfds, cap;
    looper_fd pending[32];
    int npending;
} mg_looper;

static MG_THREAD_LOCAL mg_looper *t_looper;
static MG_THREAD_LOCAL bool t_java_looper;     /* the thread runs a Java message loop, which polls its looper for it */

static mg_looper *g_looper_prepare(int opts)
{
    (void)opts;
    if (!t_looper) {
        mg_looper *l = (mg_looper *)mg_alloc(sizeof(*l));
        l->refs = 1;
        mg_lock_init(&l->lock);
        l->wake_fd = mg_fd_eventfd(0, 04000);      /* non-blocking */
        t_looper = l;
    }
    return t_looper;
}

/* A thread with a Java Looper has a looper for the asking; any other has one once it has prepared it. */
static mg_looper *g_looper_for_thread(void) { return t_looper || !t_java_looper ? t_looper : g_looper_prepare(0); }

void mg_looper_java_thread(void) { t_java_looper = true; }

static void g_looper_acquire(mg_looper *l) { if (l) mg_atomic_add(&l->refs, 1); }
static void g_looper_release(mg_looper *l)
{
    if (!l || mg_atomic_add(&l->refs, -1) != 0) return;
#ifdef MG_WP81
    /* Only wake_fd belongs to the looper. The app owns the watched descriptors. */
    if (l->wake_fd >= 0) mg_fd_close(l->wake_fd);
    free(l->fds);
    free(l);
#endif
}

#ifdef MG_WP81
void mg_looper_retain(void *l) { g_looper_acquire(l); }
void mg_looper_release(void *l) { g_looper_release(l); }
#endif

/*
 * The looper's thread made to look at its descriptors again: one was added or removed, from whichever thread. Android's
 * looper changes its epoll set for that and wakes nobody; here the descriptors are polled as a list the thread took before it
 * waited, and it is kicked to take the new one -- which it takes, and waits on, without returning: only ALooper_wake is a
 * POLL_WAKE. It returned POLL_WAKE for a kick, and the first ALooper_pollAll of android_native_app_glue's thread, whose own
 * ALooper_addFd of its command pipe had kicked it, answered -1 at once: KOReader's launcher waits there for its activity's
 * window and focus, took the answer for its signal to go, and started its Lua while its MainActivity was still in onCreate
 * (issue #23: under the Java driver its first question to the activity found what onCreate had not made yet, and ended it).
 */
static void looper_kick(mg_looper *l)
{
    u64 one = 1;
    if (l) mg_fd_write(l->wake_fd, &one, 8);
}

static void g_looper_wake(mg_looper *l)
{
    if (!l) return;
    mg_atomic_xchg(&l->woken, 1);
    looper_kick(l);
}

static int g_looper_remove_fd(mg_looper *l, int fd)
{
    int i, removed = 0;
    if (!l) return -1;
    mg_lock_acquire(&l->lock);
    for (i = 0; i < l->nfds; i++) {
        if (l->fds[i].fd == fd) {
            l->fds[i] = l->fds[--l->nfds];
            removed = 1;
            break;
        }
    }
    mg_lock_release(&l->lock);
    looper_kick(l);
    return removed;
}

static int g_looper_add_fd(mg_looper *l, int fd, int ident, int events, mg_addr callback, void *data)
{
    int i;
    if (!l || fd < 0) return -1;
    if (callback) ident = POLL_CALLBACK;
    else if (ident < 0) return -1;
    mg_lock_acquire(&l->lock);
    for (i = 0; i < l->nfds && l->fds[i].fd != fd; i++) { }
    if (i == l->nfds) {
        if (l->nfds == l->cap) {
            l->cap = l->cap ? l->cap * 2 : 8;
            l->fds = (looper_fd *)mg_realloc(l->fds, sizeof(looper_fd) * (size_t)l->cap);
        }
        l->nfds++;
    }
    l->fds[i].fd = fd;
    l->fds[i].ident = ident;
    l->fds[i].events = events;
    l->fds[i].callback = callback;
    l->fds[i].data = data;
    mg_lock_release(&l->lock);
    looper_kick(l);
    return 1;
}

static int looper_poll_once(mg_looper *l, int timeout_ms, int *out_fd, int *out_events, void **out_data)
{
    for (;;) {
        mg_pollfd pfds[65];
        looper_fd snapshot[64];
        int n, i, hits;
        bool woke = false, called = false;
        if (l->npending) {
            looper_fd p = l->pending[0];
            memmove(&l->pending[0], &l->pending[1], sizeof(looper_fd) * (size_t)--l->npending);
            if (out_fd) *out_fd = p.fd;
            if (out_events) *out_events = p.events;
            if (out_data) *out_data = p.data;
            return p.ident;
        }
        mg_lock_acquire(&l->lock);
        n = l->nfds > 64 ? 64 : l->nfds;
        memcpy(snapshot, l->fds, sizeof(looper_fd) * (size_t)n);
        mg_lock_release(&l->lock);
        pfds[0].fd = l->wake_fd;
        pfds[0].events = MG_POLLIN;
        for (i = 0; i < n; i++) {
            pfds[i + 1].fd = snapshot[i].fd;
            /* ALOOPER_EVENT_INPUT 1, OUTPUT 2 -> POLLIN 1, POLLOUT 4 */
            pfds[i + 1].events = (i16)(((snapshot[i].events & 1) ? MG_POLLIN : 0) | ((snapshot[i].events & 2) ? MG_POLLOUT : 0));
        }
        hits = mg_fd_poll(pfds, n + 1, timeout_ms);
        if (hits < 0) return POLL_ERROR;
        if (hits == 0) return POLL_TIMEOUT;
        if (pfds[0].revents) {
            u64 drain;
            mg_fd_read(l->wake_fd, &drain, 8);
            woke = mg_atomic_xchg(&l->woken, 0) != 0;
        }
        for (i = 0; i < n; i++) {
            int re = pfds[i + 1].revents, events;
            if (!re) continue;
            events = ((re & MG_POLLIN) ? 1 : 0) | ((re & MG_POLLOUT) ? 2 : 0) | ((re & MG_POLLERR) ? 4 : 0) | ((re & MG_POLLHUP) ? 8 : 0) | ((re & 0x20) ? 16 : 0);
            if (snapshot[i].callback) {
                called = true;
                if (!MG_GFN(int (*)(int, int, void *), snapshot[i].callback)(snapshot[i].fd, events, snapshot[i].data)) g_looper_remove_fd(l, snapshot[i].fd);
            } else if (l->npending < (int)MG_COUNT(l->pending)) {
                l->pending[l->npending] = snapshot[i];
                l->pending[l->npending].events = events;
                l->npending++;
            }
        }
        if (l->npending) continue;
        if (called) return POLL_CALLBACK;
        if (woke) return POLL_WAKE;
        /* Something changed that was not for us (a removed descriptor): wait again, without starting the clock over forever. */
        if (timeout_ms > 0) return POLL_TIMEOUT;
    }
}

/* A game can render and poll with timeout zero for an entire guest CPU slice.
 * Give the translated scheduler an input turn before checking for ready events. */
static void looper_yield_if_nonblocking(int timeout_ms)
{
#if MG_ARCH_ARM64
    if (timeout_ms == 0 && !strcmp(mg_host_name(), "win32-x64-arm64-translated"))
        mg_thread_yield();
#else
    (void)timeout_ms;
#endif
}

static int g_looper_poll_once(int timeout_ms, int *out_fd, int *out_events, void **out_data)
{
    mg_looper *l = t_looper;
    if (!l) return POLL_ERROR;
    looper_yield_if_nonblocking(timeout_ms);
    return looper_poll_once(l, timeout_ms, out_fd, out_events, out_data);
}

static int g_looper_poll_all(int timeout_ms, int *out_fd, int *out_events, void **out_data)
{
    mg_looper *l = t_looper;
    int r;
    if (!l) return POLL_ERROR;
    looper_yield_if_nonblocking(timeout_ms);
    r = looper_poll_once(l, timeout_ms, out_fd, out_events, out_data);
    while (r == POLL_CALLBACK) r = looper_poll_once(l, 0, out_fd, out_events, out_data);
    return r;
}

int mg_looper_add_fd(void *looper, int fd, int ident, int events, mg_addr callback, void *data)
{
    return g_looper_add_fd((mg_looper *)looper, fd, ident, events, callback, data);
}

int mg_looper_remove_fd(void *looper, int fd) { return g_looper_remove_fd((mg_looper *)looper, fd); }

bool mg_looper_poll_thread(void)
{
    if (!t_looper) return false;
    /* Callbacks of what is ready, and no waiting. A descriptor added without a callback has nobody to be reported to on such a thread. */
    while (g_looper_poll_all(0, NULL, NULL, NULL) >= 0) { }
    return true;
}

/* ========================================================== AChoreographer */

/*
 * AChoreographer, as Android 9 (API 28) has it: AChoreographer_getInstance, _postFrameCallback and _postFrameCallbackDelayed
 * (API 24). The 64-bit callbacks are API 29's and the refresh rate's API 30's, and a phone of Android 9 answers dlsym of
 * those with nothing, as this does: Unity 6's Swappy (libswappywrapper.so) looks for all five, and paces its frames with
 * the first three where the others are not. A thread's choreographer is its looper's (none without one, as on Android:
 * "No looper prepared for thread"), and its frame callbacks are called on that thread as its looper is polled, at the
 * first vsync at or after the time each was posted for, with that vsync's time on the monotonic clock in nanoseconds -- a
 * `long`, so its low 32 bits on 32-bit ARM, as there. The vsyncs are a 60 Hz beat of the clock, as the Java
 * Choreographer's here (jni/mg_jni_loop.c); a timer descriptor on the looper wakes its thread for the first one due.
 * WP8.1 also exposes the API 33 frame timeline and follows measured panel refresh where available.
 */
#ifdef MG_WP81
#include "../../include/megler_wp81_graphics.h"
#define CHOREO_VSYNC_NS mg_wp81_period_ns()
/* Android 13 frame data is opaque and valid only inside the callback.
   The phone has one presentation target and no alternative timelines. */
typedef struct phone_frame_data {
    i64 frame, period, id;
} phone_frame_data;

static i64 frame_time(const phone_frame_data *d) { return d->frame; }
static size_t frame_length(const phone_frame_data *d) { return d ? 1 : 0; }
static size_t frame_preferred(const phone_frame_data *d) { (void)d; return 0; }
static i64 frame_id(const phone_frame_data *d, size_t index) { return index ? -1 : d->id; }
static i64 frame_expected(const phone_frame_data *d, size_t index) { return index ? 0 : d->frame + d->period; }
static i64 frame_deadline(const phone_frame_data *d, size_t index) { return index ? 0 : d->frame + d->period - 5000000; }
#else
#define CHOREO_VSYNC_NS (1000000000ull / 60)
#endif

typedef struct choreo_frame {
    mg_addr fn;                        /* void (*)(long frameTimeNanos, void *data), the app's */
    void *data;
    u64 due;                           /* the vsync it is for */
    bool timeline;
} choreo_frame;

typedef struct mg_choreographer {
    mg_looper *looper;
    int timer;
    mg_lock lock;
    choreo_frame *frames;
    int n, cap;
} mg_choreographer;

static MG_THREAD_LOCAL mg_choreographer *t_choreographer;

#ifdef MG_WP81
/* Run on the owner after the last poll. Other threads can still hold an
   acquired ALooper. No timer callback may refer to the departing thread. */
void mg_looper_thread_end(void)
{
    mg_choreographer *c = t_choreographer;
    mg_looper *l = t_looper;
    t_choreographer = NULL;
    t_looper = NULL;
    t_java_looper = false;
    if (c) {
        g_looper_remove_fd(c->looper, c->timer);
        mg_fd_close(c->timer);
        free(c->frames);
        free(c);
    }
    g_looper_release(l);
}
#endif

/* The timer set for the first callback due, or disarmed. Called with the lock held. */
static void choreo_arm(mg_choreographer *c)
{
    u64 first = 0;
    int i;
    for (i = 0; i < c->n; i++)
        if (!first || c->frames[i].due < first) first = c->frames[i].due;
    mg_fd_timer_at(c->timer, first);
}

/* The looper's callback for the timer: the callbacks due, called on the looper's thread, the last vsync's time given. */
static int choreo_fire(int fd, int events, void *data)
{
    mg_choreographer *c = (mg_choreographer *)data;
    choreo_frame due[32];
    u64 ticks = 0, now = mg_time_monotonic_ns(), period = CHOREO_VSYNC_NS;
    u64 vsync = now / period * period;
    int i, k = 0;
    (void)events;
    mg_fd_read(fd, &ticks, 8);
    mg_lock_acquire(&c->lock);
    for (i = 0; i < c->n;) {
        if (c->frames[i].due <= now && k < (int)MG_COUNT(due)) {
            due[k++] = c->frames[i];
            c->frames[i] = c->frames[--c->n];
        } else {
            i++;
        }
    }
    choreo_arm(c);
    mg_lock_release(&c->lock);
    /* In the order they were posted for (the same vsync: in the order posted, as near as a swap-remove keeps it). */
    for (i = 0; i < k; i++) {
#ifdef MG_WP81
        /* A refresh estimate may have changed since the timer was armed. */
        if (due[i].due > vsync) vsync = due[i].due;
        if (due[i].timeline) {
            phone_frame_data frame = {(i64)vsync, (i64)period, (i64)vsync};
            MG_GFN(void (*)(const phone_frame_data *, void *), due[i].fn)(&frame, due[i].data);
            continue;
        }
#endif
        MG_GFN(void (*)(intptr_t, void *), due[i].fn)((intptr_t)vsync, due[i].data);
    }
    return 1;
}

static mg_choreographer *g_choreo_instance(void)
{
    mg_looper *l;
    mg_choreographer *c;
    if (t_choreographer) return t_choreographer;
    l = g_looper_for_thread();
    if (!l) {
        mg_note_once("ndk: AChoreographer_getInstance on a thread with no looper: none, as on Android (\"No looper prepared for thread\")");
        return NULL;
    }
    c = (mg_choreographer *)mg_alloc(sizeof(*c));
    mg_lock_init(&c->lock);
    c->looper = l;
    c->timer = mg_fd_timer();
    if (c->timer < 0 || g_looper_add_fd(l, c->timer, 0, 1, (mg_addr)(void *)choreo_fire, c) < 0) {
        mg_warn("ndk: no timer for an AChoreographer: its frame callbacks would never come");
        if (c->timer >= 0) mg_fd_close(c->timer);
        free(c);
        return NULL;
    }
    t_choreographer = c;
    return c;
}

static void choreo_schedule(mg_choreographer *c, mg_addr fn, void *data, intptr_t delay_ms, bool timeline)
{
    u64 at, period = CHOREO_VSYNC_NS;
    if (!c || !fn) return;
    at = mg_time_monotonic_ns() + (delay_ms > 0 ? (u64)delay_ms * 1000000ull : 0);
    mg_lock_acquire(&c->lock);
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 8;
        c->frames = (choreo_frame *)mg_realloc(c->frames, sizeof(choreo_frame) * (size_t)c->cap);
    }
    c->frames[c->n].fn = fn;
    c->frames[c->n].data = data;
    /* The first vsync after the time asked: a callback posted during a frame comes at the next. */
    c->frames[c->n].timeline = timeline;
    c->frames[c->n].due = (at / period + 1) * period;
    c->n++;
    choreo_arm(c);
    mg_lock_release(&c->lock);
}

static void g_choreo_post_delayed(mg_choreographer *c, mg_addr fn, void *data, intptr_t delay_ms)
{
    choreo_schedule(c, fn, data, delay_ms, false);
}
#ifdef MG_WP81
static void g_choreo_vsync(mg_choreographer *c, mg_addr fn, void *data)
{
    choreo_schedule(c, fn, data, 0, true);
}
#endif
static void g_choreo_post(mg_choreographer *c, mg_addr fn, void *data) { g_choreo_post_delayed(c, fn, data, 0); }

/* ============================================================= AInputQueue */

#define MAX_POINTERS 10
#define EV_KEY 1
#define EV_MOTION 2

typedef struct g_input_event {
    int type;
    i64 event_time, down_time;         /* nanoseconds, the monotonic clock */
    int action, flags, meta;
    int keycode, repeat;
    int pointer_count;
    int ids[MAX_POINTERS];
    float xs[MAX_POINTERS], ys[MAX_POINTERS];
    /* An event the framework gave whole (mg_input_queue_event): what follows is its; else a touch screen's or a keyboard's. */
    bool full;
    int source, device, scancode, button_state, action_button, edge_flags;
    int tools[MAX_POINTERS];
    float axes[MAX_POINTERS][MG_INPUT_AXES];
} g_input_event;

struct mg_input_queue {
    mg_lock lock;
    int event_fd;
    g_input_event *events[256];
    int head, count;
    /* the fingers that are down */
    int pointer_count;
    int ids[MAX_POINTERS];
    float xs[MAX_POINTERS], ys[MAX_POINTERS];
    i64 down_time;
    void (*unhandled)(void *ctx, int keycode, bool down);
    void *unhandled_ctx;
};

void mg_input_queue_on_unhandled_key(mg_input_queue *q, void (*fn)(void *ctx, int keycode, bool down), void *ctx)
{
    if (!q) return;
    q->unhandled = fn;
    q->unhandled_ctx = ctx;
}

void mg_input_queue_destroy(mg_input_queue *q)
{
    if (!q) return;
    while (q->count) {
        free(q->events[q->head]);
        q->head = (q->head + 1) % (int)MG_COUNT(q->events);
        q->count--;
    }
    if (q->event_fd >= 0) mg_fd_close(q->event_fd);
    free(q);
}

mg_input_queue *mg_input_queue_create(void)
{
    mg_input_queue *q = (mg_input_queue *)mg_alloc(sizeof(*q));
    mg_lock_init(&q->lock);
    /*
     * A semaphore eventfd: readable exactly while events are queued. Its
     * count and the queue's change together, under the queue's lock. Apart,
     * an event taken between being queued and being counted leaves the
     * descriptor readable with nothing behind it, for good -- and an app
     * that polls without waiting then never leaves its event loop to draw.
     */
    q->event_fd = mg_fd_eventfd(0, 1 | 04000);
    return q;
}

/* Called with the queue's lock held; the event is the queue's from here, or freed. */
static void queue_push_locked(mg_input_queue *q, g_input_event *e)
{
    u64 one = 1;
    if (q->count == (int)MG_COUNT(q->events)) {
        /* An app that has stopped taking its input: the newest is what goes, and it is said once. */
        mg_note_once("input: the app's queue is full (%d events not taken); new ones are dropped", q->count);
        free(e);
        return;
    }
    q->events[(q->head + q->count) % (int)MG_COUNT(q->events)] = e;
    q->count++;
    mg_fd_write(q->event_fd, &one, 8);
}

void mg_input_queue_touch(mg_input_queue *q, int phase, int pointer_id, float x, float y)
{
    g_input_event *e;
    int i, index = -1, action;
    i64 now = (i64)mg_time_monotonic_ns();
    if (!q) return;
    mg_lock_acquire(&q->lock);
    for (i = 0; i < q->pointer_count; i++)
        if (q->ids[i] == pointer_id) index = i;
    if (phase == 0) {
        if (index < 0) {
            if (q->pointer_count == MAX_POINTERS) {
                mg_lock_release(&q->lock);
                return;
            }
            index = q->pointer_count++;
            q->ids[index] = pointer_id;
        }
        if (q->pointer_count == 1) q->down_time = now;
    } else if (index < 0) {
        mg_lock_release(&q->lock);
        return;
    }
    q->xs[index] = x;
    q->ys[index] = y;
    /* ACTION_DOWN 0, UP 1, MOVE 2, CANCEL 3, POINTER_DOWN 5, POINTER_UP 6; the pointer's index goes in bits 8-15. */
    if (phase == 0) action = q->pointer_count == 1 ? 0 : (5 | (index << 8));
    else if (phase == 1) action = 2;
    else if (phase == 2) action = q->pointer_count == 1 ? 1 : (6 | (index << 8));
    else action = 3;
    if (action == 2 && q->count) {
        /*
         * A move while the move before it has not been taken yet: that one
         * is brought up to date instead (Android batches them the same way).
         * A screen reports each finger a hundred times a second, an app looks
         * once a frame, and only where the fingers are now matters to it.
         */
        g_input_event *last = q->events[(q->head + q->count - 1) % (int)MG_COUNT(q->events)];
        if (last->type == EV_MOTION && last->action == 2 && last->pointer_count == q->pointer_count) {
            last->event_time = now;
            memcpy(last->xs, q->xs, sizeof(q->xs));
            memcpy(last->ys, q->ys, sizeof(q->ys));
            mg_lock_release(&q->lock);
            return;
        }
    }
    e = (g_input_event *)mg_alloc(sizeof(*e));
    e->type = EV_MOTION;
    e->event_time = now;
    e->down_time = q->down_time;
    e->action = action;
    e->pointer_count = q->pointer_count;
    memcpy(e->ids, q->ids, sizeof(q->ids));
    memcpy(e->xs, q->xs, sizeof(q->xs));
    memcpy(e->ys, q->ys, sizeof(q->ys));
    if (phase == 2) {
        for (i = index; i + 1 < q->pointer_count; i++) {
            q->ids[i] = q->ids[i + 1];
            q->xs[i] = q->xs[i + 1];
            q->ys[i] = q->ys[i + 1];
        }
        q->pointer_count--;
    } else if (phase == 3) {
        q->pointer_count = 0;
    }
    queue_push_locked(q, e);
    mg_lock_release(&q->lock);
}

void mg_input_queue_key(mg_input_queue *q, int keycode, bool down)
{
    g_input_event *e;
    if (!q) return;
    e = (g_input_event *)mg_alloc(sizeof(*e));
    e->type = EV_KEY;
    e->event_time = e->down_time = (i64)mg_time_monotonic_ns();
    e->action = down ? 0 : 1;
    e->keycode = keycode;
    mg_lock_acquire(&q->lock);
    queue_push_locked(q, e);
    mg_lock_release(&q->lock);
}

void mg_input_queue_event(mg_input_queue *q, const mg_input_desc *d)
{
    g_input_event *e;
    int i, n;
    i64 now = (i64)mg_time_monotonic_ns();
    if (!q || !d) return;
    n = d->key ? 0 : d->pointer_count;
    if (n < 0 || n > MAX_POINTERS || (!d->key && n == 0)) return;
    mg_lock_acquire(&q->lock);
    if (!d->key && (d->action & 0xff) == 2 && q->count) {
        /* A move of the same pointers of the same source while the one before is not taken yet: brought up to date (as above). */
        g_input_event *last = q->events[(q->head + q->count - 1) % (int)MG_COUNT(q->events)];
        bool same = last->type == EV_MOTION && last->full && last->action == 2 && last->source == d->source && last->device == d->device &&
                    last->pointer_count == n && last->button_state == d->button_state;
        for (i = 0; same && i < n; i++) same = last->ids[i] == d->ids[i];
        if (same) {
            last->event_time = now;
            for (i = 0; i < n; i++) {
                memcpy(last->axes[i], d->axes[i], sizeof(last->axes[i]));
                last->xs[i] = d->axes[i][0];
                last->ys[i] = d->axes[i][1];
            }
            mg_lock_release(&q->lock);
            return;
        }
    }
    e = (g_input_event *)mg_alloc(sizeof(*e));
    memset(e, 0, sizeof(*e));
    e->type = d->key ? EV_KEY : EV_MOTION;
    e->full = true;
    e->event_time = now;
    e->down_time = now - (d->down_ago_ns > 0 ? d->down_ago_ns : 0);
    e->action = d->action;
    e->flags = d->flags;
    e->meta = d->meta;
    e->source = d->source;
    e->device = d->device;
    e->keycode = d->keycode;
    e->scancode = d->scancode;
    e->repeat = d->repeat;
    e->button_state = d->button_state;
    e->action_button = d->action_button;
    e->edge_flags = d->edge_flags;
    e->pointer_count = n;
    for (i = 0; i < n; i++) {
        e->ids[i] = d->ids[i];
        e->tools[i] = d->tools[i];
        memcpy(e->axes[i], d->axes[i], sizeof(e->axes[i]));
        e->xs[i] = d->axes[i][0];
        e->ys[i] = d->axes[i][1];
    }
    queue_push_locked(q, e);
    mg_lock_release(&q->lock);
}

static void g_iq_attach(mg_input_queue *q, mg_looper *l, int ident, mg_addr callback, void *data)
{
    if (q && l) g_looper_add_fd(l, q->event_fd, ident, 1, callback, data);
}
static void g_iq_detach(mg_input_queue *q)
{
    if (q && t_looper) g_looper_remove_fd(t_looper, q->event_fd);
}
static int g_iq_has_events(mg_input_queue *q) { return q ? (q->count > 0) : -1; }

/*
 * The flag trace-input: each event as native code takes it from its queue (AInputQueue_getEvent), with what its
 * AMotionEvent_getX and _getY answer for each pointer -- the window's pixels, as Android's -- and how long it waited there.
 * Moves at most every 100 ms, 4000 lines at most. With megler.ViewRoot's line for the window a touch went to and the Java
 * driver's for what the shell gave (drivers/mg_java.c), it says where a game's touch was lost or moved: Minecraft's on a
 * Lumia 950 XL in landscape did not land where the finger was.
 */
static int g_trace_input = -1;
static i64 g_trace_input_move_ns;
static int g_trace_input_lines;

static const char *motion_action_name(int action)
{
    static const char *const names[] = { "DOWN", "UP", "MOVE", "CANCEL", "OUTSIDE", "POINTER_DOWN", "POINTER_UP", "HOVER_MOVE",
                                         "SCROLL", "HOVER_ENTER", "HOVER_EXIT", "BUTTON_PRESS", "BUTTON_RELEASE" };
    action &= 0xff;
    return action < (int)MG_COUNT(names) ? names[action] : "?";
}

static void trace_input_taken(const g_input_event *e)
{
    char text[600];
    size_t n;
    int i;
    i64 now = (i64)mg_time_monotonic_ns();
    if (g_trace_input < 0) g_trace_input = mg_flag("trace-input") ? 1 : 0;
    if (!g_trace_input || g_trace_input_lines >= 4000) return;
    if (e->type == EV_MOTION && (e->action & 0xff) == 2) {
        if (now - g_trace_input_move_ns < 100000000) return;
        g_trace_input_move_ns = now;
    }
    g_trace_input_lines++;
    if (e->type != EV_MOTION) {
        mg_info("input: the app took key %d %s (source 0x%x, device %d), %d ms in its queue", e->keycode, e->action == 0 ? "down" : "up",
                e->full ? e->source : 0x101, e->full ? e->device : 1, (int)((now - e->event_time) / 1000000));
        return;
    }
    n = (size_t)snprintf(text, sizeof(text), "input: the app took %s of pointer index %d (source 0x%x, device %d), %d ms in its queue:",
                         motion_action_name(e->action), (e->action >> 8) & 0xff, e->full ? e->source : 0x1002, e->full ? e->device : 1,
                         (int)((now - e->event_time) / 1000000));
    for (i = 0; i < e->pointer_count && n < sizeof(text) - 40; i++)
        n += (size_t)snprintf(text + n, sizeof(text) - n, " id %d at %.1f,%.1f", e->ids[i], (double)e->xs[i], (double)e->ys[i]);
    mg_info("%s", text);
}

static int g_iq_get_event(mg_input_queue *q, g_input_event **out)
{
    g_input_event *e = NULL;
    u64 one;
    if (!q) return -1;
    mg_lock_acquire(&q->lock);
    if (q->count) {
        e = q->events[q->head];
        q->head = (q->head + 1) % (int)MG_COUNT(q->events);
        q->count--;
        mg_fd_read(q->event_fd, &one, 8);
    }
    mg_lock_release(&q->lock);
    if (!e) return -1;
    trace_input_taken(e);
    *out = e;
    return 0;
}

static int g_iq_pre_dispatch(mg_input_queue *q, g_input_event *e) { (void)q; (void)e; return 0; }
static void g_iq_finish(mg_input_queue *q, g_input_event *e, int handled)
{
    if (q && e && !handled && e->type == EV_KEY && q->unhandled) q->unhandled(q->unhandled_ctx, e->keycode, e->action == 0);
    free(e);
}

static int g_ev_type(const g_input_event *e) { return e->type; }
static int g_ev_device(const g_input_event *e) { return e->full ? e->device : 1; }
static int g_ev_source(const g_input_event *e) { return e->full ? e->source : e->type == EV_MOTION ? 0x1002 : 0x101; }   /* TOUCHSCREEN, KEYBOARD */
static int g_mo_action(const g_input_event *e) { return e->action; }
static int g_mo_flags(const g_input_event *e) { return e->flags; }
static int g_mo_meta(const g_input_event *e) { return e->meta; }
static int g_mo_zero(const g_input_event *e) { (void)e; return 0; }
static i64 g_mo_down_time(const g_input_event *e) { return e->down_time; }
static i64 g_mo_event_time(const g_input_event *e) { return e->event_time; }
/* (Pointer indexes and counts are size_t's.) */
static size_t g_mo_count(const g_input_event *e) { return (size_t)e->pointer_count; }
static int g_mo_pointer_id(const g_input_event *e, size_t i) { return i < (size_t)e->pointer_count ? e->ids[i] : -1; }
/* Floats go back to the guest as it takes them: gfloat, the bits on 32-bit ARM. */
static gfloat g_mo_x(const g_input_event *e, size_t i) { return mg_gfb(i < (size_t)e->pointer_count ? e->xs[i] : 0); }
static gfloat g_mo_y(const g_input_event *e, size_t i) { return mg_gfb(i < (size_t)e->pointer_count ? e->ys[i] : 0); }
static gfloat g_mo_fzero0(const g_input_event *e) { (void)e; return mg_gfb(0.0f); }
static gfloat g_mo_fone0(const g_input_event *e) { (void)e; return mg_gfb(1.0f); }
/* An axis of pointer i: what the framework gave, or a touch screen's finger (pressure 1, the rest 0). */
static float axis_of(const g_input_event *e, int axis, size_t i)
{
    if (i >= (size_t)e->pointer_count || axis < 0) return 0.0f;
    if (e->full) return axis < MG_INPUT_AXES ? e->axes[i][axis] : 0.0f;
    if (axis == 0) return e->xs[i];
    if (axis == 1) return e->ys[i];
    return axis == 2 || axis == 3 || (axis >= 4 && axis <= 7) ? 1.0f : 0.0f;
}
static gfloat g_mo_pressure(const g_input_event *e, size_t i) { return mg_gfb(axis_of(e, 2, i)); }
static gfloat g_mo_size(const g_input_event *e, size_t i) { return mg_gfb(axis_of(e, 3, i)); }
static gfloat g_mo_touch_major(const g_input_event *e, size_t i) { return mg_gfb(axis_of(e, 4, i)); }
static gfloat g_mo_touch_minor(const g_input_event *e, size_t i) { return mg_gfb(axis_of(e, 5, i)); }
static gfloat g_mo_tool_major(const g_input_event *e, size_t i) { return mg_gfb(axis_of(e, 6, i)); }
static gfloat g_mo_tool_minor(const g_input_event *e, size_t i) { return mg_gfb(axis_of(e, 7, i)); }
static gfloat g_mo_orientation(const g_input_event *e, size_t i) { return mg_gfb(axis_of(e, 8, i)); }
static int g_mo_buttons(const g_input_event *e) { return e->full ? e->button_state : 0; }
static int g_mo_action_button(const g_input_event *e) { return e->full ? e->action_button : 0; }
static int g_mo_edges(const g_input_event *e) { return e->full ? e->edge_flags : 0; }
static int g_key_scan(const g_input_event *e) { return e->full ? e->scancode : 0; }
static gfloat g_mo_axis(const g_input_event *e, int axis, size_t i)
{
    if (e->full) return mg_gfb(axis_of(e, axis, i));
    if (axis == 0) return g_mo_x(e, i);
    if (axis == 1) return g_mo_y(e, i);
    return mg_gfb(axis == 2 ? 1.0f : 0.0f);        /* AXIS_PRESSURE */
}
static size_t g_mo_hist_size(const g_input_event *e) { (void)e; return 0; }
static gfloat g_mo_hist_f(const g_input_event *e, size_t i, size_t h) { (void)h; return g_mo_x(e, i); }
static gfloat g_mo_hist_fy(const g_input_event *e, size_t i, size_t h) { (void)h; return g_mo_y(e, i); }
static i64 g_mo_hist_time(const g_input_event *e, size_t h) { (void)h; return e->event_time; }
static int g_mo_tool(const g_input_event *e, size_t i) { return e->full && i < (size_t)e->pointer_count ? e->tools[i] : 1; }   /* TOOL_TYPE_FINGER */
static int g_key_action(const g_input_event *e) { return e->action; }
static int g_key_code(const g_input_event *e) { return e->keycode; }
static int g_key_repeat(const g_input_event *e) { return e->repeat; }

/* =========================================================== AAssetManager */

typedef struct g_asset {
    const u8 *data;        /* the whole asset in memory, once something needs it there */
    u8 *owned;
    u64 size, pos;
    u64 file_offset;       /* of an asset stored without compression: where it is in the APK */
    bool stored;
    const mg_zip *zip;
    const mg_zip_entry *entry;
} g_asset;

/* The asset's bytes in memory: read now if they have not been (a stored asset is read from the APK piece by piece until then). */
static const u8 *asset_bytes(g_asset *a)
{
    size_t n = 0;
    if (a->data) return a->data;
    a->owned = mg_zip_read(a->zip, a->entry, 1u << 30, &n);
    a->data = a->owned;
    return a->data;
}

static int g_asset_manager_tag;
void *mg_asset_manager(void) { return &g_asset_manager_tag; }

/*
 * A manager of other APKs than the app's (mg_asset_manager_of): another package's, whose assets native code asks for with
 * that package's AssetManager. There was the app's manager alone, whatever AssetManager native code named: the map of
 * microG's Google Maps (MapLibre's libmapbox-gl.so, given the AssetManager of microG's context) asked for microG's
 * sprites and glyphs ("asset://Roboto%20Medium/0-255.pbf"), they were looked for in the app's APKs, and every one was
 * "Could not read asset" (Citymapper, 0.1.0.690).
 */
typedef struct g_asset_set {
    struct g_asset_set *next;
    int count;
    const mg_zip *apks[1];             /* `count` of them */
} g_asset_set;

static g_asset_set *g_asset_sets;
static mg_lock g_asset_sets_lock = MG_LOCK_INIT;

void *mg_asset_manager_of(const struct mg_zip *const *apks, int count)
{
    g_asset_set *s;
    if (count < 0) count = 0;
    mg_lock_acquire(&g_asset_sets_lock);
    for (s = g_asset_sets; s; s = s->next)
        if (s->count == count && (!count || !memcmp(s->apks, apks, sizeof(*apks) * (size_t)count))) break;
    if (!s) {
        s = (g_asset_set *)mg_alloc(sizeof(*s) + sizeof(*apks) * (size_t)count);
        s->count = count;
        if (count) memcpy(s->apks, apks, sizeof(*apks) * (size_t)count);
        s->next = g_asset_sets;
        g_asset_sets = s;
    }
    mg_lock_release(&g_asset_sets_lock);
    return s;
}

/* The i-th APK a manager reads, NULL past its last: the set's for one of mg_asset_manager_of's, the app's for any other. */
static const mg_zip *manager_apk(void *mgr, int i)
{
    const g_asset_set *s = NULL;
    if (mgr && mgr != (void *)&g_asset_manager_tag) {
        mg_lock_acquire(&g_asset_sets_lock);
        for (s = g_asset_sets; s && (void *)s != mgr; s = s->next) {}
        mg_lock_release(&g_asset_sets_lock);
    }
    if (!s) return mg_ld_apk_at(i);
    return i >= 0 && i < s->count ? s->apks[i] : NULL;
}

static g_asset *g_am_open(void *mgr, const char *name, int mode)
{
    char path[512];
    int i;
    (void)mode;
    if (!name) return NULL;
    while (*name == '/') name++;
    snprintf(path, sizeof(path), "assets/%s", name);
    for (i = 0;; i++) {
        const mg_zip *z = manager_apk(mgr, i);
        const mg_zip_entry *e;
        g_asset *a;
        if (!z) return NULL;
        e = mg_zip_find(z, path);
        if (!e) continue;
        a = (g_asset *)mg_alloc(sizeof(*a));
        a->zip = z;
        a->entry = e;
        a->size = e->usize;
        a->stored = mg_zip_stored_at(z, e, &a->file_offset);
        if (!a->stored && !asset_bytes(a)) {
            mg_warn("asset %s could not be read", name);
            free(a);
            return NULL;
        }
        return a;
    }
}

static void g_asset_close(g_asset *a)
{
    if (!a) return;
    free(a->owned);
    free(a);
}

static int g_asset_read(g_asset *a, void *buf, size_t n)
{
    u64 left;
    if (!a) return -1;
    left = a->size - a->pos;
    if (n > left) n = (size_t)left;
    if (a->data) memcpy(buf, a->data + a->pos, n);
    else if (!mg_zip_pread(a->zip, a->file_offset + a->pos, buf, n)) return -1;
    a->pos += n;
    return (int)n;
}

static i64 g_asset_seek64(g_asset *a, i64 offset, int whence)
{
    i64 at;
    if (!a) return -1;
    at = whence == 0 ? offset : whence == 1 ? (i64)a->pos + offset : (i64)a->size + offset;
    if (at < 0 || (u64)at > a->size) return -1;
    a->pos = (u64)at;
    return at;
}
/* (The plain forms' offsets are off_t's: longs, 32 bits in 32-bit Android.) */
static goff g_asset_seek(g_asset *a, goff offset, int whence) { return (goff)g_asset_seek64(a, offset, whence); }
static goff g_asset_length(g_asset *a) { return a ? (goff)a->size : 0; }
static i64 g_asset_length64(g_asset *a) { return a ? (i64)a->size : 0; }
static goff g_asset_remaining(g_asset *a) { return a ? (goff)(a->size - a->pos) : 0; }
static i64 g_asset_remaining64(g_asset *a) { return a ? (i64)(a->size - a->pos) : 0; }
static const void *g_asset_buffer(g_asset *a) { return a ? asset_bytes(a) : NULL; }
static int g_asset_is_allocated(g_asset *a) { return a && !a->stored ? 1 : 0; }

/* A descriptor on the APK and where the asset is in it: only for assets stored without compression. */
static int g_asset_open_fd64(g_asset *a, i64 *start, i64 *length)
{
    int fd;
    if (!a || !a->stored) return -1;
    fd = mg_fd_open_host(a->zip->path, MG_O_READ);
    if (fd < 0) return -1;
    *start = (i64)a->file_offset;
    *length = (i64)a->size;
    return fd;
}
static int g_asset_open_fd(g_asset *a, goff *start, goff *length)
{
    i64 s = 0, l = 0;
    int fd = g_asset_open_fd64(a, &s, &l);
    if (fd >= 0) {
        *start = (goff)s;
        *length = (goff)l;
    }
    return fd;
}

typedef struct g_asset_dir {
    char **names;
    int count, cap, at;
    size_t skip;
} g_asset_dir;

static void dir_collect(const mg_zip_entry *e, void *user)
{
    g_asset_dir *d = (g_asset_dir *)user;
    const char *rest = e->name + d->skip;
    int i;
    if (!*rest || strchr(rest, '/')) return;       /* files of this folder only, as Android lists them */
    for (i = 0; i < d->count; i++)
        if (!strcmp(d->names[i], rest)) return;
    if (d->count == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 32;
        d->names = (char **)mg_realloc(d->names, sizeof(char *) * (size_t)d->cap);
    }
    d->names[d->count++] = mg_strdup(rest);
}

static g_asset_dir *g_am_open_dir(void *mgr, const char *name)
{
    g_asset_dir *d = (g_asset_dir *)mg_alloc(sizeof(*d));
    char prefix[512];
    int i;
    while (name && *name == '/') name++;
    if (name && *name) snprintf(prefix, sizeof(prefix), "assets/%s/", name);
    else snprintf(prefix, sizeof(prefix), "assets/");
    d->skip = strlen(prefix);
    for (i = 0; manager_apk(mgr, i); i++) mg_zip_each(manager_apk(mgr, i), prefix, dir_collect, d);
    return d;
}
static const char *g_ad_next(g_asset_dir *d) { return d && d->at < d->count ? d->names[d->at++] : NULL; }
static void g_ad_rewind(g_asset_dir *d) { if (d) d->at = 0; }
static void g_ad_close(g_asset_dir *d)
{
    int i;
    if (!d) return;
    for (i = 0; i < d->count; i++) free(d->names[i]);
    free(d->names);
    free(d);
}
/* (AAssetManager_fromJava is drivers/mg_java_ndk.c's: the app's manager, or one of another package's APKs for that package's AssetManager.) */

/* ========================================================== AConfiguration */

typedef struct g_config {
    int width, height, density;
} g_config;
static g_config g_device = { 1280, 720, 320 };

void mg_configuration_set(int width, int height, int density_dpi)
{
    g_device.width = width;
    g_device.height = height;
    g_device.density = density_dpi > 0 ? density_dpi : 320;
}

static g_config *g_cfg_new(void)
{
    g_config *c = (g_config *)mg_g_malloc(sizeof(*c));
    if (c) *c = g_device;
    return c;
}
static void g_cfg_delete(g_config *c) { mg_g_free(c); }
static void g_cfg_from_am(g_config *c, void *am) { (void)am; if (c) *c = g_device; }
static void g_cfg_copy(g_config *d, const g_config *s) { if (d && s) *d = *s; }
static int g_cfg_zero(const g_config *c) { (void)c; return 0; }
static void g_cfg_set(g_config *c, int v) { (void)c; (void)v; }
/* The phone's language and region (mg_locale_parts): AConfiguration has two letters of each, nothing written for none. */
static void g_cfg_language(const g_config *c, char *out)
{
    char language[8], region[8];
    (void)c;
    mg_locale_parts(language, sizeof(language), region, sizeof(region));
    out[0] = language[0];
    out[1] = language[0] ? language[1] : 0;
}
static void g_cfg_country(const g_config *c, char *out)
{
    char language[8], region[8];
    (void)c;
    mg_locale_parts(language, sizeof(language), region, sizeof(region));
    out[0] = region[0];
    out[1] = region[0] ? region[1] : 0;
}
static void g_cfg_set_str(g_config *c, const char *v) { (void)c; (void)v; }
static int g_cfg_orientation(const g_config *c) { return c->width >= c->height ? 2 : 1; }   /* LAND, PORT */
static int g_cfg_touchscreen(const g_config *c) { (void)c; return 3; }                      /* FINGER */
static int g_cfg_density(const g_config *c) { return c->density; }
static int g_cfg_night(const g_config *c) { (void)c; return mg_java_night() ? 2 : 1; }
static int g_cfg_one(const g_config *c) { (void)c; return 1; }                              /* NOKEYS, NONAV, *_NO, UI_MODE_TYPE_NORMAL */
static int g_cfg_sdk(const g_config *c) { (void)c; return mg_sdk_level(); }
static int g_cfg_screen_size(const g_config *c) { (void)c; return 2; }                      /* NORMAL */
static int g_cfg_screen_long(const g_config *c) { return (c->width > c->height ? c->width * 3 > c->height * 5 : c->height * 3 > c->width * 5) ? 2 : 1; }
static int g_cfg_width_dp(const g_config *c) { return c->width * 160 / c->density; }
static int g_cfg_height_dp(const g_config *c) { return c->height * 160 / c->density; }
static int g_cfg_smallest_dp(const g_config *c) { return (c->width < c->height ? c->width : c->height) * 160 / c->density; }
static int g_cfg_diff(const g_config *a, const g_config *b) { return memcmp(a, b, sizeof(*a)) != 0; }

/* ============================================================== the rest */

/* (Sensors, ASensorManager and the rest, are mg_sensors.c's.) */

/*
 * ASharedMemory (API 26): the descriptor layer's shared memory (mg_fd_shm_create). Chromium's linker keeps a copy of its
 * library's relocated RELRO in one, for its other processes; Gecko's IPC makes its shared memory with it. There is no
 * other process here, and a mapping is a copy (mg_fd.h): what is written through one mapping is seen by a mapping made
 * after it is unmapped, not by one alive at the same time.
 */
static int g_ashmem_create(const char *name, size_t size) { return mg_fd_shm_create(name, size); }
static size_t g_ashmem_size(int fd)
{
    i64 n = mg_fd_shm_size(fd);
    return n < 0 ? 0 : (size_t)n;
}
static int g_ashmem_set_prot(int fd, int prot) { return mg_fd_shm_set_prot(fd, prot); }
static int g_ashmem_from_java(void *env, void *pfd) { (void)env; (void)pfd; return -1; }

/*
 * The system's fonts (API 29, <android/font.h>, <android/system_fonts.h>): the font files in /system/fonts, the Android
 * root's, one AFont each, in the folder's order. A file's weight and slant are read from its name as Android's own are
 * named (Roboto-BoldItalic.ttf: 700, italic); no locale, the first face of a collection, no variation axes. Gecko and
 * Chromium enumerate the fonts so; their imports are weak in Gecko, and a call to one nobody provides went to address 0.
 */
typedef struct g_font_iter {
    char **paths;
    int n, at;
} g_font_iter;

typedef struct g_font {
    char *path;
    u16 weight;
    bool italic;
} g_font;

static g_font_iter *g_font_iter_open(void)
{
    typedef void *(*opendir_fn)(const char *);
    typedef u8 *(*readdir_fn)(void *);
    typedef int (*closedir_fn)(void *);
    g_font_iter *it = (g_font_iter *)mg_alloc(sizeof(*it));
    void *dir = ((opendir_fn)mg_bionic_find("opendir"))("/system/fonts");
    u8 *e;
    int cap = 0;
    if (!dir) return it;
    while ((e = ((readdir_fn)mg_bionic_find("readdir"))(dir)) != NULL) {
        const char *name = (const char *)e + 19, *dot = strrchr(name, '.');   /* struct dirent's d_name */
        if (!dot || (strcmp(dot, ".ttf") && strcmp(dot, ".otf") && strcmp(dot, ".ttc"))) continue;
        if (it->n == cap) {
            cap = cap ? cap * 2 : 64;
            it->paths = (char **)mg_realloc(it->paths, sizeof(char *) * (size_t)cap);
        }
        it->paths[it->n++] = mg_sprintf("/system/fonts/%s", name);
    }
    ((closedir_fn)mg_bionic_find("closedir"))(dir);
    return it;
}

static void g_font_iter_close(g_font_iter *it)
{
    int i;
    if (!it) return;
    for (i = 0; i < it->n; i++) free(it->paths[i]);
    free(it->paths);
    free(it);
}

static g_font *g_font_iter_next(g_font_iter *it)
{
    static const struct { const char *word; u16 weight; } weights[] = {
        { "Thin", 100 }, { "ExtraLight", 200 }, { "Light", 300 }, { "Medium", 500 }, { "SemiBold", 600 }, { "ExtraBold", 800 },
        { "Bold", 700 }, { "Black", 900 },
    };
    g_font *f;
    const char *name;
    size_t i;
    if (!it || it->at >= it->n) return NULL;
    f = (g_font *)mg_alloc(sizeof(*f));
    f->path = mg_strdup(it->paths[it->at++]);
    name = strrchr(f->path, '/') + 1;
    f->weight = 400;
    for (i = 0; i < MG_COUNT(weights); i++)
        if (strstr(name, weights[i].word)) {
            f->weight = weights[i].weight;
            break;
        }
    f->italic = strstr(name, "Italic") != NULL;
    return f;
}

static void g_font_close(g_font *f)
{
    if (!f) return;
    free(f->path);
    free(f);
}
static const char *g_font_path(const g_font *f) { return f ? f->path : NULL; }
static u32 g_font_weight(const g_font *f) { return f ? f->weight : 400; }
static int g_font_italic(const g_font *f) { return f && f->italic; }
static const char *g_font_locale(const g_font *f) { (void)f; return NULL; }
static size_t g_font_zero(const g_font *f) { (void)f; return 0; }
static u32 g_font_axis_tag(const g_font *f, u32 i) { (void)f; (void)i; return 0; }
static gfloat g_font_axis_value(const g_font *f, u32 i) { (void)f; (void)i; return mg_gfb(0.0f); }

/*
 * The thermal manager (<android/thermal.h>: AThermal_*, Android 11; the headroom Android 12's). Windows tells an app no
 * temperature of the phone's, so the status is ATHERMAL_STATUS_NONE and never changes, as PowerManager's
 * getCurrentThermalStatus answers Java (0); no forecast of the headroom: NaN, as Android answers where it has none. A
 * manager is an object of its own for each acquire, as Android's is; a listener is told the status once, from a thread of
 * its own, as Android's thermal service tells a new listener at once (ThermalManagerService.postStatusListener). Apps
 * import these weakly and call them once the platform says Android 11 or later -- which Megler says (Android 14) -- and a
 * weak import nobody provides is 0: 2GIS (libv4android.so: android_get_device_api_level() > 29 and
 * __builtin_available(android 30), then AThermal_acquireManager) called address 0 at its start on 0.1.0.799.
 */
#define THERMAL_STATUS_NONE 0
#define THERMAL_EINVAL 22
#define THERMAL_ENOMEM 12

typedef struct g_thermal_listener {
    void *manager;
    mg_addr callback;
    void *data;
} g_thermal_listener;

static g_thermal_listener g_thermal[32];
static mg_lock g_thermal_lock = MG_LOCK_INIT;

static void *g_thermal_acquire(void) { return mg_alloc(sizeof(int)); }

/* (Its listeners go with it, as Android's manager unregisters its own as it is deleted.) */
static void g_thermal_release(void *m)
{
    size_t i;
    if (!m) return;
    mg_lock_acquire(&g_thermal_lock);
    for (i = 0; i < MG_COUNT(g_thermal); i++)
        if (g_thermal[i].manager == m) memset(&g_thermal[i], 0, sizeof(g_thermal[i]));
    mg_lock_release(&g_thermal_lock);
    free(m);
}

static int g_thermal_status(void *m) { return m ? THERMAL_STATUS_NONE : -1; /* ATHERMAL_STATUS_ERROR */ }
static gfloat g_thermal_headroom(void *m, int forecast_seconds) { (void)m; (void)forecast_seconds; return mg_gfb(NAN); }

static int thermal_find(void *m, mg_addr callback, void *data)
{
    size_t i;
    for (i = 0; i < MG_COUNT(g_thermal); i++)
        if (g_thermal[i].manager == m && g_thermal[i].callback == callback && g_thermal[i].data == data) return (int)i;
    return -1;
}

/* The status told to a new listener, unless it was taken out (or its manager released) meanwhile. */
static MG_HOSTCB void thermal_tell(void *arg)
{
    g_thermal_listener l = *(g_thermal_listener *)arg;
    bool still;
    free(arg);
    mg_lock_acquire(&g_thermal_lock);
    still = thermal_find(l.manager, l.callback, l.data) >= 0;
    mg_lock_release(&g_thermal_lock);
    if (still) MG_GFN(void (*)(void *, int), l.callback)(l.data, THERMAL_STATUS_NONE);
}

static int g_thermal_register(void *m, mg_addr callback, void *data)
{
    g_thermal_listener *told;
    mg_thread *t;
    int i;
    if (!m || !callback) return THERMAL_EINVAL;
    mg_lock_acquire(&g_thermal_lock);
    if (thermal_find(m, callback, data) >= 0) {
        mg_lock_release(&g_thermal_lock);
        return THERMAL_EINVAL; /* (Android's: "Callback already added".) */
    }
    i = thermal_find(NULL, 0, NULL);
    if (i < 0) {
        mg_lock_release(&g_thermal_lock);
        return THERMAL_ENOMEM;
    }
    g_thermal[i].manager = m;
    g_thermal[i].callback = callback;
    g_thermal[i].data = data;
    mg_lock_release(&g_thermal_lock);
    told = (g_thermal_listener *)mg_alloc(sizeof(*told));
    told->manager = m;
    told->callback = callback;
    told->data = data;
    t = mg_thread_start(thermal_tell, told, ((size_t)256 << 10) + MG_STACK_FAULT_ROOM, "thermal");
    if (t) mg_thread_detach(t);
    else free(told);
    return 0;
}

static int g_thermal_unregister(void *m, mg_addr callback, void *data)
{
    int i;
    mg_lock_acquire(&g_thermal_lock);
    i = m && callback ? thermal_find(m, callback, data) : -1;
    if (i >= 0) memset(&g_thermal[i], 0, sizeof(g_thermal[i]));
    mg_lock_release(&g_thermal_lock);
    return i >= 0 ? 0 : THERMAL_EINVAL; /* (Android's: "Thermal callback not found".) */
}

/*
 * Surface control (ASurfaceControl and ASurfaceTransaction, Android 10 and later): the system compositor's layers, which an
 * app gives buffers to directly. Android's SurfaceFlinger composes them into the display; here a window's pictures reach the
 * shell through the layer's own views (drivers/mg_java.c), so the layers of a window are composed here, into that window: a
 * layer made from a window (ASurfaceControl_createFromWindow) is its root, layers made under it are its children, and each
 * transaction applied draws the window again from the buffers its layers hold, siblings in their z order, by their geometry
 * (source and destination, or position, scale and crop), clipped to the window. Where the window can take a frame on the
 * graphics processor (its ops' compose: a SurfaceView's, drivers/mg_java_ndk.c), the buffers' textures are drawn into a
 * texture of the window's, which the shell shows, nothing read back, as SurfaceFlinger composes them (ndk/mg_egl.c,
 * mg_egl_ahb_compose). Else each AHardwareBuffer is read back (AHardwareBuffer_lock, ndk/mg_ahb.c) and copied into the
 * window's software buffer (ANativeWindow_lock, unlockAndPost): for Chrome's page, every frame a read-back of a 1440x2308
 * buffer, a copy, a conversion into a bitmap and that bitmap's upload, 13 MB each, and 13 MB of memory for the CPU kept for
 * every buffer of its queue, the window's own and two bitmaps -- addresses Chrome ran short of while a page was scrolled,
 * its GPU contexts lost on an allocation Direct3D refused (Megler 778, HP Elite x3). Buffers are drawn as they are, not
 * blended, and only without a transform; a layer whose buffer is of another format than 32 bits a pixel is left out. Then
 * the transaction's callbacks are called, on the thread that applied it, which the platform allows (Chromium's post
 * themselves to the thread that wants them): committed, then complete, with stats that name each layer the transaction
 * changed, no present fence and no release fences (a buffer that was drawn or copied is free as soon as the next one
 * replaces it: what the app draws into it next comes after on the graphics processor), the latch time now.
 *
 * Chrome 158, which Megler tells it is on Android 14, draws its whole page so (gpu::ImageTransportSurface::CreatePresenter:
 * features::IsAndroidSurfaceControlEnabled is true from Android 10 on): its compositor gives its frames to a layer under its
 * SurfaceView's window, and with no layer it had nothing to show, nor any transaction acknowledged. Every function is there
 * because Chromium loads them all by dlsym, those of each Android up to the one the platform says it is -- setPosition,
 * setScale and setCrop from 12 on, setFrameTimeline from 13, ASurfaceControl_fromJava and setExtendedRangeBrightness from 14
 * -- and LOG(FATAL)s at one that is missing (ui/gfx/android/android_surface_control_compat.cc): the WebView's start ended so
 * at Android 10's, and Chrome's at "Unable to load ASurfaceControl_fromJava on sdk 34" (0.1.0.760). A Java SurfaceControl
 * (fromJava) is no layer of a window here: NULL. Dataspaces, HDR metadata, damage, frame rates and timelines change nothing.
 */
#define SC_MAGIC 0x5343544Cu           /* 'SCTL' */
#define ST_MAGIC 0x53544e58u

typedef struct g_arect {
    i32 left, top, right, bottom;
} g_arect;

typedef struct g_sc {
    u32 magic;
    volatile i32 refs;
    struct g_sc *parent;               /* a reference; NULL for a window's own layer, or one taken out of the tree */
    mg_nwindow *window;                /* a window's own layer: its window (a reference) */
    void *buffer;                      /* an AHardwareBuffer (a reference), or NULL */
    bool visible, opaque;
    i32 z;
    bool has_src, has_dst, has_crop;
    g_arect src, dst, crop;
    i32 transform;
    i32 x, y;
    float sx, sy;
    char name[40];
    struct g_sc *next;                 /* every layer (g_scs) */
} g_sc;

enum { CH_PARENT = 1, CH_VISIBLE = 2, CH_Z = 4, CH_BUFFER = 8, CH_GEOMETRY = 16, CH_POSITION = 32, CH_SCALE = 64, CH_CROP = 128, CH_OPAQUE = 256 };

/* What a transaction changes of one layer, until it is applied. */
typedef struct g_change {
    g_sc *sc;                          /* a reference */
    u32 mask;
    g_sc *parent;                      /* a reference, or NULL */
    bool visible, opaque;
    i32 z;
    void *buffer;                      /* a reference, or NULL */
    g_arect src, dst, crop;
    i32 transform;
    i32 x, y;
    float sx, sy;
} g_change;

typedef struct g_stransaction {
    u32 magic;
    g_change *ch;
    int n, cap;
    mg_addr on_complete, on_commit;    /* the app's callbacks, and their contexts */
    void *complete_ctx, *commit_ctx;
} g_stransaction;

/* What a transaction's callbacks are told (ASurfaceTransactionStats). */
typedef struct g_stats {
    i64 latch;
    int n;
    g_sc **scs;
} g_stats;

static mg_lock g_sc_lock = MG_LOCK_INIT;
static g_sc *g_scs;

typedef int (*ahb_lock_fn)(void *, u64, int, const void *, void **);
typedef int (*ahb_unlock_fn)(void *, int *);
typedef void (*ahb_ref_fn)(void *);
typedef void (*ahb_describe_fn)(const void *, void *);
static struct {
    ahb_lock_fn lock;
    ahb_unlock_fn unlock;
    ahb_ref_fn acquire, release;
    ahb_describe_fn describe;
} A;

static bool ahb_found(void)
{
    if (!A.lock) {
        A.unlock = (ahb_unlock_fn)mg_bionic_find("AHardwareBuffer_unlock");
        A.acquire = (ahb_ref_fn)mg_bionic_find("AHardwareBuffer_acquire");
        A.release = (ahb_ref_fn)mg_bionic_find("AHardwareBuffer_release");
        A.describe = (ahb_describe_fn)mg_bionic_find("AHardwareBuffer_describe");
        A.lock = (ahb_lock_fn)mg_bionic_find("AHardwareBuffer_lock");
    }
    return A.lock && A.unlock && A.acquire && A.release && A.describe;
}
static void buffer_ref(void *b) { if (b && ahb_found()) A.acquire(b); }
static void buffer_unref(void *b) { if (b && ahb_found()) A.release(b); }

static g_sc *sc_of(void *p)
{
    g_sc *s = (g_sc *)p;
    return s && s->magic == SC_MAGIC ? s : NULL;
}

static g_sc *sc_new(g_sc *parent, mg_nwindow *window, const char *name)
{
    g_sc *s = (g_sc *)mg_alloc(sizeof(*s));
    s->magic = SC_MAGIC;
    s->refs = 1;
    s->parent = parent;
    s->window = window;
    s->visible = true;
    s->sx = s->sy = 1.0f;
    mg_strlcpy(s->name, name ? name : "", sizeof(s->name));
    if (parent) mg_atomic_add(&parent->refs, 1);
    if (window) mg_nwindow_acquire(window);
    mg_lock_acquire(&g_sc_lock);
    s->next = g_scs;
    g_scs = s;
    mg_lock_release(&g_sc_lock);
    return s;
}

static void sc_unref(g_sc *s)
{
    g_sc **at;
    if (!s || mg_atomic_add(&s->refs, -1) != 0) return;
    mg_lock_acquire(&g_sc_lock);
    for (at = &g_scs; *at; at = &(*at)->next)
        if (*at == s) {
            *at = s->next;
            break;
        }
    mg_lock_release(&g_sc_lock);
    s->magic = 0;
    buffer_unref(s->buffer);
    if (s->window) mg_nwindow_release(s->window);
    sc_unref(s->parent);
    free(s);
}

static void *g_sc_from_window(mg_nwindow *window, const char *name)
{
    if (!window || !mg_nwindow_valid(window)) return NULL;
    return sc_new(NULL, window, name);
}
static void *g_sc_create(void *parent, const char *name)
{
    g_sc *p = sc_of(parent);
    if (!p) return NULL;
    return sc_new(p, NULL, name);
}
static void *g_sc_from_java(void *env, void *surface_control)
{
    (void)env;
    (void)surface_control;
    mg_note_once("ASurfaceControl_fromJava: a Java SurfaceControl is no layer of a window's here; NULL");
    return NULL;
}
static void g_sc_acquire(void *p) { g_sc *s = sc_of(p); if (s) mg_atomic_add(&s->refs, 1); }
static void g_sc_release(void *p) { sc_unref(sc_of(p)); }

static void *g_st_create(void)
{
    g_stransaction *t = (g_stransaction *)mg_alloc(sizeof(*t));
    t->magic = ST_MAGIC;
    return t;
}

static g_stransaction *st_of(void *p)
{
    g_stransaction *t = (g_stransaction *)p;
    return t && t->magic == ST_MAGIC ? t : NULL;
}

/* The transaction's entry for a layer, made the first time (with a reference to the layer). NULL for no layer of these. */
static g_change *change_of(void *tp, void *scp)
{
    g_stransaction *t = st_of(tp);
    g_sc *s = sc_of(scp);
    int i;
    if (!t || !s) return NULL;
    for (i = 0; i < t->n; i++)
        if (t->ch[i].sc == s) return &t->ch[i];
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 8;
        t->ch = (g_change *)mg_realloc(t->ch, sizeof(g_change) * (size_t)t->cap);
    }
    memset(&t->ch[t->n], 0, sizeof(g_change));
    t->ch[t->n].sc = s;
    mg_atomic_add(&s->refs, 1);
    return &t->ch[t->n++];
}

static void changes_clear(g_stransaction *t)
{
    int i;
    for (i = 0; i < t->n; i++) {
        if (t->ch[i].mask & CH_BUFFER) buffer_unref(t->ch[i].buffer);
        if (t->ch[i].mask & CH_PARENT) sc_unref(t->ch[i].parent);
        sc_unref(t->ch[i].sc);
    }
    t->n = 0;
}

static void g_st_delete(void *p)
{
    g_stransaction *t = st_of(p);
    if (!t) return;
    changes_clear(t);
    free(t->ch);
    t->magic = 0;
    free(t);
}

static void g_st_set_buffer(void *t, void *sc, void *buffer, int fence)
{
    g_change *c = change_of(t, sc);
    /* (A fence of this layer's is signalled when it is made: ndk/mg_egl.c's fence syncs.) */
    if (fence >= 0) mg_fd_close(fence);
    if (!c) return;
    if (c->mask & CH_BUFFER) buffer_unref(c->buffer);
    c->buffer = buffer;
    buffer_ref(buffer);
    c->mask |= CH_BUFFER;
}
static void g_st_reparent(void *t, void *sc, void *parent)
{
    g_change *c = change_of(t, sc);
    if (!c) return;
    if (c->mask & CH_PARENT) sc_unref(c->parent);
    c->parent = sc_of(parent);
    if (c->parent) mg_atomic_add(&c->parent->refs, 1);
    c->mask |= CH_PARENT;
}
static void g_st_visibility(void *t, void *sc, i32 visibility)
{
    g_change *c = change_of(t, sc);
    if (!c) return;
    c->visible = (i8)visibility != 0;  /* ASURFACE_TRANSACTION_VISIBILITY_HIDE 0, SHOW 1 */
    c->mask |= CH_VISIBLE;
}
static void g_st_z(void *t, void *sc, i32 z)
{
    g_change *c = change_of(t, sc);
    if (!c) return;
    c->z = z;
    c->mask |= CH_Z;
}
static void g_st_transparency(void *t, void *sc, i32 transparency)
{
    g_change *c = change_of(t, sc);
    if (!c) return;
    c->opaque = (i8)transparency == 2;  /* ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE */
    c->mask |= CH_OPAQUE;
}
static void g_st_geometry(void *t, void *sc, const g_arect *src, const g_arect *dst, i32 transform)
{
    g_change *c = change_of(t, sc);
    if (!c || !src || !dst) return;
    c->src = *src;
    c->dst = *dst;
    c->transform = transform;
    c->mask |= CH_GEOMETRY;
}
static void g_st_position(void *t, void *sc, i32 x, i32 y)
{
    g_change *c = change_of(t, sc);
    if (!c) return;
    c->x = x;
    c->y = y;
    c->mask |= CH_POSITION;
}
static void g_st_scale(void *t, void *sc, gfloat x, gfloat y)
{
    g_change *c = change_of(t, sc);
    if (!c) return;
    c->sx = mg_gf(x);
    c->sy = mg_gf(y);
    c->mask |= CH_SCALE;
}
static void g_st_crop(void *t, void *sc, const g_arect *crop)
{
    g_change *c = change_of(t, sc);
    if (!c || !crop) return;
    c->crop = *crop;
    c->mask |= CH_CROP;
}
static void g_st_on_complete(void *tp, void *ctx, mg_addr fn)
{
    g_stransaction *t = st_of(tp);
    if (!t) return;
    t->on_complete = fn;
    t->complete_ctx = ctx;
}
static void g_st_on_commit(void *tp, void *ctx, mg_addr fn)
{
    g_stransaction *t = st_of(tp);
    if (!t) return;
    t->on_commit = fn;
    t->commit_ctx = ctx;
}
static void g_st_nothing3(void *t, void *a, void *b) { (void)t; (void)a; (void)b; }
static void g_st_nothing4(void *t, void *a, void *b, void *c) { (void)t; (void)a; (void)b; (void)c; }
static void g_st_nothing2(void *t, void *a) { (void)t; (void)a; }
static void g_st_nothing5(void *t, void *a, void *b, void *c, void *d) { (void)t; (void)a; (void)b; (void)c; (void)d; }
/* (Android 10's setDesiredPresentTime, 12's setBufferTransform, setFrameRateWithChangeStrategy and 14's clearFrameRate, which
   Facebook's AV1 decoder looks up: a frame is shown when it is applied, and a buffer's transform is not drawn.) */
static void g_st_present_time(void *t, i64 when) { (void)t; (void)when; }
static void g_st_brightness(void *t, void *sc, gfloat a, gfloat b) { (void)t; (void)sc; (void)a; (void)b; }
static void g_st_frame_timeline(void *t, i64 vsync_id) { (void)t; (void)vsync_id; }

/* The window a layer is under (its root's), or NULL when it is under none. */
static g_sc *root_of(g_sc *s)
{
    int depth;
    for (depth = 0; s && s->parent && depth < 64; depth++) s = s->parent;
    return s && s->window ? s : NULL;
}

typedef struct g_ahb_desc {
    u32 width, height, layers, format;
    u64 usage;
    u32 stride, rfu0;
    u64 rfu1;
} g_ahb_desc;

/*
 * Where a layer's buffer goes in the window, by its geometry (source and destination, or position, scale and crop): the part
 * of the buffer and the place in the window, rows top first. False where nothing of it is drawn, and for a buffer of another
 * format than 32 bits a pixel.
 */
static bool layer_rects(const g_sc *s, g_ahb_desc *d, g_arect *src, g_arect *dst)
{
    if (!ahb_found()) return false;
    memset(d, 0, sizeof(*d));
    A.describe(s->buffer, d);
    if (d->format != 1 && d->format != 2) {     /* R8G8B8A8, R8G8B8X8: the window's own layout */
        mg_note_once("surface control: a layer's buffer of format %u is not composed (32-bit RGBA ones are)", d->format);
        return false;
    }
    if (s->transform) mg_note_once("surface control: a layer's transform %d is not done; its buffer is copied as it is", s->transform);
    src->left = 0, src->top = 0, src->right = (i32)d->width, src->bottom = (i32)d->height;
    if (s->has_src) *src = s->src;
    else if (s->has_crop) *src = s->crop;
    if (s->has_dst) *dst = s->dst;
    else {
        dst->left = s->x;
        dst->top = s->y;
        dst->right = s->x + (i32)((float)(src->right - src->left) * s->sx + 0.5f);
        dst->bottom = s->y + (i32)((float)(src->bottom - src->top) * s->sy + 0.5f);
    }
    if (src->left < 0) src->left = 0;
    if (src->top < 0) src->top = 0;
    if (src->right > (i32)d->width) src->right = (i32)d->width;
    if (src->bottom > (i32)d->height) src->bottom = (i32)d->height;
    return src->right > src->left && src->bottom > src->top && dst->right > dst->left && dst->bottom > dst->top;
}

/* The window's software buffer being drawn into (compose_cpu). */
typedef struct g_win {
    u8 *bits;
    i32 width, height, stride;
} g_win;

/* Copy a layer's buffer into the window's buffer by its geometry: nearest pixel where the sizes differ, clipped to the window. */
static void blit(const g_sc *s, void *ctx)
{
    const g_win *win = (const g_win *)ctx;
    g_ahb_desc d;
    g_arect src, dst;
    u8 *pix = NULL;
    i32 y, sw, sh, dw, dh, ww = win->width, wh = win->height;
    if (!layer_rects(s, &d, &src, &dst)) return;
    sw = src.right - src.left, sh = src.bottom - src.top, dw = dst.right - dst.left, dh = dst.bottom - dst.top;
    if (A.lock(s->buffer, 3 /* AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN */, -1, NULL, (void **)&pix) != 0 || !pix) return;
    for (y = dst.top < 0 ? 0 : dst.top; y < dst.bottom && y < wh; y++) {
        const u32 *from = (const u32 *)(const void *)(pix + ((size_t)(src.top + (i64)(y - dst.top) * sh / dh) * d.stride) * 4);
        u32 *to = (u32 *)(void *)(win->bits + (size_t)y * (size_t)win->stride * 4);
        i32 x0 = dst.left < 0 ? 0 : dst.left, x1 = dst.right < ww ? dst.right : ww, x;
        if (x0 >= x1) continue;
        if (sw == dw) {
            memcpy(to + x0, from + src.left + (x0 - dst.left), (size_t)(x1 - x0) * 4);
        } else {
            for (x = x0; x < x1; x++) to[x] = from[src.left + (i32)((i64)(x - dst.left) * sw / dw)];
        }
    }
    A.unlock(s->buffer, NULL);
}

/* A layer as the graphics processor draws it (compose_gpu): added to the list, the lowest first. */
typedef struct g_layers {
    mg_nwindow_layer *a;
    int n, cap;
} g_layers;

static void collect(const g_sc *s, void *ctx)
{
    g_layers *l = (g_layers *)ctx;
    g_ahb_desc d;
    g_arect src, dst;
    if (!layer_rects(s, &d, &src, &dst)) return;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->a = (mg_nwindow_layer *)mg_realloc(l->a, sizeof(*l->a) * (size_t)l->cap);
    }
    l->a[l->n].buffer = s->buffer;
    l->a[l->n].src[0] = src.left, l->a[l->n].src[1] = src.top, l->a[l->n].src[2] = src.right, l->a[l->n].src[3] = src.bottom;
    l->a[l->n].dst[0] = dst.left, l->a[l->n].dst[1] = dst.top, l->a[l->n].dst[2] = dst.right, l->a[l->n].dst[3] = dst.bottom;
    l->n++;
}

/* Under g_sc_lock: `s`'s layers under it, each given to `fn` in z order, a layer's own buffer above those under it with z < 0. */
static void walk_tree(g_sc *s, void (*fn)(const g_sc *s, void *ctx), void *ctx, int depth)
{
    g_sc *kids[64], *k;
    int n = 0, i, j;
    if (depth > 32 || !s->visible) return;
    for (k = g_scs; k && n < 64; k = k->next)
        if (k->parent == s) kids[n++] = k;
    /* By z; among equals the older first (the list is newest first, so reversed before the stable sort). */
    for (i = 0; i < n / 2; i++) {
        g_sc *x = kids[i];
        kids[i] = kids[n - 1 - i];
        kids[n - 1 - i] = x;
    }
    for (i = 1; i < n; i++)
        for (j = i; j > 0 && kids[j - 1]->z > kids[j]->z; j--) {
            g_sc *x = kids[j];
            kids[j] = kids[j - 1];
            kids[j - 1] = x;
        }
    for (i = 0; i < n; i++)
        if (kids[i]->z < 0) walk_tree(kids[i], fn, ctx, depth + 1);
    if (s->buffer) fn(s, ctx);
    for (i = 0; i < n; i++)
        if (kids[i]->z >= 0) walk_tree(kids[i], fn, ctx, depth + 1);
}

typedef struct g_anw_buffer {
    i32 width, height, stride, format;
    void *bits;
    u32 reserved[6];
} g_anw_buffer;

/*
 * The window's frame drawn from its layers on the graphics processor, by the window (its ops' compose): false where it
 * cannot be, and the frame is copied in memory (compose_cpu).
 */
static bool compose_gpu(g_sc *root)
{
    static volatile i32 said;
    g_layers l;
    int width = 0, height = 0;
    bool ok;
    const mg_nwindow_ops *ops = root->window->ops;
    if (!ops || !ops->compose) return false;
    memset(&l, 0, sizeof(l));
    mg_nwindow_buffer_size(root->window, &width, &height);
    if (width <= 0 || height <= 0) return false;
    walk_tree(root, collect, &l, 0);
    ok = ops->compose(root->window, l.a, l.n, width, height);
    free(l.a);
    if (ok && !mg_atomic_xchg(&said, 1))
        mg_info("surface control: the layers of \"%s\" composed into its window on the graphics processor, %dx%d, the first time: "
                "their buffers drawn into a texture the window shows, nothing read back", root->name, width, height);
    if (!ok && said)
        mg_note_once("surface control: a frame of a window composed on the graphics processor before could not be: copied in memory");
    return ok;
}

/* The window's frame copied from its layers' buffers in memory: each read back, into the window's software buffer. */
static void compose_cpu(g_sc *root)
{
    g_anw_buffer b;
    i32 y;
    memset(&b, 0, sizeof(b));
    if (g_nw_lock(root->window, &b, NULL) != 0 || !b.bits) return;
    if (b.format == 1 || b.format == 2) {
        static volatile i32 said;
        g_win win;
        win.bits = (u8 *)b.bits;
        win.width = b.width;
        win.height = b.height;
        win.stride = b.stride;
        for (y = 0; y < b.height; y++) memset((u8 *)b.bits + (size_t)y * (size_t)b.stride * 4, 0, (size_t)b.width * 4);
        walk_tree(root, blit, &win, 0);
        if (!mg_atomic_xchg(&said, 1))
            mg_info("surface control: the layers of \"%s\" composed into its window, %dx%d, the first time (each frame read back and copied)", root->name, b.width, b.height);
    } else {
        mg_note_once("surface control: a window of format %d is not composed into (32-bit RGBA ones are)", b.format);
    }
    g_nw_unlock(root->window);
}

/* A window drawn again from its layers. Under g_sc_lock. */
static void compose(g_sc *root)
{
    if (!root->window || !mg_nwindow_valid(root->window)) return;
    if (!compose_gpu(root)) compose_cpu(root);
}

static g_stats *stats_of(const g_stransaction *t)
{
    g_stats *st = (g_stats *)mg_alloc(sizeof(*st));
    int i;
    st->latch = (i64)mg_time_monotonic_ns();
    st->scs = (g_sc **)mg_alloc(sizeof(g_sc *) * (size_t)(t->n ? t->n : 1));
    for (i = 0; i < t->n; i++) {
        st->scs[st->n++] = t->ch[i].sc;
        mg_atomic_add(&t->ch[i].sc->refs, 1);
    }
    return st;
}
static void stats_free(g_stats *st)
{
    int i;
    for (i = 0; i < st->n; i++) sc_unref(st->scs[i]);
    free(st->scs);
    free(st);
}

static void g_st_apply(void *tp)
{
    g_stransaction *t = st_of(tp);
    g_sc *roots[16], *gone[64];
    void *old[64];
    int nroots = 0, ngone = 0, nold = 0, i, k;
    mg_addr complete, commit;
    void *complete_ctx, *commit_ctx;
    g_stats *st;
    if (!t) return;
    mg_lock_acquire(&g_sc_lock);
    for (i = 0; i < t->n; i++) {
        g_change *c = &t->ch[i];
        g_sc *s = c->sc, *r;
        if (c->mask & CH_PARENT) {
            /* (The window it leaves is drawn again without it. The old parent's reference is let go once the lock is: it may be the last.) */
            r = root_of(s);
            for (k = 0; k < nroots && roots[k] != r; k++) { }
            if (r && k == nroots && nroots < 16) roots[nroots++] = r;
            if (ngone < 64) gone[ngone++] = s->parent;
            s->parent = c->parent;
            c->parent = NULL;
            c->mask &= ~(u32)CH_PARENT;
        }
        if (c->mask & CH_VISIBLE) s->visible = c->visible;
        if (c->mask & CH_Z) s->z = c->z;
        if (c->mask & CH_OPAQUE) s->opaque = c->opaque;
        if (c->mask & CH_BUFFER) {
            if (nold < 64) old[nold++] = s->buffer;
            s->buffer = c->buffer;
            c->buffer = NULL;
            c->mask &= ~(u32)CH_BUFFER;
        }
        if (c->mask & CH_GEOMETRY) {
            s->src = c->src, s->dst = c->dst, s->transform = c->transform;
            s->has_src = s->has_dst = true;
        }
        if (c->mask & CH_POSITION) s->x = c->x, s->y = c->y, s->has_dst = false;
        if (c->mask & CH_SCALE) s->sx = c->sx, s->sy = c->sy, s->has_dst = false;
        if (c->mask & CH_CROP) s->crop = c->crop, s->has_crop = true, s->has_src = false;
        r = root_of(s);
        for (k = 0; k < nroots && roots[k] != r; k++) { }
        if (r && k == nroots && nroots < 16) roots[nroots++] = r;
    }
    for (i = 0; i < nroots; i++) compose(roots[i]);
    mg_lock_release(&g_sc_lock);
    for (i = 0; i < nold; i++) buffer_unref(old[i]);
    for (i = 0; i < ngone; i++) sc_unref(gone[i]);
    complete = t->on_complete, complete_ctx = t->complete_ctx;
    commit = t->on_commit, commit_ctx = t->commit_ctx;
    t->on_complete = t->on_commit = 0;
    st = stats_of(t);
    changes_clear(t);
    if (commit) MG_GFN(void (*)(void *, void *), commit)(commit_ctx, st);
    if (complete) MG_GFN(void (*)(void *, void *), complete)(complete_ctx, st);
    stats_free(st);
}

static int g_stats_fence(void *stats) { (void)stats; return -1; }
static int g_stats_release_fence(void *stats, void *sc) { (void)stats; (void)sc; return -1; }
static i64 g_stats_latch(void *stats) { return stats ? ((g_stats *)stats)->latch : 0; }
/* The layers the transaction changed, in an array the app gives back (releaseASurfaceControls): its count before it. */
static void g_stats_controls(void *stats, void ***out, size_t *count)
{
    g_stats *st = (g_stats *)stats;
    void **a;
    int i;
    if (out) *out = NULL;
    if (count) *count = 0;
    if (!st || !out) return;
    a = (void **)mg_alloc(sizeof(void *) * (size_t)(st->n + 1));
    a[0] = (void *)(uintptr_t)st->n;
    for (i = 0; i < st->n; i++) {
        a[i + 1] = st->scs[i];
        mg_atomic_add(&st->scs[i]->refs, 1);
    }
    *out = a + 1;
    if (count) *count = (size_t)st->n;
}
static void g_stats_release_controls(void **controls)
{
    uintptr_t n, i;
    if (!controls) return;
    n = (uintptr_t)controls[-1];
    for (i = 0; i < n; i++) sc_unref(sc_of(controls[i]));
    free(controls - 1);
}

/* Tracing: off. */
static int g_trace_enabled(void) { return 0; }
static void g_trace_begin(const char *name) { (void)name; }
static void g_trace_end(void) { }

#define N(n, f) MG_WRAP(n, f)

const mg_sym mg_tab_ndk[] = {
    N("ASystemFontIterator_open", g_font_iter_open), N("ASystemFontIterator_next", g_font_iter_next),
    N("ASystemFontIterator_close", g_font_iter_close), N("AFont_close", g_font_close), N("AFont_getFontFilePath", g_font_path),
    N("AFont_getWeight", g_font_weight), N("AFont_isItalic", g_font_italic), N("AFont_getLocale", g_font_locale),
    N("AFont_getCollectionIndex", g_font_zero), N("AFont_getAxisCount", g_font_zero), N("AFont_getAxisTag", g_font_axis_tag),
    N("AFont_getAxisValue", g_font_axis_value),
    N("AThermal_acquireManager", g_thermal_acquire), N("AThermal_releaseManager", g_thermal_release),
    N("AThermal_getCurrentThermalStatus", g_thermal_status), N("AThermal_getThermalHeadroom", g_thermal_headroom),
    N("AThermal_registerThermalStatusListener", g_thermal_register), N("AThermal_unregisterThermalStatusListener", g_thermal_unregister),
    N("ASharedMemory_create", g_ashmem_create), N("ASharedMemory_getSize", g_ashmem_size), N("ASharedMemory_setProt", g_ashmem_set_prot),
    N("ASharedMemory_dupFromJava", g_ashmem_from_java),
    N("ASurfaceControl_createFromWindow", g_sc_from_window), N("ASurfaceControl_create", g_sc_create), N("ASurfaceControl_acquire", g_sc_acquire),
    N("ASurfaceControl_release", g_sc_release), N("ASurfaceControl_fromJava", g_sc_from_java), N("ASurfaceTransaction_create", g_st_create),
    N("ASurfaceTransaction_delete", g_st_delete), N("ASurfaceTransaction_apply", g_st_apply), N("ASurfaceTransaction_setOnComplete", g_st_on_complete),
    N("ASurfaceTransaction_setOnCommit", g_st_on_commit), N("ASurfaceTransaction_reparent", g_st_reparent),
    N("ASurfaceTransaction_setVisibility", g_st_visibility), N("ASurfaceTransaction_setZOrder", g_st_z),
    N("ASurfaceTransaction_setBuffer", g_st_set_buffer), N("ASurfaceTransaction_setGeometry", g_st_geometry),
    N("ASurfaceTransaction_setPosition", g_st_position), N("ASurfaceTransaction_setScale", g_st_scale), N("ASurfaceTransaction_setCrop", g_st_crop),
    N("ASurfaceTransaction_setBufferTransparency", g_st_transparency), N("ASurfaceTransaction_setDamageRegion", g_st_nothing4),
    N("ASurfaceTransaction_setBufferDataSpace", g_st_nothing3), N("ASurfaceTransaction_setHdrMetadata_cta861_3", g_st_nothing3),
    N("ASurfaceTransaction_setHdrMetadata_smpte2086", g_st_nothing3), N("ASurfaceTransaction_setFrameRate", g_st_nothing4),
    N("ASurfaceTransaction_setEnableBackPressure", g_st_nothing3), N("ASurfaceTransaction_setExtendedRangeBrightness", g_st_brightness),
    N("ASurfaceTransaction_setFrameTimeline", g_st_frame_timeline),
    N("ASurfaceTransaction_setBufferTransform", g_st_nothing3), N("ASurfaceTransaction_setDesiredPresentTime", g_st_present_time),
    N("ASurfaceTransaction_setFrameRateWithChangeStrategy", g_st_nothing5), N("ASurfaceTransaction_clearFrameRate", g_st_nothing2),
    N("ASurfaceTransactionStats_getPresentFenceFd", g_stats_fence), N("ASurfaceTransactionStats_getLatchTime", g_stats_latch),
    N("ASurfaceTransactionStats_getASurfaceControls", g_stats_controls),
    N("ASurfaceTransactionStats_releaseASurfaceControls", g_stats_release_controls),
    N("ASurfaceTransactionStats_getPreviousReleaseFenceFd", g_stats_release_fence),
    N("ANativeWindow_acquire", mg_nwindow_acquire), N("ANativeWindow_release", mg_nwindow_release),
    N("ANativeWindow_getWidth", g_nw_width), N("ANativeWindow_getHeight", g_nw_height), N("ANativeWindow_getFormat", g_nw_format),
    N("ANativeWindow_setBuffersGeometry", g_nw_set_geometry), N("ANativeWindow_lock", g_nw_lock),
    N("ANativeWindow_unlockAndPost", g_nw_unlock), N("ANativeWindow_setBuffersTransform", g_nw_ok), N("ANativeWindow_setFrameRate", g_nw_ok),
    N("ANativeWindow_setFrameRateWithChangeStrategy", g_nw_ok), N("ANativeWindow_clearFrameRate", g_nw_ok),
    N("ANativeWindow_setBuffersDataSpace", g_nw_set_dataspace), N("ANativeWindow_getBuffersDataSpace", g_nw_dataspace),
    N("ANativeWindow_getBuffersDefaultDataSpace", g_nw_default_dataspace), N("ANativeWindow_tryAllocateBuffers", g_nw_allocate),
    N("ALooper_forThread", g_looper_for_thread), N("ALooper_prepare", g_looper_prepare), N("ALooper_acquire", g_looper_acquire),
    N("ALooper_release", g_looper_release), N("ALooper_pollOnce", g_looper_poll_once), N("ALooper_pollAll", g_looper_poll_all),
    N("ALooper_wake", g_looper_wake), N("ALooper_addFd", g_looper_add_fd), N("ALooper_removeFd", g_looper_remove_fd),
    N("AChoreographer_getInstance", g_choreo_instance), N("AChoreographer_postFrameCallback", g_choreo_post),
    N("AChoreographer_postFrameCallbackDelayed", g_choreo_post_delayed),
#ifdef MG_WP81
    N("AChoreographer_postVsyncCallback", g_choreo_vsync),
    N("AChoreographerFrameCallbackData_getFrameTimeNanos", frame_time),
    N("AChoreographerFrameCallbackData_getFrameTimelinesLength", frame_length),
    N("AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex", frame_preferred),
    N("AChoreographerFrameCallbackData_getFrameTimelineVsyncId", frame_id),
    N("AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos", frame_expected),
    N("AChoreographerFrameCallbackData_getFrameTimelineDeadlineNanos", frame_deadline),
#endif
    N("AInputQueue_attachLooper", g_iq_attach), N("AInputQueue_detachLooper", g_iq_detach), N("AInputQueue_hasEvents", g_iq_has_events),
    N("AInputQueue_getEvent", g_iq_get_event), N("AInputQueue_preDispatchEvent", g_iq_pre_dispatch), N("AInputQueue_finishEvent", g_iq_finish),
    N("AInputEvent_getType", g_ev_type), N("AInputEvent_getDeviceId", g_ev_device), N("AInputEvent_getSource", g_ev_source),
    N("AMotionEvent_getAction", g_mo_action), N("AMotionEvent_getFlags", g_mo_flags), N("AMotionEvent_getMetaState", g_mo_meta),
    N("AMotionEvent_getButtonState", g_mo_buttons), N("AMotionEvent_getEdgeFlags", g_mo_edges), N("AMotionEvent_getActionButton", g_mo_action_button),
    N("AMotionEvent_getClassification", g_mo_zero), N("AMotionEvent_getDownTime", g_mo_down_time),
    N("AMotionEvent_getEventTime", g_mo_event_time), N("AMotionEvent_getPointerCount", g_mo_count), N("AMotionEvent_getPointerId", g_mo_pointer_id),
    N("AMotionEvent_getToolType", g_mo_tool), N("AMotionEvent_getX", g_mo_x), N("AMotionEvent_getY", g_mo_y),
    N("AMotionEvent_getRawX", g_mo_x), N("AMotionEvent_getRawY", g_mo_y), N("AMotionEvent_getPressure", g_mo_pressure),
    N("AMotionEvent_getSize", g_mo_size), N("AMotionEvent_getTouchMajor", g_mo_touch_major), N("AMotionEvent_getTouchMinor", g_mo_touch_minor),
    N("AMotionEvent_getToolMajor", g_mo_tool_major), N("AMotionEvent_getToolMinor", g_mo_tool_minor), N("AMotionEvent_getOrientation", g_mo_orientation),
    N("AMotionEvent_getAxisValue", g_mo_axis), N("AMotionEvent_getXOffset", g_mo_fzero0), N("AMotionEvent_getYOffset", g_mo_fzero0),
    N("AMotionEvent_getXPrecision", g_mo_fone0), N("AMotionEvent_getYPrecision", g_mo_fone0), N("AMotionEvent_getHistorySize", g_mo_hist_size),
    N("AMotionEvent_getHistoricalX", g_mo_hist_f), N("AMotionEvent_getHistoricalY", g_mo_hist_fy),
    N("AMotionEvent_getHistoricalEventTime", g_mo_hist_time),
    N("AKeyEvent_getAction", g_key_action), N("AKeyEvent_getKeyCode", g_key_code), N("AKeyEvent_getRepeatCount", g_key_repeat),
    N("AKeyEvent_getFlags", g_mo_flags), N("AKeyEvent_getMetaState", g_mo_meta), N("AKeyEvent_getScanCode", g_key_scan),
    N("AKeyEvent_getDownTime", g_mo_down_time), N("AKeyEvent_getEventTime", g_mo_event_time),
    N("AAssetManager_open", g_am_open), N("AAssetManager_openDir", g_am_open_dir),
    N("AAsset_close", g_asset_close), N("AAsset_read", g_asset_read), N("AAsset_seek", g_asset_seek), N("AAsset_seek64", g_asset_seek64),
    N("AAsset_getLength", g_asset_length), N("AAsset_getLength64", g_asset_length64), N("AAsset_getRemainingLength", g_asset_remaining),
    N("AAsset_getRemainingLength64", g_asset_remaining64), N("AAsset_getBuffer", g_asset_buffer), N("AAsset_isAllocated", g_asset_is_allocated),
    N("AAsset_openFileDescriptor", g_asset_open_fd), N("AAsset_openFileDescriptor64", g_asset_open_fd64),
    N("AAssetDir_getNextFileName", g_ad_next), N("AAssetDir_rewind", g_ad_rewind), N("AAssetDir_close", g_ad_close),
    N("AConfiguration_new", g_cfg_new), N("AConfiguration_delete", g_cfg_delete), N("AConfiguration_fromAssetManager", g_cfg_from_am),
    N("AConfiguration_copy", g_cfg_copy), N("AConfiguration_diff", g_cfg_diff), N("AConfiguration_getMcc", g_cfg_zero),
    N("AConfiguration_getMnc", g_cfg_zero), N("AConfiguration_getLanguage", g_cfg_language), N("AConfiguration_getCountry", g_cfg_country),
    N("AConfiguration_getOrientation", g_cfg_orientation), N("AConfiguration_getTouchscreen", g_cfg_touchscreen),
    N("AConfiguration_getDensity", g_cfg_density), N("AConfiguration_getKeyboard", g_cfg_one), N("AConfiguration_getNavigation", g_cfg_one),
    N("AConfiguration_getKeysHidden", g_cfg_one), N("AConfiguration_getNavHidden", g_cfg_one), N("AConfiguration_getSdkVersion", g_cfg_sdk),
    N("AConfiguration_getScreenSize", g_cfg_screen_size), N("AConfiguration_getScreenLong", g_cfg_screen_long),
    N("AConfiguration_getUiModeType", g_cfg_one), N("AConfiguration_getUiModeNight", g_cfg_night),
    N("AConfiguration_getScreenWidthDp", g_cfg_width_dp), N("AConfiguration_getScreenHeightDp", g_cfg_height_dp),
    N("AConfiguration_getSmallestScreenWidthDp", g_cfg_smallest_dp), N("AConfiguration_getLayoutDirection", g_cfg_zero),
    N("AConfiguration_setOrientation", g_cfg_set), N("AConfiguration_setDensity", g_cfg_set), N("AConfiguration_setSdkVersion", g_cfg_set),
    N("AConfiguration_setLanguage", g_cfg_set_str), N("AConfiguration_setCountry", g_cfg_set_str),
    N("ATrace_isEnabled", g_trace_enabled), N("ATrace_beginSection", g_trace_begin), N("ATrace_endSection", g_trace_end),
    MG_END
};
