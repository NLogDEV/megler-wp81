/*
 * Cameras for Java apps' android.hardware.Camera: megler.CameraNative's natives, which the framework's Camera (the overlay's,
 * core/framework-overlay/android/hardware/Camera.java) works through. The camera proper is the shell's (megler_camera_host in
 * megler.h: Windows.Media.Capture on a phone). What is here:
 *
 * - The cameras as the app asks for them: how many, which way each faces and how far its picture is turned, and the
 *   package manager's features (a camera, one at the back, one at the front, autofocus, a flash).
 * - A camera's pictures, as they come from the shell on a thread of its own, copied at once (the shell's memory is its own
 *   for the call alone) and turned from NV12 into NV21, which is what Android hands an app: three buffers, the one the
 *   shell's thread fills, the latest whole one, and the one the app's preview thread works from, so that neither waits
 *   for the other and a picture the app was slow to take is replaced by the next. No more pictures are kept than the rate
 *   the camera was started at, whatever rate the shell's camera streams at.
 * - The news the app's preview thread waits for (mg_jcamera_wait): a new picture, a focus that ended, the camera gone.
 * - A picture for the app: copied into its buffer as NV21 or YV12 (Android's two preview formats), or into a Bitmap for
 *   the view the preview is shown on, mirrored first for a front camera and then turned by the display orientation, as
 *   Android turns a preview (Camera.setDisplayOrientation), BT.601 video range to colour.
 *
 * Which thread the app's callbacks run on, its buffers, its parameters: the Java side's.
 */
#include "mg_java.h"

#include <stdlib.h>
#include <string.h>

#include "../dvm/mg_dvm.h"
#include "../host/mg_host.h"
#include "mg_java_gfx.h"

/* NEON where the compiler has it: the phone's ARM32 (MSVC) and the tests' ARM builds (gcc with -mfpu=neon, clang's AArch64). */
#if (MG_ARCH_ARM32 && defined(_MSC_VER)) || (defined(__GNUC__) && (defined(__ARM_NEON) || defined(__ARM_NEON__)))
#define MG_CAMERA_NEON 1
#include <arm_neon.h>
#else
#define MG_CAMERA_NEON 0
#endif

#define N(name) static void name(mg_jcall *c)

/* The shell's cameras: set when the app starts, before any of its code runs. */
static megler_camera_host g_host;

void mg_java_camera_set_host(const megler_camera_host *host)
{
    if (host) g_host = *host;
    else memset(&g_host, 0, sizeof(g_host));
}

static bool host_usable(void) { return g_host.count && g_host.info && g_host.open && g_host.start && g_host.stop && g_host.close; }

/* Android's ImageFormat numbers for the two preview formats every camera has. */
enum { FORMAT_NV21 = 17, FORMAT_YV12 = 0x32315659 };

typedef struct picture {
    u8 *data;                          /* NV21: the luma, packed, then the V, U pairs, packed */
    size_t cap;
    i32 width, height;
    i64 time_us;
} picture;

struct mg_jcamera {
    int index;
    void *cam;                         /* the shell's; NULL once closed */
    megler_camera_caps caps;
    mg_lock host_lock;                 /* the shell's calls for this camera, one at a time */
    mg_lock lock;                      /* everything below */
    mg_cond news;
    picture spare, ready, held;        /* the shell's thread fills spare; ready is the latest whole one; held is the app's */
    mg_lock view_lock;                 /* view, a copy of a held picture that a preview's own thread draws from */
    picture view;
    bool fresh;                        /* ready is newer than held */
    int focus_news;                    /* MG_JCAMERA_FOCUSED or _NOT_FOCUSED, not yet taken */
    bool gone, streaming;
    i32 width, height, fps;            /* as started */
    i64 frames, taken, started_ns;
    bool first_said;
    /* The shell's thread's alone: when the last picture kept was taken, and how many came sooner than the rate asked for. */
    i64 kept_us, dropped;
    bool kept_any;
};

/* The cameras open now, so that the app's end closes them (mg_java_camera_close_all). */
#define MAX_OPEN 8
static mg_lock g_open_lock = MG_LOCK_INIT;
static mg_jcamera *g_open[MAX_OPEN];

static const char *facing_name(int facing) { return facing == MEGLER_CAMERA_FRONT ? "front" : "back"; }

int mg_jcamera_count(void)
{
    int n;
    if (!host_usable()) return 0;
    n = g_host.count(g_host.user);
    return n > 0 ? n : 0;
}

bool mg_jcamera_info(int index, megler_camera_info *out)
{
    memset(out, 0, sizeof(*out));
    if (!host_usable() || index < 0 || index >= mg_jcamera_count() || !g_host.info(g_host.user, index, out)) return false;
    if (out->facing != MEGLER_CAMERA_FRONT) out->facing = MEGLER_CAMERA_BACK;
    out->orientation = ((out->orientation % 360) + 360) % 360 / 90 * 90;
    out->name[sizeof(out->name) - 1] = 0;
    return true;
}

/*
 * What the package manager says about cameras (PackageManager.hasSystemFeature). A back camera's focus and light may not be
 * known before it has been opened once (megler_camera_info's -1): focus is then taken as there, as nearly every phone's back
 * camera has it, and a light as not, which an app learns otherwise from the camera's parameters once it opens it.
 */
int mg_jcamera_features(void)
{
    int n = mg_jcamera_count(), i, f = 0;
    for (i = 0; i < n; i++) {
        megler_camera_info info;
        if (!mg_jcamera_info(i, &info)) continue;
        f |= MG_JCAMERA_ANY;
        if (info.facing == MEGLER_CAMERA_FRONT) {
            f |= MG_JCAMERA_HAS_FRONT;
        } else {
            f |= MG_JCAMERA_HAS_BACK;
            if (info.focus != 0) f |= MG_JCAMERA_HAS_AUTOFOCUS;
            if (info.light > 0) f |= MG_JCAMERA_HAS_FLASH;
        }
    }
    return f;
}

static void remember(mg_jcamera *c, bool on)
{
    int i;
    mg_lock_acquire(&g_open_lock);
    for (i = 0; i < MAX_OPEN; i++) {
        if (on && !g_open[i]) {
            g_open[i] = c;
            break;
        }
        if (!on && g_open[i] == c) {
            g_open[i] = NULL;
            break;
        }
    }
    mg_lock_release(&g_open_lock);
}

mg_jcamera *mg_jcamera_open(int index, int *error)
{
    megler_camera_info info;
    megler_camera_caps caps;
    mg_jcamera *c;
    void *cam;
    int err = MEGLER_CAMERA_FAILED, i;
    if (error) *error = MEGLER_CAMERA_FAILED;
    if (!mg_jcamera_info(index, &info)) {
        mg_warn("camera: there is no camera %d (%d cameras)", index, mg_jcamera_count());
        return NULL;
    }
    memset(&caps, 0, sizeof(caps));
    mg_info("camera: opening camera %d, at the %s, turned %d degrees: %s", index, facing_name(info.facing), info.orientation, info.name);
    cam = g_host.open(g_host.user, index, &caps, &err);
    caps.why[sizeof(caps.why) - 1] = 0;
    if (!cam) {
        if (error) *error = err;
        mg_warn("camera: camera %d could not be opened: %s%s%s", index,
                err == MEGLER_CAMERA_DENIED ? "the user or the system refused Megler the camera"
                : err == MEGLER_CAMERA_BUSY ? "something else has the camera"
                                          : "the shell could not open it",
                caps.why[0] ? ": " : "", caps.why);
        return NULL;
    }
    if (caps.size_count < 0) caps.size_count = 0;
    if (caps.size_count > MEGLER_CAMERA_MAX_SIZES) caps.size_count = MEGLER_CAMERA_MAX_SIZES;
    for (i = 0; i < caps.size_count; i++) {
        if (caps.sizes[i].max_fps <= 0) caps.sizes[i].max_fps = 30;
        if (caps.sizes[i].min_fps <= 0 || caps.sizes[i].min_fps > caps.sizes[i].max_fps) caps.sizes[i].min_fps = caps.sizes[i].max_fps;
    }
    c = (mg_jcamera *)mg_alloc(sizeof(*c));
    c->index = index;
    c->cam = cam;
    c->caps = caps;
    mg_lock_init(&c->host_lock);
    mg_lock_init(&c->lock);
    mg_lock_init(&c->view_lock);
    mg_cond_init(&c->news);
    remember(c, true);
    if (error) *error = MEGLER_CAMERA_OK;
    mg_info("camera: camera %d open: %d sizes, the largest %dx%d at %d to %d frames a second%s%s%s", index, caps.size_count,
            caps.size_count ? caps.sizes[0].width : 0, caps.size_count ? caps.sizes[0].height : 0, caps.size_count ? caps.sizes[0].min_fps : 0,
            caps.size_count ? caps.sizes[0].max_fps : 0, caps.focus ? ", focuses" : ", fixed focus", caps.macro ? ", close up too" : "",
            caps.torch ? ", a torch" : "");
    return c;
}

const megler_camera_caps *mg_jcamera_caps(mg_jcamera *c) { return c ? &c->caps : NULL; }

/* A picture from the shell, on its thread: NV12 into the spare buffer as NV21, which then becomes the latest. */
static MEGLER_CB void on_frame(void *core, const megler_camera_frame *f)
{
    mg_jcamera *c = (mg_jcamera *)core;
    picture *s = &c->spare, t;
    i32 w, h, cw, ch, x, y;
    size_t need;
    if (!f) {
        mg_lock_acquire(&c->lock);
        c->gone = true;
        mg_cond_broadcast(&c->news);
        mg_lock_release(&c->lock);
        mg_warn("camera: camera %d stopped for good (the shell says so)", c->index);
        return;
    }
    w = f->width;
    h = f->height;
    if (w <= 0 || h <= 0 || !f->y || !f->uv || f->y_stride < w || f->uv_stride < (w + 1) / 2 * 2) return;
    /*
     * No more pictures than were asked for. The shell takes the nearest rate its camera has, which may be faster (a phone's
     * preview streams at 30 frames a second, and the app is started at 15 where its range allows: Camera.startPreview); a
     * picture that comes sooner than four fifths of the asked period after the last one kept is dropped before it is copied.
     * Times that do not go forward are taken as no measure, and nothing is dropped by them.
     */
    if (c->fps > 0 && c->kept_any && f->time_us > c->kept_us && f->time_us - c->kept_us < (i64)800000 / c->fps) {
        c->dropped++;
        return;
    }
    c->kept_us = f->time_us;
    c->kept_any = true;
    cw = (w + 1) / 2;
    ch = (h + 1) / 2;
    need = (size_t)w * (size_t)h + (size_t)cw * (size_t)ch * 2;
    if (s->cap < need) {
        free(s->data);
        s->data = (u8 *)mg_try_alloc(need);
        s->cap = s->data ? need : 0;
        if (!s->data) { /* (no room: this picture is left out) */
            c->dropped++;
            return;
        }
    }
    for (y = 0; y < h; y++) memcpy(s->data + (size_t)y * (size_t)w, f->y + (size_t)y * (size_t)f->y_stride, (size_t)w);
    for (y = 0; y < ch; y++) {
        const u8 *uv = f->uv + (size_t)y * (size_t)f->uv_stride;
        u8 *vu = s->data + (size_t)w * (size_t)h + (size_t)y * (size_t)cw * 2;
        x = 0;
#if MG_CAMERA_NEON
        /* Eight pairs at a time, each pair's two bytes swapped. */
        for (; x + 8 <= cw; x += 8) vst1q_u8(vu + 2 * x, vrev16q_u8(vld1q_u8(uv + 2 * x)));
#endif
        for (; x < cw; x++) {
            vu[2 * x] = uv[2 * x + 1];
            vu[2 * x + 1] = uv[2 * x];
        }
    }
    s->width = w;
    s->height = h;
    s->time_us = f->time_us;
    mg_lock_acquire(&c->lock);
    t = c->ready;
    c->ready = *s;
    *s = t;
    c->fresh = true;
    c->frames++;
    if (!c->first_said) {
        c->first_said = true;
        mg_info("camera: camera %d's first picture, %dx%d, %lld ms after it was started", c->index, w, h,
                (long long)((mg_time_monotonic_ns() - (u64)c->started_ns) / 1000000));
    }
    mg_cond_broadcast(&c->news);
    mg_lock_release(&c->lock);
}

static MEGLER_CB void on_focus(void *core, bool focused)
{
    mg_jcamera *c = (mg_jcamera *)core;
    mg_lock_acquire(&c->lock);
    c->focus_news = focused ? MG_JCAMERA_FOCUSED : MG_JCAMERA_NOT_FOCUSED;
    mg_cond_broadcast(&c->news);
    mg_lock_release(&c->lock);
}

bool mg_jcamera_start(mg_jcamera *c, int width, int height, int fps)
{
    bool ok;
    if (!c || !c->cam) return false;
    mg_lock_acquire(&c->host_lock);
    if (c->streaming) {
        mg_lock_release(&c->host_lock);
        return true;
    }
    mg_lock_acquire(&c->lock);
    c->fresh = false;
    c->focus_news = 0;
    c->gone = false;
    c->first_said = false;
    c->frames = c->taken = c->dropped = 0;
    c->kept_any = false;
    c->started_ns = (i64)mg_time_monotonic_ns();
    c->width = width;
    c->height = height;
    c->fps = fps;
    mg_lock_release(&c->lock);
    ok = g_host.start(g_host.user, c->cam, width, height, fps, on_frame, c);
    c->streaming = ok;
    mg_lock_release(&c->host_lock);
    if (ok) mg_info("camera: camera %d streams at %dx%d, %d frames a second at most", c->index, width, height, fps);
    else mg_warn("camera: camera %d would not stream at %dx%d, %d frames a second", c->index, width, height, fps);
    return ok;
}

void mg_jcamera_stop(mg_jcamera *c)
{
    i64 frames;
    if (!c || !c->cam) return;
    mg_lock_acquire(&c->host_lock);
    if (!c->streaming) {
        mg_lock_release(&c->host_lock);
        return;
    }
    if (g_host.focus) g_host.focus(g_host.user, c->cam, MEGLER_CAMERA_FOCUS_NONE, NULL, NULL);
    g_host.stop(g_host.user, c->cam);
    c->streaming = false;
    mg_lock_release(&c->host_lock);
    mg_lock_acquire(&c->lock);
    c->fresh = false;
    c->focus_news = 0;
    frames = c->frames;
    mg_cond_broadcast(&c->news);
    mg_lock_release(&c->lock);
    mg_info("camera: camera %d stopped after %lld pictures, %lld of them taken by the app (and %lld that came sooner than asked for, dropped)", c->index,
            (long long)frames, (long long)c->taken, (long long)c->dropped);
}

int mg_jcamera_wait(mg_jcamera *c, int ms)
{
    int news = 0;
    u64 until;
    if (!c) return MG_JCAMERA_GONE;
    until = mg_time_monotonic_ns() + (u64)(ms > 0 ? ms : 0) * 1000000ull;
    mg_lock_acquire(&c->lock);
    for (;;) {
        u64 now;
        if (c->focus_news) {
            news |= c->focus_news;
            c->focus_news = 0;
        }
        if (c->fresh) {
            picture t = c->held;
            c->held = c->ready;
            c->ready = t;
            c->fresh = false;
            c->taken++;
            news |= MG_JCAMERA_FRAME;
        }
        if (c->gone || !c->cam) news |= MG_JCAMERA_GONE;
        now = mg_time_monotonic_ns();
        if (news || now >= until) break;
        mg_cond_wait_ns(&c->news, &c->lock, until - now);
    }
    mg_lock_release(&c->lock);
    return news;
}

void mg_jcamera_counts(mg_jcamera *c, i64 *kept, i64 *dropped)
{
    *kept = *dropped = 0;
    if (!c) return;
    mg_lock_acquire(&c->lock);
    *kept = c->frames;
    *dropped = c->dropped;
    mg_lock_release(&c->lock);
}

i32 mg_jcamera_size(mg_jcamera *c) { return c && c->held.data ? c->held.width << 16 | (c->held.height & 0xffff) : 0; }

i64 mg_jcamera_time(mg_jcamera *c) { return c && c->held.data ? c->held.time_us : 0; }

/* Android's sizes: NV21 is the luma and the chroma at a quarter; YV12's rows are 16-byte aligned, the chroma's as well. */
size_t mg_jcamera_frame_bytes(i32 width, i32 height, int format)
{
    if (width <= 0 || height <= 0) return 0;
    if (format == FORMAT_YV12) {
        size_t ys = ((size_t)width + 15) & ~(size_t)15, cs = (ys / 2 + 15) & ~(size_t)15;
        return ys * (size_t)height + cs * (size_t)((height + 1) / 2) * 2;
    }
    return (size_t)width * (size_t)height + (size_t)((width + 1) / 2) * (size_t)((height + 1) / 2) * 2;
}

i32 mg_jcamera_copy(mg_jcamera *c, u8 *dst, size_t size, int format)
{
    const picture *p;
    size_t need;
    i32 w, h, cw, ch, y, x;
    if (!c || !c->held.data || !dst) return -1;
    p = &c->held;
    w = p->width;
    h = p->height;
    need = mg_jcamera_frame_bytes(w, h, format);
    if (size < need) return -1;
    if (format != FORMAT_YV12) {
        memcpy(dst, p->data, need);
        return (i32)need;
    }
    {
        /* YV12: the luma in rows of the aligned stride, then V's plane, then U's. */
        size_t ys = ((size_t)w + 15) & ~(size_t)15, cs = (ys / 2 + 15) & ~(size_t)15;
        const u8 *vu = p->data + (size_t)w * (size_t)h;
        u8 *vp, *up;
        cw = (w + 1) / 2;
        ch = (h + 1) / 2;
        memset(dst, 0, need);
        for (y = 0; y < h; y++) memcpy(dst + (size_t)y * ys, p->data + (size_t)y * (size_t)w, (size_t)w);
        vp = dst + ys * (size_t)h;
        up = vp + cs * (size_t)ch;
        for (y = 0; y < ch; y++)
            for (x = 0; x < cw; x++) {
                vp[(size_t)y * cs + (size_t)x] = vu[((size_t)y * (size_t)cw + (size_t)x) * 2];
                up[(size_t)y * cs + (size_t)x] = vu[((size_t)y * (size_t)cw + (size_t)x) * 2 + 1];
            }
    }
    return (i32)need;
}

/*
 * BT.601 video range to colour, which is what a camera's NV12 is, from tables: the luma's part and each chroma's, scaled by
 * 256, and the clamp of their sum shifted back (the sums lie between -277 and 534; the table's index is the sum + 384).
 */
static struct {
    bool made;
    i32 lt[256], rt[256], gut[256], gvt[256], bt[256];
    u8 clamp[1024];
} g_yuv;

static void yuv_tables(void)
{
    int i;
    if (g_yuv.made) return;
    for (i = 0; i < 256; i++) {
        g_yuv.lt[i] = 298 * (i - 16) + 128;
        g_yuv.rt[i] = 409 * (i - 128);
        g_yuv.gut[i] = 100 * (i - 128);
        g_yuv.gvt[i] = 208 * (i - 128);
        g_yuv.bt[i] = 516 * (i - 128);
    }
    for (i = 0; i < 1024; i++) g_yuv.clamp[i] = (u8)(i < 384 ? 0 : i > 384 + 255 ? 255 : i - 384);
    g_yuv.made = true;
}

#define CLAMP(v) g_yuv.clamp[((v) >> 8) + 384]

/* One pixel in the bitmaps' order (B, G, R, A), from its luma and its chroma's parts. */
static inline u32 bgra_of(i32 l, i32 b, i32 g, i32 r)
{
    return (u32)CLAMP(l + b) | (u32)CLAMP(l - g) << 8 | (u32)CLAMP(l + r) << 16 | 0xff000000u;
}

#if MG_CAMERA_NEON
/* Eight pixels: B, G, R, A in two registers of four, from their luma's part (298 (Y - 16) + 128, two of four) and their
 * chroma's (516 U, 100 U + 208 V, 409 V, each two of four), each channel the clamp of the sum shifted back by 8 -- the
 * tables' sums exactly. */
typedef struct {
    uint32x4_t lo, hi;
} px8;

static px8 neon_px8(int32x4_t l0, int32x4_t l1, const int32x4_t *b, const int32x4_t *g, const int32x4_t *r)
{
    const uint8x8_t bb = vqmovn_u16(vcombine_u16(vqshrun_n_s32(vaddq_s32(l0, b[0]), 8), vqshrun_n_s32(vaddq_s32(l1, b[1]), 8)));
    const uint8x8_t gg = vqmovn_u16(vcombine_u16(vqshrun_n_s32(vsubq_s32(l0, g[0]), 8), vqshrun_n_s32(vsubq_s32(l1, g[1]), 8)));
    const uint8x8_t rr = vqmovn_u16(vcombine_u16(vqshrun_n_s32(vaddq_s32(l0, r[0]), 8), vqshrun_n_s32(vaddq_s32(l1, r[1]), 8)));
    const uint8x8x2_t bg = vzip_u8(bb, gg), ra = vzip_u8(rr, vdup_n_u8(255));
    const uint16x4x2_t p03 = vzip_u16(vreinterpret_u16_u8(bg.val[0]), vreinterpret_u16_u8(ra.val[0]));
    const uint16x4x2_t p47 = vzip_u16(vreinterpret_u16_u8(bg.val[1]), vreinterpret_u16_u8(ra.val[1]));
    px8 p;
    p.lo = vreinterpretq_u32_u16(vcombine_u16(p03.val[0], p03.val[1]));
    p.hi = vreinterpretq_u32_u16(vcombine_u16(p47.val[0], p47.val[1]));
    return p;
}

/* Eight pixels in the other order. */
static px8 neon_reverse(px8 p)
{
    px8 q;
    const uint32x4_t lo = vrev64q_u32(p.hi), hi = vrev64q_u32(p.lo);
    q.lo = vcombine_u32(vget_high_u32(lo), vget_low_u32(lo));
    q.hi = vcombine_u32(vget_high_u32(hi), vget_low_u32(hi));
    return q;
}

/* Four rows of four pixels turned into four columns. */
static void neon_transpose4(uint32x4_t *a, uint32x4_t *b, uint32x4_t *c, uint32x4_t *d)
{
    const uint32x4x2_t ab = vtrnq_u32(*a, *b), cd = vtrnq_u32(*c, *d);
    *a = vcombine_u32(vget_low_u32(ab.val[0]), vget_low_u32(cd.val[0]));
    *b = vcombine_u32(vget_low_u32(ab.val[1]), vget_low_u32(cd.val[1]));
    *c = vcombine_u32(vget_high_u32(ab.val[0]), vget_high_u32(cd.val[0]));
    *d = vcombine_u32(vget_high_u32(ab.val[1]), vget_high_u32(cd.val[1]));
}

/*
 * The picture's block of 8 x 8 at (sx, sy) -- both multiples of 8, the picture's sizes too -- converted, and its rows or (turned
 * a quarter) its columns written to the result's block at (bx, by), each in order or reversed as the turn and the mirror say:
 * `cols` true when the result's rows are the picture's columns; `rev` when a row of the result runs against the picture;
 * `down` when the result's rows go against the picture's rows (or columns).
 */
static void neon_block(const u8 *luma, const u8 *vu, i32 w, i32 sx, i32 sy, u8 *bgra, i32 stride, i32 bx, i32 by, bool cols, bool rev, bool down)
{
    px8 p[8];
    int r, j;
    for (r = 0; r < 8; r += 2) {
        /* The pair of rows' chroma: four V, U pairs, each for two pixels side by side. */
        const uint8x8_t pairs = vld1_u8(vu + (size_t)((sy + r) >> 1) * (size_t)w + (size_t)sx);
        /* V0 U0 V1 U1 V2 U2 V3 U3 taken apart (V0..V3, U0..U3) and each doubled for the two pixels it is (V0 V0 V1 V1 ...). */
        const uint8x8x2_t apart = vuzp_u8(pairs, pairs);
        const uint8x8_t v8 = vzip_u8(apart.val[0], apart.val[0]).val[0], u8v = vzip_u8(apart.val[1], apart.val[1]).val[0];
        const int16x8_t e = vreinterpretq_s16_u16(vsubq_u16(vmovl_u8(v8), vdupq_n_u16(128)));
        const int16x8_t d = vreinterpretq_s16_u16(vsubq_u16(vmovl_u8(u8v), vdupq_n_u16(128)));
        int32x4_t bt[2], gt[2], rt[2];
        int k;
        bt[0] = vmull_n_s16(vget_low_s16(d), 516);
        bt[1] = vmull_n_s16(vget_high_s16(d), 516);
        gt[0] = vmlal_n_s16(vmull_n_s16(vget_low_s16(d), 100), vget_low_s16(e), 208);
        gt[1] = vmlal_n_s16(vmull_n_s16(vget_high_s16(d), 100), vget_high_s16(e), 208);
        rt[0] = vmull_n_s16(vget_low_s16(e), 409);
        rt[1] = vmull_n_s16(vget_high_s16(e), 409);
        for (k = 0; k < 2; k++) {
            const int16x8_t y = vreinterpretq_s16_u16(vsubq_u16(vmovl_u8(vld1_u8(luma + (size_t)(sy + r + k) * (size_t)w + (size_t)sx)), vdupq_n_u16(16)));
            const int32x4_t l0 = vmlal_n_s16(vdupq_n_s32(128), vget_low_s16(y), 298), l1 = vmlal_n_s16(vdupq_n_s32(128), vget_high_s16(y), 298);
            p[r + k] = neon_px8(l0, l1, bt, gt, rt);
        }
    }
    if (cols) {
        /* Columns: the four blocks of 4 x 4 each turned, the two off the diagonal swapped. */
        uint32x4_t t;
        neon_transpose4(&p[0].lo, &p[1].lo, &p[2].lo, &p[3].lo);
        neon_transpose4(&p[0].hi, &p[1].hi, &p[2].hi, &p[3].hi);
        neon_transpose4(&p[4].lo, &p[5].lo, &p[6].lo, &p[7].lo);
        neon_transpose4(&p[4].hi, &p[5].hi, &p[6].hi, &p[7].hi);
        for (j = 0; j < 4; j++) {
            t = p[j].hi;
            p[j].hi = p[j + 4].lo;
            p[j + 4].lo = t;
        }
    }
    for (j = 0; j < 8; j++) {
        px8 q = p[down ? 7 - j : j];
        u32 *d = (u32 *)(bgra + (size_t)(by + j) * (size_t)stride) + bx;
        if (rev) q = neon_reverse(q);
        vst1q_u32(d, q.lo);
        vst1q_u32(d + 4, q.hi);
    }
}
#endif

/*
 * A picture in NV21 (its luma, packed, then its V, U pairs, packed), `w` x `h`, into memory of the core's bitmaps (B, G, R,
 * A, top row first): mirrored left to right first when asked (a front camera, as Android shows its preview), then turned
 * `rotation` degrees clockwise, so that the result is `width` x `height` = the picture's height x width for 90 and 270. A
 * pixel (dx, dy) of the result is the picture's (fx, fy), each a sum of dx and dy with a constant.
 *
 * Where NEON is (the phone's ARM) and the picture's sizes are multiples of 8, it is drawn in blocks of 8 x 8, eight pixels
 * converted at a time, a block's rows turned into columns in registers for a quarter turn, the same sums as the tables'
 * to the bit. Elsewhere in squares of 32 x 32 of the result, so that a turned picture's columns are read from rows that
 * stay in the processor's cache, and in blocks of 2 x 2, which share one V, U pair. A 1280 x 720 preview turned a quarter
 * took most of the camera thread's time a picture on the HP Elite x3 (a scanner's preview at 5 to 8 pictures a second,
 * 0.1.0.886), read a byte at a time down columns of the picture, the chroma worked out again for every pixel; in squares and
 * blocks of 2 x 2, 31 to 35 ms (889). A picture or a result of an odd width or height is drawn a pixel at a time.
 */
bool mg_jcamera_render_nv21(const u8 *nv21, i32 w, i32 h, void *bgra, i32 width, i32 height, i32 stride, int rotation, bool mirror)
{
    i32 cw, fx0, fy0, fxx, fyx, fxy, fyy, tx, ty;
    const u8 *luma, *vu;
    if (!nv21 || !bgra || w <= 0 || h <= 0) return false;
    rotation = ((rotation % 360) + 360) % 360 / 90 * 90;
    if ((rotation % 180 ? h : w) != width || (rotation % 180 ? w : h) != height) return false;
    yuv_tables();
    cw = (w + 1) / 2;
    luma = nv21;
    vu = nv21 + (size_t)w * (size_t)h;
    /* (fx, fy) = (fx0 + fxx dx + fxy dy, fy0 + fyx dx + fyy dy) */
    switch (rotation) {
    case 90: fx0 = 0, fxx = 0, fxy = 1, fy0 = h - 1, fyx = -1, fyy = 0; break;
    case 180: fx0 = w - 1, fxx = -1, fxy = 0, fy0 = h - 1, fyx = 0, fyy = -1; break;
    case 270: fx0 = w - 1, fxx = 0, fxy = -1, fy0 = 0, fyx = 1, fyy = 0; break;
    default: fx0 = 0, fxx = 1, fxy = 0, fy0 = 0, fyx = 0, fyy = 1; break;
    }
    if (mirror) fx0 = w - 1 - fx0, fxx = -fxx, fxy = -fxy;
#if MG_CAMERA_NEON
    if (!(w & 7) && !(h & 7)) {
        /*
         * Blocks of 8 x 8, eight pixels at a time with NEON: a block of the result is a block of the picture at multiples of 8,
         * its rows the picture's rows or (turned a quarter) its columns, each in order or reversed.
         */
        const bool cols = fxy != 0;
        const bool rev = cols ? fyx < 0 : fxx < 0, down = cols ? fxy < 0 : fyy < 0;
        for (ty = 0; ty < height; ty += 8)
            for (tx = 0; tx < width; tx += 8) {
                const i32 fx = fx0 + fxx * tx + fxy * ty, fy = fy0 + fyx * tx + fyy * ty;
                const i32 sx = fx + (fxx < 0 ? -7 : 0) + (fxy < 0 ? -7 : 0), sy = fy + (fyx < 0 ? -7 : 0) + (fyy < 0 ? -7 : 0);
                neon_block(luma, vu, w, sx, sy, (u8 *)bgra, stride, tx, ty, cols, rev, down);
            }
        return true;
    }
#endif
    if ((w | h) & 1) {
        i32 dx, dy;
        for (dy = 0; dy < height; dy++) {
            i32 fx = fx0 + fxy * dy, fy = fy0 + fyy * dy;
            u32 *d = (u32 *)((u8 *)bgra + (size_t)dy * (size_t)stride);
            for (dx = 0; dx < width; dx++, fx += fxx, fy += fyx) {
                const u8 *pair = vu + ((size_t)(fy >> 1) * (size_t)cw + (size_t)(fx >> 1)) * 2;
                d[dx] = bgra_of(g_yuv.lt[luma[(size_t)fy * (size_t)w + (size_t)fx]], g_yuv.bt[pair[1]], g_yuv.gut[pair[1]] + g_yuv.gvt[pair[0]],
                                g_yuv.rt[pair[0]]);
            }
        }
        return true;
    }
    {
        /*
         * Even sizes: a block of the result at even (dx, dy) is a block of the picture at even (fx, fy) -- w - 1 and h - 1, where
         * a turn or the mirror starts, are odd -- so its four pixels have one V, U pair. Along the result's row, the picture's
         * luma steps by `sx`, down its column by `sy`.
         */
        const ptrdiff_t sx = (ptrdiff_t)fyx * w + fxx, sy = (ptrdiff_t)fyy * w + fxy;
        for (ty = 0; ty < height; ty += 32)
            for (tx = 0; tx < width; tx += 32) {
                const i32 ex = tx + 32 < width ? tx + 32 : width, ey = ty + 32 < height ? ty + 32 : height;
                i32 dx, dy;
                for (dy = ty; dy < ey; dy += 2) {
                    i32 fx = fx0 + fxx * tx + fxy * dy, fy = fy0 + fyx * tx + fyy * dy;
                    u32 *d0 = (u32 *)((u8 *)bgra + (size_t)dy * (size_t)stride), *d1 = (u32 *)((u8 *)d0 + stride);
                    for (dx = tx; dx < ex; dx += 2, fx += 2 * fxx, fy += 2 * fyx) {
                        const u8 *pair = vu + ((size_t)(fy >> 1) * (size_t)cw + (size_t)(fx >> 1)) * 2, *l = luma + (size_t)fy * (size_t)w + (size_t)fx;
                        const i32 b = g_yuv.bt[pair[1]], g = g_yuv.gut[pair[1]] + g_yuv.gvt[pair[0]], r = g_yuv.rt[pair[0]];
                        d0[dx] = bgra_of(g_yuv.lt[l[0]], b, g, r);
                        d0[dx + 1] = bgra_of(g_yuv.lt[l[sx]], b, g, r);
                        d1[dx] = bgra_of(g_yuv.lt[l[sy]], b, g, r);
                        d1[dx + 1] = bgra_of(g_yuv.lt[l[sx + sy]], b, g, r);
                    }
                }
            }
    }
    return true;
}

bool mg_jcamera_render(mg_jcamera *c, void *bgra, i32 width, i32 height, i32 stride, int rotation, bool mirror)
{
    if (!c || !c->held.data) return false;
    return mg_jcamera_render_nv21(c->held.data, c->held.width, c->held.height, bgra, width, height, stride, rotation, mirror);
}

/*
 * The picture held, copied for a view (the preview's own thread draws it from there while the camera's thread goes on to the
 * next picture): false where there is none. Drawn with mg_jcamera_render_view; neither while the other runs.
 */
bool mg_jcamera_hold_view(mg_jcamera *c)
{
    size_t need;
    if (!c || !c->held.data) return false;
    need = mg_jcamera_frame_bytes(c->held.width, c->held.height, FORMAT_NV21);
    mg_lock_acquire(&c->view_lock);
    if (c->view.cap < need) {
        free(c->view.data);
        c->view.data = (u8 *)mg_try_alloc(need);
        c->view.cap = c->view.data ? need : 0;
        if (!c->view.data) {
            mg_lock_release(&c->view_lock);
            return false;
        }
    }
    memcpy(c->view.data, c->held.data, need);
    c->view.width = c->held.width;
    c->view.height = c->held.height;
    c->view.time_us = c->held.time_us;
    mg_lock_release(&c->view_lock);
    return true;
}

bool mg_jcamera_render_view(mg_jcamera *c, void *bgra, i32 width, i32 height, i32 stride, int rotation, bool mirror)
{
    bool ok;
    if (!c) return false;
    mg_lock_acquire(&c->view_lock);
    ok = c->view.data && mg_jcamera_render_nv21(c->view.data, c->view.width, c->view.height, bgra, width, height, stride, rotation, mirror);
    mg_lock_release(&c->view_lock);
    return ok;
}

/* The picture held for a view: width << 16 | height, 0 where none was. */
i32 mg_jcamera_view_size(mg_jcamera *c)
{
    i32 size;
    if (!c) return 0;
    mg_lock_acquire(&c->view_lock);
    size = c->view.data ? c->view.width << 16 | (c->view.height & 0xffff) : 0;
    mg_lock_release(&c->view_lock);
    return size;
}

bool mg_jcamera_focus(mg_jcamera *c, int mode)
{
    bool ok = false;
    if (!c || !c->cam || !g_host.focus) return false;
    mg_lock_acquire(&c->host_lock);
    if (c->streaming) {
        if (mode == MEGLER_CAMERA_FOCUS_NONE) {
            mg_lock_acquire(&c->lock);
            c->focus_news = 0;
            mg_lock_release(&c->lock);
        }
        ok = g_host.focus(g_host.user, c->cam, mode, on_focus, c);
        /* (What a focus asked before this one said, if it came after the cancel, is not this one's answer.) */
        if (mode == MEGLER_CAMERA_FOCUS_NONE) {
            mg_lock_acquire(&c->lock);
            c->focus_news = 0;
            mg_lock_release(&c->lock);
        }
    }
    mg_lock_release(&c->host_lock);
    return ok;
}

void mg_jcamera_torch(mg_jcamera *c, bool on)
{
    if (!c || !c->cam || !g_host.torch || !c->caps.torch) return;
    mg_lock_acquire(&c->host_lock);
    if (c->streaming) g_host.torch(g_host.user, c->cam, on);
    mg_lock_release(&c->host_lock);
    mg_info("camera: camera %d's torch %s", c->index, on ? "on" : "off");
}

/* Stopped and closed with the shell. The memory stays when `keep`: a thread of the app's may still hold the handle. */
static void close_camera(mg_jcamera *c, bool keep)
{
    void *cam;
    mg_jcamera_stop(c);
    mg_lock_acquire(&c->host_lock);
    cam = c->cam;
    c->cam = NULL;
    if (cam) g_host.close(g_host.user, cam);
    mg_lock_release(&c->host_lock);
    if (!cam) return;
    remember(c, false);
    mg_lock_acquire(&c->lock);
    mg_cond_broadcast(&c->news);
    mg_lock_release(&c->lock);
    mg_info("camera: camera %d closed", c->index);
    if (keep) return;
    free(c->spare.data);
    free(c->ready.data);
    free(c->held.data);
    free(c->view.data);
    free(c);
}

void mg_jcamera_close(mg_jcamera *c)
{
    if (c) close_camera(c, false);
}

void mg_java_camera_close_all(void)
{
    int i;
    for (i = 0; i < MAX_OPEN; i++) {
        mg_jcamera *c;
        mg_lock_acquire(&g_open_lock);
        c = g_open[i];
        mg_lock_release(&g_open_lock);
        if (c) {
            mg_info("camera: the app ended with camera %d open: it is closed", c->index);
            close_camera(c, true);
        }
    }
}

/* ------------------------------------------------------------ natives */

#define CAMERA ((mg_jcamera *)(mg_addr)c->args[0].j)

N(Camera_count) { c->ret.i = mg_jcamera_count(); }

/* info(int index, int[] out) -> false for no such camera; out = { facing, orientation, focus, light } */
N(Camera_info)
{
    megler_camera_info info;
    mg_jobj *a = c->args[1].l;
    c->ret.i = 0;
    if (!mg_jcamera_info(c->args[0].i, &info)) return;
    if (a && a->u.arr.len >= 4) {
        i32 *v = (i32 *)a->u.arr.data;
        v[0] = info.facing;
        v[1] = info.orientation;
        v[2] = info.focus;
        v[3] = info.light;
    }
    c->ret.i = 1;
}

N(Camera_features) { c->ret.i = mg_jcamera_features(); }

/* open(int index) -> a handle, 0 when the camera could not be opened (the log says why) */
N(Camera_open) { c->ret.j = (i64)(mg_addr)mg_jcamera_open(c->args[0].i, NULL); }

/* caps(long h) -> { focus, macro, torch, n, then width, height, min fps, max fps for each of the n sizes } */
N(Camera_caps)
{
    const megler_camera_caps *k = mg_jcamera_caps(CAMERA);
    mg_jobj *a;
    i32 *v;
    int i;
    c->ret.l = NULL;
    if (!k) return;
    a = mg_dvm_new_array("[I", 4 + 4 * k->size_count);
    if (!a) return;
    v = (i32 *)a->u.arr.data;
    v[0] = k->focus;
    v[1] = k->macro;
    v[2] = k->torch;
    v[3] = k->size_count;
    for (i = 0; i < k->size_count; i++) {
        v[4 + 4 * i] = k->sizes[i].width;
        v[5 + 4 * i] = k->sizes[i].height;
        v[6 + 4 * i] = k->sizes[i].min_fps;
        v[7 + 4 * i] = k->sizes[i].max_fps;
    }
    c->ret.l = a;
}

N(Camera_start) { c->ret.i = mg_jcamera_start(CAMERA, c->args[1].i, c->args[2].i, c->args[3].i) ? 1 : 0; }
N(Camera_stop) { mg_jcamera_stop(CAMERA); }
N(Camera_waitNews) { c->ret.i = mg_jcamera_wait(CAMERA, c->args[1].i); }
N(Camera_frameSize) { c->ret.i = mg_jcamera_size(CAMERA); }
N(Camera_frameBytes) { c->ret.i = (i32)mg_jcamera_frame_bytes(c->args[0].i, c->args[1].i, c->args[2].i); }

/* copyFrame(long h, byte[] dst, int format) -> bytes written, -1 when dst is too small or there is no picture */
N(Camera_copyFrame)
{
    mg_jobj *a = c->args[1].l;
    c->ret.i = a ? mg_jcamera_copy(CAMERA, (u8 *)a->u.arr.data, (size_t)a->u.arr.len, c->args[2].i) : -1;
}

/* The core's bitmap of an android.graphics.Bitmap: its field mNative. */
static i64 bitmap_of(mg_jobj *bitmap)
{
    mg_jvalue v;
    v.j = 0;
    if (!bitmap || !mg_dvm_get_field(bitmap, "mNative", &v)) mg_dvm_clear_pending();
    return v.j;
}

/* render(long h, Bitmap dst, int rotation, boolean mirror): the picture into a Bitmap of its turned size */
N(Camera_render)
{
    mg_java_gfx_bitmap b;
    i64 bm = bitmap_of(c->args[1].l);
    c->ret.i = 0;
    if (!bm || !mg_java_gfx_bitmap_info(bm, &b)) return;
    if (!mg_jcamera_render(CAMERA, b.pixels, b.width, b.height, b.stride, c->args[2].i, c->args[3].i != 0)) return;
    mg_java_gfx_bitmap_changed(bm);
    c->ret.i = 1;
}

/*
 * copyFrameTo(long h, ByteBuffer dst, int format) -> bytes written at the buffer's start, -1 when it is too small, is not a
 * direct buffer or there is no picture. An ImageReader's images are direct buffers, as Android's are: native code reads
 * their planes by GetDirectBufferAddress (SberBank Online's QR scanner, SaluteVision's initSaluteVisionImageWithYuvPlanes).
 */
N(Camera_copyFrameTo)
{
    mg_jobj *b = c->args[1].l;
    mg_jvalue address, capacity;
    c->ret.i = -1;
    address.j = 0;
    capacity.i = 0;
    if (!b || !mg_dvm_get_field(b, "address", &address) || !mg_dvm_get_field(b, "capacity", &capacity)) {
        mg_dvm_clear_pending();
        return;
    }
    if (!address.j || capacity.i <= 0) return;
    c->ret.i = mg_jcamera_copy(CAMERA, (u8 *)(mg_addr)address.j, (size_t)capacity.i, c->args[2].i);
}

/* counts(long h, long[] out): { the pictures kept since it was started, those dropped for coming sooner than its rate } */
N(Camera_counts)
{
    mg_jobj *a = c->args[1].l;
    i64 kept, dropped;
    mg_jcamera_counts(CAMERA, &kept, &dropped);
    if (a && a->u.arr.len >= 2) {
        i64 *v = (i64 *)a->u.arr.data;
        v[0] = kept;
        v[1] = dropped;
    }
}

N(Camera_holdView) { c->ret.i = mg_jcamera_hold_view(CAMERA) ? 1 : 0; }
N(Camera_viewSize) { c->ret.i = mg_jcamera_view_size(CAMERA); }

/* renderView(long h, Bitmap dst, int rotation, boolean mirror): the picture held for a view, as render draws the one held */
N(Camera_renderView)
{
    mg_java_gfx_bitmap b;
    i64 bm = bitmap_of(c->args[1].l);
    c->ret.i = 0;
    if (!bm || !mg_java_gfx_bitmap_info(bm, &b)) return;
    if (!mg_jcamera_render_view(CAMERA, b.pixels, b.width, b.height, b.stride, c->args[2].i, c->args[3].i != 0)) return;
    mg_java_gfx_bitmap_changed(bm);
    c->ret.i = 1;
}

N(Camera_focus) { c->ret.i = mg_jcamera_focus(CAMERA, c->args[1].i) ? 1 : 0; }
N(Camera_torch) { mg_jcamera_torch(CAMERA, c->args[1].i != 0); }
N(Camera_close) { mg_jcamera_close(CAMERA); }

static const mg_jhle k_camera[] = {
    { "megler/CameraNative", "count", NULL, Camera_count },
    { "megler/CameraNative", "info", NULL, Camera_info },
    { "megler/CameraNative", "features", NULL, Camera_features },
    { "megler/CameraNative", "open", NULL, Camera_open },
    { "megler/CameraNative", "caps", NULL, Camera_caps },
    { "megler/CameraNative", "start", NULL, Camera_start },
    { "megler/CameraNative", "stop", NULL, Camera_stop },
    { "megler/CameraNative", "waitNews", NULL, Camera_waitNews },
    { "megler/CameraNative", "frameSize", NULL, Camera_frameSize },
    { "megler/CameraNative", "frameBytes", NULL, Camera_frameBytes },
    { "megler/CameraNative", "copyFrame", NULL, Camera_copyFrame },
    { "megler/CameraNative", "render", NULL, Camera_render },
    { "megler/CameraNative", "copyFrameTo", NULL, Camera_copyFrameTo },
    { "megler/CameraNative", "counts", NULL, Camera_counts },
    { "megler/CameraNative", "holdView", NULL, Camera_holdView },
    { "megler/CameraNative", "viewSize", NULL, Camera_viewSize },
    { "megler/CameraNative", "renderView", NULL, Camera_renderView },
    { "megler/CameraNative", "focus", NULL, Camera_focus },
    { "megler/CameraNative", "torch", NULL, Camera_torch },
    { "megler/CameraNative", "close", NULL, Camera_close },
    { NULL, NULL, NULL, NULL },
};

const mg_jhle *mg_java_camera_natives(void) { return k_camera; }
