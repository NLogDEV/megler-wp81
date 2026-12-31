/*
 * The NDK's functions that are about the framework's Java objects, for the
 * native libraries of a Java app. The rest of the NDK is in ndk/ and needs no
 * Java; these need the Java driver's framework under them, and answer "bad
 * parameter" for anything that is not one of its objects.
 *
 * libjnigraphics: AndroidBitmap_getInfo, AndroidBitmap_lockPixels,
 * AndroidBitmap_unlockPixels on an android.graphics.Bitmap. The Bitmap's
 * pixels are the core's own memory (mg_java_gfx.c), kept as B, G, R, A,
 * premultiplied; native code is promised ANDROID_BITMAP_FORMAT_RGBA_8888, so
 * a lock turns the memory to that order where it lies and the unlock turns
 * it back and takes the bitmap as changed (mg_java_gfx_lock_rgba). Every
 * Bitmap is 32 bits a pixel here whatever its Config says, and that is the
 * format reported: code that asks for the format first, as the NDK's
 * documentation has it do, is told the truth.
 *
 * libandroid: ANativeWindow_fromSurface on the framework's Surface of a
 * SurfaceView (its meglerView) or of a SurfaceTexture (its meglerTexture): a
 * window of the view's surface or of the texture, below. A Surface a driver
 * made carries its window as it always did. And AAssetManager_fromJava on
 * the framework's AssetManager: the app's own is the app's asset manager,
 * another package's a manager of that package's APKs (at the end).
 */
#include <stdio.h>
#include <string.h>

#include "../artvm/mg_artvm.h"
#include "../mg_core.h"
#include "../bionic/mg_bionic.h"
#include "../dvm/mg_dvm_internal.h"
#include "../ld/mg_ld.h"
#include "../ndk/mg_egl.h"
#include "../ndk/mg_ndk.h"
#include "../zip/mg_zip.h"
#include "mg_driver.h"
#include "mg_java.h"
#include "mg_java_gfx.h"
#include "mg_java_gl.h"

enum { G_BITMAP_OK = 0, G_BITMAP_BAD_PARAMETER = -1, G_BITMAP_JNI_EXCEPTION = -2 };
enum { G_BITMAP_FORMAT_RGBA_8888 = 1 };

/* AndroidBitmapInfo. */
typedef struct g_bitmap_info {
    u32 width, height, stride;
    i32 format;
    u32 flags;                         /* 0: premultiplied alpha, no hardware buffer */
} g_bitmap_info;

/* The core's bitmap of an android.graphics.Bitmap: its field mNative; 0 for anything else, and for a recycled one. */
static i64 bitmap_of(mg_jobj *bitmap)
{
    mg_jvalue v;
    v.j = 0;
    if (!MG_RUNTIME_OBJ(bitmap) || !mg_dvm_instance_of(bitmap, "android/graphics/Bitmap")) return 0;
    if (!mg_dvm_get_field(bitmap, "mNative", &v)) mg_dvm_clear_pending();
    return v.j;
}

static int g_bitmap_get_info(void *env, mg_jobj *bitmap, g_bitmap_info *info)
{
    mg_java_gfx_bitmap b;
    i64 bm = bitmap_of(bitmap);
    (void)env;
    if (!bm || !mg_java_gfx_bitmap_info(bm, &b)) return G_BITMAP_BAD_PARAMETER;
    if (info) {
        info->width = (u32)b.width;
        info->height = (u32)b.height;
        info->stride = (u32)b.stride;
        info->format = G_BITMAP_FORMAT_RGBA_8888;
        info->flags = 0;
    }
    return G_BITMAP_OK;
}

static int g_bitmap_lock(void *env, mg_jobj *bitmap, void **address)
{
    mg_java_gfx_bitmap b;
    i64 bm = bitmap_of(bitmap);
    (void)env;
    if (address) *address = NULL;
    if (!bm) return G_BITMAP_BAD_PARAMETER;
    if (!mg_java_gfx_lock_rgba(bm, &b)) return G_BITMAP_JNI_EXCEPTION;
    if (address) *address = b.pixels;
    return G_BITMAP_OK;
}

static int g_bitmap_unlock(void *env, mg_jobj *bitmap)
{
    i64 bm = bitmap_of(bitmap);
    (void)env;
    if (!bm) return G_BITMAP_BAD_PARAMETER;
    mg_java_gfx_unlock_rgba(bm);
    return G_BITMAP_OK;
}

/* ------------------------------------------- the window of a SurfaceView's surface
 *
 * What ANativeWindow_fromSurface gives for a SurfaceView's Surface: a window of the view's surface as it is now, as on
 * Android, where the window is the Surface's native object while the surface lasts. The same window for every call while the
 * surface is there (each call a reference of the caller's); its size the surface's, following surfaceChanged (the view's
 * mSurfaceW and mSurfaceH, set before the callbacks), unless ANativeWindow_setBuffersGeometry asked for another; its format the
 * holder's (OPAQUE, the overlay's default, is RGBX_8888). When the surface is destroyed -- told by EGLNative.forget after the
 * surfaceDestroyed callbacks -- the window is no longer valid, for good: what it is asked answers NO_INIT, a swap of an EGL
 * surface on it fails with EGL_BAD_NATIVE_WINDOW, a lock is refused; it is freed when native code lets go of its last reference.
 * A surface that comes back is a new window.
 *
 * Drawn on with EGL (ndk/mg_egl.c's eglCreateWindowSurface), the window's EGL surface is mg_java_gl.c's: a pbuffer under the
 * view's hole, composed into the window as the frames of an EGL surface made from Java on the view are. Drawn on in software
 * (ANativeWindow_lock, unlockAndPost), the buffer is memory of the window's own, kept from one frame to the next as Android's
 * is in effect (it copies the last frame back); a post turns it into one of two Bitmaps in turn, B, G, R, A, opaque, and hands
 * that to the view as a whole frame (SurfaceView.meglerPostBitmap, which the camera's preview uses too), which the view draws in
 * its place scaled to it. Posts are paced at sixty a second, as a swap is.
 *
 * A SurfaceTexture's Surface (a TextureView's, or one an app made) has a window of the texture: its size the texture's default
 * buffer size, its format RGBA_8888 (or YV12 where native code asks for that: yv12_size), valid until the texture is released. Its frames go to the texture through the framework's
 * way in for a native producer's frame (SurfaceTexture.meglerPostRgba): an EGL surface on it is a pbuffer on no view whose frame
 * is read back at each swap, R, G, B, A, and handed over the right way up; a software buffer is handed over as R, G, B, A.
 */

#define MAX_WINDOWS 16
#define NW_GONE (-19)                  /* status_t NO_INIT */
#define NW_BAD_VALUE (-22)
#define NW_INVALID_OPERATION (-38)
enum { FORMAT_RGBA_8888 = 1, FORMAT_RGBX_8888 = 2, FORMAT_RGB_565 = 4, FORMAT_YV12 = 0x32315659 };

/*
 * HAL_PIXEL_FORMAT_YV12, which a software decoder may ask a window for (ANativeWindow_setBuffersGeometry) and write its
 * pictures into as they come out of it, as Android's gralloc lays them out: the luma, `stride` bytes a row (the width
 * rounded up to 16), then V and U at half the size both ways, their rows the half stride rounded up to 16. TikTok Lite's
 * own decoder's first videos asked for RGBA here, were given it, and its pictures never came: the window said RGBA_8888.
 */
static i32 yv12_chroma_stride(i32 stride) { return ((stride / 2) + 15) & ~15; }
static size_t yv12_size(i32 stride, i32 height) { return (size_t)stride * (size_t)height + 2 * (size_t)yv12_chroma_stride(stride) * (size_t)((height + 1) / 2); }

typedef struct view_window {
    mg_nwindow base;                   /* first: what native code holds */
    mg_jobj *view;                     /* the SurfaceView (a root of the collector's), or NULL for a SurfaceTexture's window */
    mg_jobj *texture;                  /* the SurfaceTexture (a root); NULL for a SurfaceView's; both NULL: a free slot */
    volatile i32 valid;                /* until the view's surface is destroyed (a texture's: released) */
    volatile i32 egl;                  /* EGL window surfaces on it now */
    volatile i32 locked;
    bool drawn_said;
    u8 *pixels;                        /* the software buffer, rows top first */
    size_t pixels_size;
    i32 bw, bh, bformat, bstride;      /* as it was last locked (bstride: YV12's luma rows) */
    mg_jobj *bitmaps[2];               /* roots: the posted buffer goes to the view in these, in turn */
    int next;
    u8 *rgba;                          /* a texture's buffer turned to R, G, B, A for it, when it is not that already */
    size_t rgba_size;
    u64 due;                           /* when the next post may return */
    u32 posts;                         /* frames posted since the last line about them (texture_said) */
    u32 posted;                        /* frames posted in all (said when native code lets go of the window: vw_gone) */
    u64 said_at;                       /* when that line was written, 0 before the first */
    bool failed_said;                  /* a post that threw has been said */
    mg_egl_compose_target gpu;         /* surface control's frames composed on the graphics processor (vw_compose): its pbuffer */
    mg_java_gl_share gpu_share;        /* and what was asked of that pbuffer for the shell */
} view_window;

/* An EGL window surface on such a window: mg_java_gl.c's, and the window it is on. */
typedef struct view_surface {
    view_window *w;
    void *gl;
} view_surface;

static view_window g_windows[MAX_WINDOWS];
static mg_lock g_windows_lock = MG_LOCK_INIT;
static bool g_windows_rooted;

/* The fields of the overlay's SurfaceView the windows read, by their slots (any thread may ask a window its size). */
static struct {
    volatile i32 state;                /* 0 not looked for, 1 found, 2 not there */
    u32 created, width, height, format;
} SV;

/* And the framework's SurfaceTexture's: its default buffer size and whether it is released. */
static struct {
    volatile i32 state;
    u32 width, height, released;
} ST;

/*
 * A field of a window's SurfaceView or SurfaceTexture: its slot under Megler's runtime (found once above), by its name
 * under ART (artvm/mg_artvm.c keeps its field ID). `slots` is the object's slots, NULL under ART.
 */
typedef struct owner_fields { mg_jobj *o; mg_jvalue *slots; } owner_fields;

static owner_fields fields_of(mg_jobj *o)
{
    owner_fields f;
    f.o = o;
    f.slots = mg_artvm_routed() ? NULL : mg_dvm_slots(o);
    return f;
}

static mg_jvalue field_at(owner_fields f, u32 slot, const char *name)
{
    mg_jvalue v;
    if (f.slots) return f.slots[slot];
    v.j = 0;
    if (!mg_dvm_get_field(f.o, name, &v)) mg_dvm_clear_pending();
    return v;
}

static bool surface_texture_fields(void)
{
    if (!ST.state && mg_artvm_routed()) mg_atomic_xchg(&ST.state, 1);
    if (!ST.state) {
        mg_dvm_class *c = mg_dvm_find_class("android/graphics/SurfaceTexture");
        mg_dvm_field *width = c ? mg_dvm_find_field(c, "mW", false) : NULL, *height = c ? mg_dvm_find_field(c, "mH", false) : NULL;
        mg_dvm_field *released = c ? mg_dvm_find_field(c, "mReleased", false) : NULL;
        bool ok = width && height && released;
        if (!c) mg_dvm_clear_pending();
        if (ok) {
            ST.width = width->slot;
            ST.height = height->slot;
            ST.released = released->slot;
        } else {
            mg_warn("java: the framework's SurfaceTexture has no mW, mH or mReleased: native code is given no window of one");
        }
        mg_atomic_xchg(&ST.state, ok ? 1 : 2);
    }
    return ST.state == 1;
}

/* What a window is of: its SurfaceView, or its SurfaceTexture. */
static mg_jobj *owner_of(const view_window *w) { return w->view ? w->view : w->texture; }

static bool surface_view_fields(void)
{
    if (!SV.state && mg_artvm_routed()) mg_atomic_xchg(&SV.state, 1);
    if (!SV.state) {
        mg_dvm_class *c = mg_dvm_find_class("android/view/SurfaceView");
        mg_dvm_field *created = c ? mg_dvm_find_field(c, "mCreated", false) : NULL, *width = c ? mg_dvm_find_field(c, "mSurfaceW", false) : NULL;
        mg_dvm_field *height = c ? mg_dvm_find_field(c, "mSurfaceH", false) : NULL, *format = c ? mg_dvm_find_field(c, "mFormat", false) : NULL;
        bool ok = created && width && height && format;
        if (!c) mg_dvm_clear_pending();
        if (ok) {
            SV.created = created->slot;
            SV.width = width->slot;
            SV.height = height->slot;
            SV.format = format->slot;
        } else {
            mg_warn("java: the framework's SurfaceView has no mCreated, mSurfaceW, mSurfaceH or mFormat: native code is given no window of one");
        }
        mg_atomic_xchg(&SV.state, ok ? 1 : 2);
    }
    return SV.state == 1;
}

static void vw_size(const mg_nwindow *b, int *width, int *height)
{
    const view_window *w = (const view_window *)b;
    owner_fields f = fields_of(owner_of(w));
    i32 sw = w->view ? field_at(f, SV.width, "mSurfaceW").i : field_at(f, ST.width, "mW").i;
    i32 sh = w->view ? field_at(f, SV.height, "mSurfaceH").i : field_at(f, ST.height, "mH").i;
    if (sw > 0 && sh > 0) {
        *width = sw;
        *height = sh;
    }
}

/* (A texture's window goes with the texture's release, which is for good.) */
static bool vw_valid(const mg_nwindow *b)
{
    const view_window *w = (const view_window *)b;
    return w->valid != 0 && (!w->texture || !field_at(fields_of(w->texture), ST.released, "mReleased").z);
}

/* A frame for a texture: w x h, R, G, B, A, rows bottom first when `flip` (as OpenGL reads them), handed to it. */
/* A frame posted to a texture: false when the texture's Java threw, which is said once for each `said` (nothing else would). */
static bool post_rgba(mg_jobj *texture, const void *rgba, int width, int height, bool flip, bool *said)
{
    mg_jvalue args[4];
    memset(args, 0, sizeof(args));
    args[0].j = (i64)(mg_addr)rgba;
    args[1].i = width;
    args[2].i = height;
    args[3].z = flip;
    if (mg_dvm_call_virtual(texture, "meglerPostRgba", "(JIIZ)V", args, NULL)) return true;
    if (said && !*said) {
        char why[300];
        *said = true;
        mg_warn("java: a frame of %dx%d for a SurfaceTexture was not taken: %s", width, height, mg_dvm_describe_pending(why, sizeof(why)));
    }
    mg_dvm_clear_pending();
    return false;
}

/*
 * The size an EGL surface on a view's window renders at. As Android has it, what ANativeWindow_setBuffersGeometry asked for
 * (mg_nwindow_buffer_size), the compositor scaling it to the view: eglQuerySurface says that size, and an app that sizes its
 * drawing by it fills its surface. On Mesa the view's own size (mg_nwindow_surface_size), LV's way: Asphalt 9 asks
 * 1198x674 for a 1280x720 view, Mesa's freedreno hung the GPU drawing into a shared texture of a size like that, and the
 * shell shows the part the app asked for (mg_java_gl_window_content), at the bottom left of the frame, scaled to the view.
 * The flag mesa-buffer-size keeps Android's way on Mesa too. True: the view's size.
 */
static bool egl_view_size(void)
{
    static int on = -1;
    if (on < 0) on = mg_egl_is_mesa() && !mg_flag("mesa-buffer-size") ? 1 : 0;
    return on == 1;
}

static void egl_size(mg_nwindow *b, int *width, int *height)
{
    if (egl_view_size()) mg_nwindow_surface_size(b, width, height);
    else mg_nwindow_buffer_size(b, width, height);
}

static void *vw_egl_create(mg_nwindow *b, void *const *configs, int count)
{
    view_window *w = (view_window *)b;
    view_surface *s;
    void *gl;
    int width, height;
    if (w->locked) {
        mg_note_once("java: an EGL surface was asked for on a window locked for drawing in software: refused, as on Android");
        return NULL;
    }
    /*
     * On Mesa an EGL surface on a view's window renders at the view's own size, not at what ANativeWindow_setBuffersGeometry
     * asked for (egl_size): Asphalt 9 asks 1198x674 for a 1280x720 view, and Mesa's freedreno hangs the GPU drawing into a
     * shared texture of a size like that (960x540 and 1088x612, where the view and the surface agree, run). Software buffers
     * (ANativeWindow_lock) still have the asked size.
     */
    egl_size(b, &width, &height);
    {
        int bw, bh;
        mg_nwindow_buffer_size(b, &bw, &bh);
        if (bw != width || bh != height)
            mg_info("java: an EGL surface on a %dx%d view's window: made %dx%d, the view's size, not the %dx%d the app asked for "
                    "(ANativeWindow_setBuffersGeometry)", width, height, width, height, bw, bh);
    }
    gl = mg_java_gl_window_surface(w->view, width, height, configs, count);
    if (!gl) return NULL;
    s = (view_surface *)mg_alloc(sizeof(*s));
    s->w = w;
    s->gl = gl;
    mg_atomic_add(&w->egl, 1);
    return s;
}

static void *vw_egl_handle(void *p, int *width, int *height) { return mg_java_gl_window_handle(((view_surface *)p)->gl, width, height); }

#if MG_MOBILE_GRAPHICS
static bool vw_egl_swap(void *p)
{
    view_surface *s = (view_surface *)p;
    int width, height;
    if (!vw_valid(&s->w->base)) {
        mg_note_once("java: native code swapped an EGL surface whose window has gone (its SurfaceView's surface destroyed, or its SurfaceTexture released): "
                     "EGL_BAD_NATIVE_WINDOW, as on Android");
        return false;
#else
static i32 vw_egl_swap(void *p)
{
    enum { EGL_BAD_NATIVE_WINDOW = 0x300B, EGL_BAD_SURFACE = 0x300D };
    view_surface *s = (view_surface *)p;
    int width, height;
    if (!vw_valid(&s->w->base)) {
        mg_note_once("java: native code swapped an EGL surface whose window has gone (its SurfaceView's surface destroyed, or its SurfaceTexture released): "
                     "EGL_BAD_NATIVE_WINDOW, as on Android");
        return EGL_BAD_NATIVE_WINDOW;
#endif
    }
    egl_size(&s->w->base, &width, &height);
    if (s->w->texture) {
        /*
         * A texture a TextureView shows has an id the shell keeps its frames under on the graphics processor
         * (SurfaceTexture.meglerGpuId; 0 for one an app samples with OpenGL itself): the frame goes there, nothing read back,
         * and the texture is told (meglerGpuFrame). Else, or where the shell refuses, the frame is read back for it as before.
         */
        mg_jvalue ret;
#if MG_MOBILE_GRAPHICS
        int id = 0, fw, fh;
        const void *rgba;
        memset(&ret, 0, sizeof(ret));
        if (mg_java_gfx_textures()) {
            if (mg_dvm_call_virtual(s->w->texture, "meglerGpuId", "()I", NULL, &ret)) id = ret.i;
            else mg_dvm_clear_pending();
        }
        if (mg_java_gl_window_swap_texture(s->gl, width, height, id)) {
            mg_jvalue args[3];
            int gw = 0, gh = 0;
            mg_java_gl_window_handle(s->gl, &gw, &gh);
            args[0].i = id;
            args[1].i = gw;
            args[2].i = gh;
            if (!mg_dvm_call_virtual(s->w->texture, "meglerGpuFrame", "(III)V", args, NULL)) mg_dvm_clear_pending();
            return true;
        }
        /* (The frame read back is kept apart from the surface, which the swap may have replaced by one of a new size.) */
        rgba = mg_java_gl_window_pixels(s->gl, &fw, &fh);
        if (rgba) post_rgba(s->w->texture, rgba, fw, fh, true, NULL);
        return true;
#else
        int id = 0;
        i32 error;
        mg_java_gl_window_frame frame;
        memset(&ret, 0, sizeof(ret));
        if (mg_java_gfx_textures()) {
            if (mg_dvm_call_virtual(s->w->texture, "meglerGpuId", "()I", NULL, &ret)) id = ret.i;
            else mg_dvm_clear_pending();
        }
        error = mg_java_gl_window_swap(s->gl, width, height, id, &frame);
        if (error) return error;
        if (frame.on_gpu) {
            mg_jvalue args[3];
            args[0].i = id;
            args[1].i = frame.width;
            args[2].i = frame.height;
            if (mg_dvm_call_virtual(s->w->texture, "meglerGpuFrame", "(III)V", args, NULL)) return 0;
            mg_dvm_clear_pending();
        } else if (frame.pixels && post_rgba(s->w->texture, frame.pixels, frame.width, frame.height, true, NULL)) {
            return 0;
        }
        return vw_valid(&s->w->base) ? EGL_BAD_SURFACE : EGL_BAD_NATIVE_WINDOW;
#endif
    }
    {
        /* The shell shows the part the app asked to draw in (ANativeWindow_setBuffersGeometry), scaled to the view. */
        int bw, bh;
        mg_nwindow_buffer_size(&s->w->base, &bw, &bh);
        mg_java_gl_window_content(s->gl, egl_view_size() ? bw : 0, egl_view_size() ? bh : 0);
    }
#if MG_MOBILE_GRAPHICS
    mg_java_gl_window_swap(s->gl, width, height);
    return true;
#else
    return mg_java_gl_window_swap(s->gl, width, height, 0, NULL);
#endif
}

static void vw_egl_destroy(void *p)
{
    view_surface *s = (view_surface *)p;
    mg_java_gl_window_destroy(s->gl);
    mg_atomic_add(&s->w->egl, -1);
    free(s);
}

/* ANativeWindow_Buffer, as the NDK lays it out. */
typedef struct anw_buffer {
    i32 width, height, stride, format;
    void *bits;
    u32 reserved[6];
} anw_buffer;

static int vw_lock(mg_nwindow *b, void *buffer, i32 *dirty)
{
    view_window *w = (view_window *)b;
    anw_buffer *out = (anw_buffer *)buffer;
    int width, height, format, bpp, stride;
    size_t need;
    bool kept;
    if (!out) return NW_BAD_VALUE;
    if (!vw_valid(b)) return NW_GONE;
    if (w->egl) {
        mg_note_once("java: ANativeWindow_lock on a window with an EGL surface on it: refused, as on Android");
        return NW_BAD_VALUE;
    }
    if (mg_atomic_xchg(&w->locked, 1)) return NW_INVALID_OPERATION;
    mg_nwindow_buffer_size(b, &width, &height);
    format = b->format == FORMAT_RGB_565 ? FORMAT_RGB_565 : b->format == FORMAT_RGBX_8888 ? FORMAT_RGBX_8888 : b->format == FORMAT_YV12 ? FORMAT_YV12
                                                                                                                                    : FORMAT_RGBA_8888;
    bpp = format == FORMAT_RGB_565 ? 2 : 4;
    stride = format == FORMAT_YV12 ? (width + 15) & ~15 : width;
    need = format == FORMAT_YV12 ? yv12_size(stride, height) : (size_t)width * (size_t)height * (size_t)bpp;
    kept = w->pixels && w->bw == width && w->bh == height && w->bformat == format;
    if (!kept) {
        if (w->pixels_size < need) {
            free(w->pixels);
            w->pixels = (u8 *)mg_try_alloc(need);
            w->pixels_size = w->pixels ? need : 0;
            /* A large AV1 frame can exhaust the phone's address space.
               Refuse the buffer and allow the producer to retry. */
            if (!w->pixels) {
                w->bw = w->bh = 0;
                mg_atomic_xchg(&w->locked, 0);
                mg_warn("java: a window's picture of %dx%d for native code: no room for its %u bytes; ANativeWindow_lock answers ENOMEM", width, height, (unsigned)need);
                return -12;
            }
        }
        /* (A new YV12 buffer is black: luma 16, chroma 128; any other is zeros.) */
        if (format == FORMAT_YV12) {
            memset(w->pixels, 16, (size_t)stride * (size_t)height);
            memset(w->pixels + (size_t)stride * (size_t)height, 128, need - (size_t)stride * (size_t)height);
        } else {
            memset(w->pixels, 0, need);
        }
        w->bw = width;
        w->bh = height;
        w->bformat = format;
        w->bstride = stride;
    }
    out->width = width;
    out->height = height;
    out->stride = stride;
    out->format = format;
    out->bits = w->pixels;
    memset(out->reserved, 0, sizeof(out->reserved));
    /* What is to be drawn again: what was asked, where the last frame is still in the buffer; all of it where it is new. */
    if (dirty && !kept) {
        dirty[0] = dirty[1] = 0;
        dirty[2] = width;
        dirty[3] = height;
    }
    if (!w->drawn_said) {
        w->drawn_said = true;
        mg_info("java: native code draws a window of %s in software (ANativeWindow_lock): %dx%d, format %d (0x%x asked for), rows of %d", mg_dvm_class_name(owner_of(w)),
                width, height, format, (unsigned)b->format, stride);
    }
    return 0;
}

/*
 * A YV12 buffer's pictures into colour, R, G, B, A (or B, G, R, A for a bitmap), opaque: BT.601 at video range, which is
 * what Android's graphics processors take a YV12 buffer for (its dataspace not said), the factors in 256ths from tables as
 * in drivers/mg_java_media.c, a block of 2 x 2 pixels sharing its chroma.
 */
static void yv12_to_rgba(const u8 *src, i32 width, i32 height, i32 stride, u8 *dst, i32 dst_stride, bool bgra)
{
    const i32 cstride = yv12_chroma_stride(stride);
    const u8 *py = src, *pv = src + (size_t)stride * (size_t)height, *pu = pv + (size_t)cstride * (size_t)((height + 1) / 2);
    i32 lt[256], rt[256], gut[256], gvt[256], bt[256], i, x, y;
    u8 clip[1024];
    const int r_at = bgra ? 2 : 0, b_at = bgra ? 0 : 2;
    for (i = 0; i < 256; i++) {
        lt[i] = 298 * (i - 16) + 128 + (384 << 8);
        rt[i] = 409 * (i - 128);
        gut[i] = 100 * (i - 128);
        gvt[i] = 208 * (i - 128);
        bt[i] = 516 * (i - 128);
    }
    for (i = 0; i < 1024; i++) clip[i] = (u8)(i < 384 ? 0 : i > 384 + 255 ? 255 : i - 384);
    for (y = 0; y < height; y++) {
        const u8 *yr = py + (size_t)y * (size_t)stride, *ur = pu + (size_t)(y / 2) * (size_t)cstride, *vr = pv + (size_t)(y / 2) * (size_t)cstride;
        u8 *d = dst + (size_t)y * (size_t)dst_stride;
        for (x = 0; x < width; x++, d += 4) {
            const i32 l = lt[yr[x]], u = ur[x / 2], v = vr[x / 2];
            d[r_at] = clip[(l + rt[v]) >> 8];
            d[1] = clip[(l - gut[u] - gvt[v]) >> 8];
            d[b_at] = clip[(l + bt[u]) >> 8];
            d[3] = 255;
        }
    }
}

/* A Bitmap of the framework's, ARGB_8888; NULL when none could be made. */
static mg_jobj *new_bitmap(int width, int height)
{
    mg_jvalue config, args[3], ret;
    config.j = 0;
    if (!mg_dvm_get_static("android/graphics/Bitmap$Config", "ARGB_8888", &config) || !config.l) {
        mg_dvm_clear_pending();
        return NULL;
    }
    memset(args, 0, sizeof(args));
    args[0].i = width;
    args[1].i = height;
    args[2].l = config.l;
    ret.j = 0;
    if (!mg_dvm_call_static("android/graphics/Bitmap", "createBitmap", "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;", args, &ret)) {
        mg_dvm_clear_pending();
        return NULL;
    }
    return ret.l;
}

/* The core's bitmap of a Bitmap of this width and height in the slot, the slot given a new one when it has none of that size. */
static i64 post_bitmap(mg_jobj **slot, int width, int height, mg_java_gfx_bitmap *out)
{
    int round;
    for (round = 0; round < 2; round++) {
        mg_jvalue v;
        v.j = 0;
        if (*slot && !mg_dvm_get_field(*slot, "mNative", &v)) mg_dvm_clear_pending();
        if (v.j && mg_java_gfx_bitmap_info(v.j, out) && out->width == width && out->height == height) return v.j;
        if (!round) *slot = new_bitmap(width, height);
    }
    return 0;
}

/* A texture's buffer, as R, G, B, A (opaque but for an RGBA_8888 one), handed to the texture. */
static void post_texture(view_window *w)
{
    size_t n = (size_t)w->bw * (size_t)w->bh, i;
    const u8 *rgba = w->pixels;
    const bool rgbx = w->bformat == FORMAT_RGBX_8888;
    /* (RGBX as it lies: the bitmap it goes into takes 255 for its alpha in the pass that takes the colours.) */
    if (w->bformat != FORMAT_RGBA_8888 && !rgbx) {
        if (w->rgba_size < n * 4) {
            free(w->rgba);
            w->rgba = (u8 *)mg_try_alloc(n * 4);
            w->rgba_size = w->rgba ? n * 4 : 0;
            if (!w->rgba) return;
        }
        if (w->bformat == FORMAT_YV12) {
            yv12_to_rgba(w->pixels, w->bw, w->bh, w->bstride, w->rgba, w->bw * 4, false);
            n = 0;
        }
        for (i = 0; i < n; i++) {
            u8 *d = w->rgba + i * 4;
            u32 v = ((const u16 *)(const void *)w->pixels)[i], r = (v >> 11) & 31, g = (v >> 5) & 63, bl = v & 31;
            d[0] = (u8)((r << 3) | (r >> 2));
            d[1] = (u8)((g << 2) | (g >> 4));
            d[2] = (u8)((bl << 3) | (bl >> 2));
            d[3] = 255;
        }
        rgba = w->rgba;
    }
    mg_java_gfx_raw_opaque(rgbx);
    if (post_rgba(w->texture, rgba, w->bw, w->bh, false, &w->failed_said)) {
        w->posts++;
        w->posted++;
    }
    mg_java_gfx_raw_opaque(false);
}

/*
 * Every 5 s while native code draws a texture's window in software, what became of it: the frames posted, their size and
 * the range of their alpha (a decoder's RGBA with alpha 0 is a picture an opaque TextureView still shows), and whether a
 * view shows the texture. TikTok Lite's first video after its start, which its own decoder draws so, stayed black.
 */
static void texture_said(view_window *w)
{
    const u64 now = mg_time_monotonic_ns();
    mg_jvalue view;
    int lo = 255, hi = 0;
    size_t i, n;
    if (w->said_at && now - w->said_at < 5000000000ull) return;
    w->said_at = now;
    n = (size_t)w->bw * (size_t)w->bh;
    if (w->bformat == FORMAT_RGBA_8888 && w->pixels)
        for (i = 0; i < n; i += 61) {
            const int a = w->pixels[i * 4 + 3];
            if (a < lo) lo = a;
            if (a > hi) hi = a;
        }
    view.j = 0;
    if (!mg_dvm_get_field(w->texture, "meglerView", &view)) mg_dvm_clear_pending();
    if (w->bformat == FORMAT_RGBA_8888)
        mg_info("java: a SurfaceTexture drawn in software: %u frames of %dx%d posted, their alpha %d to %d, shown by %s", (unsigned)w->posts, (int)w->bw,
                (int)w->bh, lo, hi, view.l ? mg_dvm_class_name(view.l) : "no view");
    else
        mg_info("java: a SurfaceTexture drawn in software: %u frames of %dx%d posted (format 0x%x), shown by %s", (unsigned)w->posts, (int)w->bw,
                (int)w->bh, (unsigned)w->bformat, view.l ? mg_dvm_class_name(view.l) : "no view");
    w->posts = 0;
}

/* The buffer, as a whole frame of the view's: into the next Bitmap, B, G, R, A and opaque, which the view is handed. */
static void post(view_window *w)
{
    mg_java_gfx_bitmap b;
    mg_jvalue args[1], ret;
    i64 bm = post_bitmap(&w->bitmaps[w->next], w->bw, w->bh, &b);
    i32 x, y;
    if (!bm) {
        mg_note_once("java: no Bitmap for a window's software buffer: its frames are not shown");
        return;
    }
    if (w->bformat == FORMAT_YV12) yv12_to_rgba(w->pixels, w->bw, w->bh, w->bstride, (u8 *)b.pixels, b.stride, true);
    for (y = 0; w->bformat != FORMAT_YV12 && y < w->bh; y++) {
        u8 *d = (u8 *)b.pixels + (size_t)y * (size_t)b.stride;
        if (w->bformat == FORMAT_RGB_565) {
            const u16 *s = (const u16 *)(const void *)(w->pixels + (size_t)y * (size_t)w->bw * 2);
            for (x = 0; x < w->bw; x++, d += 4) {
                u32 v = s[x], r = (v >> 11) & 31, g = (v >> 5) & 63, bl = v & 31;
                d[0] = (u8)((bl << 3) | (bl >> 2));
                d[1] = (u8)((g << 2) | (g >> 4));
                d[2] = (u8)((r << 3) | (r >> 2));
                d[3] = 255;
            }
        } else {
            mg_java_gfx_swap_opaque(d, w->pixels + (size_t)y * (size_t)w->bw * 4, (size_t)w->bw);
        }
    }
    mg_java_gfx_bitmap_changed(bm);
    memset(args, 0, sizeof(args));
    args[0].l = w->bitmaps[w->next];
    ret.j = 0;
    if (!mg_dvm_call_virtual(w->view, "meglerPostBitmap", "(Landroid/graphics/Bitmap;)Z", args, &ret)) mg_dvm_clear_pending();
    /* The view has this one as its front buffer now: the next post goes into the other. */
    else if (ret.z) w->next ^= 1;
}

static int vw_unlock(mg_nwindow *b)
{
    view_window *w = (view_window *)b;
    if (!w->locked) return NW_BAD_VALUE;
    if (vw_valid(b)) {
        u64 wait;
        if (w->texture) {
            post_texture(w);
            texture_said(w);
        } else {
            post(w);
            w->posted++;
        }
        /* No sooner than a sixtieth of a second after the post before was due, as a queued buffer is taken on Android. */
        wait = mg_java_gl_pace(&w->due, mg_time_monotonic_ns());
        if (wait) mg_sleep_ns(wait);
    }
    mg_atomic_xchg(&w->locked, 0);
    return vw_valid(b) ? 0 : NW_GONE;
}

/*
 * Surface control's layers of a SurfaceView's window (ndk/mg_ndk.c) composed on the graphics processor: drawn into a pbuffer
 * of the window's (ndk/mg_egl.c, mg_egl_ahb_compose), which goes to the shell as the picture of the view's id there
 * (SurfaceView.meglerGpuId, mg_java_gl_share_frame), and the view, told (meglerGpuFrame), draws that picture in its place, as
 * it draws MediaCodec's -- where a frame copied in memory went through the software buffer, a Bitmap and its upload (post).
 * Paced as a post is. False where the shell keeps no pictures so, the view has no id, or the layers cannot be drawn so: the
 * caller copies them in memory then.
 */
typedef struct vw_handed {
    view_window *w;
    int id, width, height;
    bool taken;
} vw_handed;

static bool vw_hand(void *display, void *pbuffer, bool fresh, void *user)
{
    vw_handed *h = (vw_handed *)user;
    if (fresh) memset(&h->w->gpu_share, 0, sizeof(h->w->gpu_share));
    h->taken = mg_java_gl_share_frame(display, pbuffer, &h->w->gpu_share, h->id, h->width, h->height);
    return h->taken;
}

static bool vw_compose(mg_nwindow *b, const mg_nwindow_layer *layers, int n, int width, int height)
{
    view_window *w = (view_window *)b;
    vw_handed h;
    mg_jvalue ret, args[4];
    bool ok;
    u64 wait;
    if (!w->view || w->texture || w->egl || !vw_valid(b) || !mg_java_gl_shares_frames()) return false;
    if (mg_atomic_xchg(&w->locked, 1)) return false;
    memset(&ret, 0, sizeof(ret));
    if (!mg_dvm_call_virtual(w->view, "meglerGpuId", "()I", NULL, &ret)) {
        mg_dvm_clear_pending();
        ret.i = 0;
    }
    memset(&h, 0, sizeof(h));
    h.w = w;
    h.id = ret.i;
    h.width = width;
    h.height = height;
    ok = h.id > 0 && mg_egl_ahb_compose(&w->gpu, width, height, layers, n, vw_hand, &h) && h.taken;
#if !MG_MOBILE_GRAPHICS
    if (w->gpu_share.mutex_failed) {
        mg_egl_ahb_compose_end(&w->gpu);
        memset(&w->gpu_share, 0, sizeof(w->gpu_share));
    }
#endif
    if (ok) {
        memset(args, 0, sizeof(args));
        args[0].i = width;
        args[1].i = height;
        args[2].i = 1;                 /* MediaCodec.VIDEO_SCALING_MODE_SCALE_TO_FIT: the whole of it into the view */
        args[3].z = 0;                 /* not under the views already: the view draws it */
        if (!mg_dvm_call_virtual(w->view, "meglerGpuFrame", "(IIIZ)V", args, NULL)) mg_dvm_clear_pending();
        wait = mg_java_gl_pace(&w->due, mg_time_monotonic_ns());
        if (wait) mg_sleep_ns(wait);
    }
    mg_atomic_xchg(&w->locked, 0);
    return ok;
}

static void vw_gone(mg_nwindow *b)
{
    view_window *w = (view_window *)b;
    /*
     * How many frames native code posted on it in all, for a window drawn in software: the line every 5 s (texture_said) says
     * nothing of a video shown for less, and Facebook's feed showed a single picture of each AV1 video (0.1.0.874) -- this says
     * whether more were ever posted. The first 32 windows.
     */
    if (w->drawn_said) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 32)
            mg_info("java: native code let go of its window of %s: %u frames posted on it in all, the last %dx%d", w->view ? "a SurfaceView's surface" : "a SurfaceTexture",
                    (unsigned)w->posted, (int)w->bw, (int)w->bh);
    }
    mg_egl_ahb_compose_end(&w->gpu);
    mg_lock_acquire(&g_windows_lock);
    free(w->pixels);
    free(w->rgba);
    /* (The slot is free with its view gone; the collector's roots in it now point at nothing.) */
    memset(w, 0, sizeof(*w));
    mg_lock_release(&g_windows_lock);
}

static const mg_nwindow_ops k_view_window = { vw_size, vw_valid, vw_lock, vw_unlock, vw_egl_create, vw_egl_handle, vw_egl_swap, vw_egl_destroy, vw_gone,
                                               vw_compose, egl_size };

/*
 * The window of a SurfaceView's surface now, or of a SurfaceTexture (one of the two is given), a reference of the caller's; NULL
 * while the view has no surface or the texture is released (Android's Surface is not valid then).
 */
static mg_nwindow *window_of(mg_jobj *view, mg_jobj *texture)
{
    view_window *w = NULL, *free_slot = NULL;
    mg_jobj *owner = view ? view : texture;
    owner_fields slots;
    i32 format;
    int i;
    if (view ? !surface_view_fields() : !surface_texture_fields()) return NULL;
    slots = fields_of(owner);
    if (view ? !field_at(slots, SV.created, "mCreated").z : field_at(slots, ST.released, "mReleased").z) {
        mg_info("java: ANativeWindow_fromSurface: %s %s: NULL", mg_dvm_class_name(owner), view ? "has no surface now" : "is released");
        return NULL;
    }
    mg_lock_acquire(&g_windows_lock);
    if (!g_windows_rooted) {
        for (i = 0; i < MAX_WINDOWS; i++) {
            mg_dvm_add_root(&g_windows[i].view);
            mg_dvm_add_root(&g_windows[i].texture);
            mg_dvm_add_root(&g_windows[i].bitmaps[0]);
            mg_dvm_add_root(&g_windows[i].bitmaps[1]);
        }
        g_windows_rooted = true;
    }
    for (i = 0; i < MAX_WINDOWS && !w; i++) {
        if (owner_of(&g_windows[i]) == owner && g_windows[i].valid) w = &g_windows[i];
        else if (!owner_of(&g_windows[i]) && !free_slot) free_slot = &g_windows[i];
    }
    if (w) {
        mg_nwindow_acquire(&w->base);
        mg_lock_release(&g_windows_lock);
        return &w->base;
    }
    if (!free_slot) {
        mg_lock_release(&g_windows_lock);
        mg_warn("java: ANativeWindow_fromSurface: native code holds %d windows already: NULL", MAX_WINDOWS);
        return NULL;
    }
    w = free_slot;
    memset(w, 0, sizeof(*w));
    w->base.refs = 1;
    w->base.ops = &k_view_window;
    if (view) {
        /* PixelFormat: OPAQUE (-1) is RGBX_8888 as Android's compositor makes it, TRANSLUCENT and TRANSPARENT RGBA_8888, the rest themselves. */
        format = field_at(slots, SV.format, "mFormat").i;
        w->base.format = format > 0 ? format : format == -1 ? FORMAT_RGBX_8888 : FORMAT_RGBA_8888;
        w->base.width = field_at(slots, SV.width, "mSurfaceW").i;
        w->base.height = field_at(slots, SV.height, "mSurfaceH").i;
    } else {
        w->base.format = FORMAT_RGBA_8888;
        i32 tw = field_at(slots, ST.width, "mW").i, th = field_at(slots, ST.height, "mH").i;
        w->base.width = tw > 0 ? tw : 1;
        w->base.height = th > 0 ? th : 1;
    }
    w->view = view;
    w->texture = texture;
    w->valid = 1;
    mg_lock_release(&g_windows_lock);
    mg_info("java: ANativeWindow_fromSurface: a window of %s%s, %dx%d, format %d", mg_dvm_class_name(owner), view ? "'s surface" : "", w->base.width,
            w->base.height, w->base.format);
    return &w->base;
}

void mg_java_ndk_view_gone(mg_jobj *view)
{
    int i, gone = 0;
    mg_lock_acquire(&g_windows_lock);
    for (i = 0; i < MAX_WINDOWS; i++) {
        if (g_windows[i].view != view || !g_windows[i].valid) continue;
        mg_atomic_xchg(&g_windows[i].valid, 0);
        gone++;
    }
    mg_lock_release(&g_windows_lock);
    if (gone) mg_info("java: the surface of %s has gone: native code's window of it is no longer valid", mg_dvm_class_name(view));
}

static mg_nwindow *g_window_from_surface(void *env, mg_jobj *surface)
{
    mg_jvalue v;
    (void)env;
    if (!surface) return NULL;
    if (!MG_RUNTIME_OBJ(surface)) {
        /* A Surface a driver made carries its window (drivers/mg_unity.c); the caller owns a reference, as on Android. */
        mg_nwindow *w = (mg_nwindow *)surface->native;
        if (w) mg_nwindow_acquire(w);
        return w;
    }
    v.j = 0;
    if (!mg_dvm_get_field(surface, "meglerView", &v)) mg_dvm_clear_pending();
    if (v.l) return window_of(v.l, NULL);
    v.j = 0;
    if (!mg_dvm_get_field(surface, "meglerTexture", &v)) mg_dvm_clear_pending();
    if (v.l) return window_of(NULL, v.l);
    /* What it is, said once for each kind: a SurfaceControl's under no SurfaceView now (one reparented under a view's later has
       the view's window from then on: android/view/SurfaceControl.java), an ImageReader's, or another. */
    v.j = 0;
    if (!mg_dvm_get_field(surface, "mMeglerControl", &v)) mg_dvm_clear_pending();
    if (v.l) {
        mg_note_once("java: ANativeWindow_fromSurface on a Surface of a SurfaceControl that is under no SurfaceView's now: no window of it here, NULL");
        return NULL;
    }
    v.j = 0;
    if (!mg_dvm_get_field(surface, "meglerImageReader", &v)) mg_dvm_clear_pending();
    if (v.l) {
        mg_note_once("java: ANativeWindow_fromSurface on an ImageReader's Surface: no window of it here, NULL");
        return NULL;
    }
    {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 4)
            mg_warn("java: ANativeWindow_fromSurface on a %s of neither a SurfaceView nor a SurfaceTexture: no window of it here, NULL", mg_dvm_class_name(surface));
    }
    return NULL;
}

struct mg_nwindow *mg_java_ndk_window_from_surface(mg_jobj *surface) { return g_window_from_surface(NULL, surface); }

/* --------------------------------------------- the asset manager of an AssetManager
 *
 * AAssetManager_fromJava. The framework's AssetManager is one of three kinds (android/content/res/AssetManager.java): the
 * app's own, whose native manager is the app's (ndk/mg_ndk.c: the assets of the app's APKs), as is a driver's stand-in for
 * one and the platform's; and another package's (meglerForPackage: Google Play services' or microG's inside an app that
 * hosts them, what createPackageContext gives), whose native manager reads that package's APK and then its splits, the ones
 * its open() reads from Java (meglerPackageApk, meglerPackageSplits: the core's numbers of them). Android's is the native
 * half of the very object, so native code reads what Java reads.
 *
 * It was the app's manager for every AssetManager. The map of microG's Google Maps is MapLibre's, whose native library is
 * given the AssetManager of microG's context and opens the style's sprites and glyphs with it ("asset://sprites.json",
 * "asset://Roboto%20Medium/0-255.pbf", files of microG's APK): they were looked for in the app's APKs, and Citymapper's log
 * (0.1.0.690) had "Failed to load sprite: Could not read asset" and "Failed to load glyph range 0-255 for font stack Roboto
 * Medium: Could not read asset" for every font of the style -- the pictures and the letters the map's style draws with.
 */
#define MAX_PACKAGE_APKS 40

static void *g_am_from_java(void *env, mg_jobj *am)
{
    const mg_zip *apks[MAX_PACKAGE_APKS];
    mg_jvalue v;
    void *mgr;
    int n = 0, base;
    u32 i;
    (void)env;
    if (!MG_RUNTIME_OBJ(am) || !mg_dvm_instance_of(am, "android/content/res/AssetManager")) return mg_asset_manager();
    v.j = 0;
    if (!mg_dvm_call_virtual(am, "meglerPackageApk", "()I", NULL, &v)) {
        mg_dvm_clear_pending();
        return mg_asset_manager();
    }
    base = v.i;
    if (base <= 0) return mg_asset_manager();          /* the app's own (0); a package whose APK could not be opened has none */
    if (mg_java_apk(base)) apks[n++] = mg_java_apk(base);
    v.j = 0;
    if (!mg_dvm_call_virtual(am, "meglerPackageSplits", "()[I", NULL, &v)) mg_dvm_clear_pending();
    else if (v.l && v.l->kind == MG_J_PRIM_ARRAY) {
        const i32 *numbers = (const i32 *)v.l->u.arr.data;
        for (i = 0; i < v.l->u.arr.len && n < MAX_PACKAGE_APKS; i++)
            if (mg_java_apk(numbers[i])) apks[n++] = mg_java_apk(numbers[i]);
    }
    mgr = mg_asset_manager_of(apks, n);
    {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 8)
            mg_info("java: AAssetManager_fromJava: another package's AssetManager -- native code reads the assets of its %d APK(s), the first %s", n,
                    n ? apks[0]->path : "none");
    }
    return mgr;
}

/* --------------------------------------------- hardware buffers and Java's HardwareBuffer
 *
 * AHardwareBuffer_toHardwareBuffer and _fromHardwareBuffer (<android/hardware_buffer_jni.h>, libandroid since Android 8), and
 * the natives of the framework's android.hardware.HardwareBuffer (its overlay says what it is): a Java HardwareBuffer is an
 * AHardwareBuffer of ndk/mg_ahb.c, a reference of which the object holds. toHardwareBuffer makes one for native code (a
 * reference taken for it); fromHardwareBuffer gives the buffer of one, no reference taken, as Android's.
 *
 * Office (Word, Excel, PowerPoint) looks up toHardwareBuffer, allocate and release in libandroid.so at its first content
 * surface (ARC::Android's IHardwareBufferPlatformSharableSurface), and calls dlerror after each lookup: a lookup that found
 * nothing is an OException that nothing catches, and each of the three ended so, abort(), about two minutes in (issue #75).
 */
typedef struct hb_desc {
    u32 width, height, layers, format;
    u64 usage;
    u32 stride, rfu0;
    u64 rfu1;
} hb_desc;
typedef int (*hb_alloc_fn)(const hb_desc *, void **);
typedef void (*hb_ref_fn)(void *);
typedef void (*hb_describe_fn)(const void *, hb_desc *);
typedef int (*hb_lock_fn)(void *, u64, int, const void *, void **);
typedef int (*hb_unlock_fn)(void *, int *);
static struct {
    hb_alloc_fn allocate;
    hb_ref_fn acquire, release;
    hb_describe_fn describe;
    hb_lock_fn lock;
    hb_unlock_fn unlock;
} H;

static bool hb_found(void)
{
    if (!H.lock) {
        H.allocate = (hb_alloc_fn)mg_bionic_find("AHardwareBuffer_allocate");
        H.acquire = (hb_ref_fn)mg_bionic_find("AHardwareBuffer_acquire");
        H.release = (hb_ref_fn)mg_bionic_find("AHardwareBuffer_release");
        H.describe = (hb_describe_fn)mg_bionic_find("AHardwareBuffer_describe");
        H.unlock = (hb_unlock_fn)mg_bionic_find("AHardwareBuffer_unlock");
        H.lock = (hb_lock_fn)mg_bionic_find("AHardwareBuffer_lock");
    }
    return H.allocate && H.acquire && H.release && H.describe && H.lock && H.unlock;
}

/* The Java object of a buffer and the reference it holds: NULL when the buffer is none of the native side's. */
static mg_jobj *hb_object(void *buffer, bool acquire)
{
    hb_desc d;
    mg_jvalue args[6], ret;
    if (!buffer || !hb_found()) return NULL;
    memset(&d, 0, sizeof(d));
    H.describe(buffer, &d);
    if (!d.width || !d.height) return NULL;
    if (acquire) H.acquire(buffer);
    memset(args, 0, sizeof(args));
    args[0].j = (i64)(mg_addr)buffer;
    args[1].i = (i32)d.width;
    args[2].i = (i32)d.height;
    args[3].i = (i32)d.format;
    args[4].i = (i32)d.layers;
    args[5].j = (i64)d.usage;
    ret.j = 0;
    if (!mg_dvm_call_static("android/hardware/HardwareBuffer", "meglerOf", "(JIIIIJ)Landroid/hardware/HardwareBuffer;", args, &ret) || !ret.l) {
        mg_dvm_clear_pending();
        if (acquire) H.release(buffer);
        return NULL;
    }
    return ret.l;
}

static void *g_hb_from_java(void *env, mg_jobj *hb)
{
    mg_jvalue v;
    (void)env;
    v.j = 0;
    if (!MG_RUNTIME_OBJ(hb) || !mg_dvm_instance_of(hb, "android/hardware/HardwareBuffer")) return NULL;
    if (!mg_dvm_get_field(hb, "mNativeObject", &v)) mg_dvm_clear_pending();
    return (void *)(mg_addr)v.j;
}

static void HB_nCreate(mg_jcall *c)
{
    hb_desc d;
    void *buffer = NULL;
    memset(&d, 0, sizeof(d));
    d.width = (u32)c->args[0].i;
    d.height = (u32)c->args[1].i;
    d.format = (u32)c->args[2].i;
    d.layers = (u32)c->args[3].i;
    d.usage = (u64)c->args[4].j;
    c->ret.j = hb_found() && H.allocate(&d, &buffer) == 0 ? (i64)(mg_addr)buffer : 0;
}

static void HB_nRelease(mg_jcall *c)
{
    if (c->args[0].j && hb_found()) H.release((void *)(mg_addr)c->args[0].j);
}

/*
 * What a buffer holds, into a bitmap of its size (Bitmap.wrapHardwareBuffer): the buffer locked for the CPU to read (which
 * reads back what the graphics processor drew into it), its rows into the bitmap's in Android's RGBA order. RGBA_8888 as it
 * is, RGBX_8888 opaque, RGB_888 and RGB_565 widened; false for another format or a bitmap of another size.
 */
static void HB_nCopy(mg_jcall *c)
{
    void *buffer = (void *)(mg_addr)c->args[0].j, *src = NULL;
    i64 bm = bitmap_of(c->args[1].l);
    mg_java_gfx_bitmap b;
    hb_desc d;
    u32 x, y;
    c->ret.z = 0;
    if (!buffer || !bm || !hb_found()) return;
    memset(&d, 0, sizeof(d));
    H.describe(buffer, &d);
    if (d.format != 1 && d.format != 2 && d.format != 3 && d.format != 4) {
        mg_note_once("java: Bitmap.wrapHardwareBuffer of a buffer of format %u: not read here", d.format);
        return;
    }
    if (!mg_java_gfx_bitmap_info(bm, &b) || b.width != (i32)d.width || b.height != (i32)d.height) return;
    if (H.lock(buffer, 3 /* AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN */, -1, NULL, &src) != 0 || !src) return;
    if (mg_java_gfx_lock_rgba(bm, &b)) {
        for (y = 0; y < d.height; y++) {
            u8 *to = (u8 *)b.pixels + (size_t)y * (size_t)b.stride;
            const u8 *row = (const u8 *)src + (size_t)y * d.stride * (d.format == 4 ? 2u : d.format == 3 ? 3u : 4u);
            if (d.format == 1) memcpy(to, row, (size_t)d.width * 4);
            else for (x = 0; x < d.width; x++, to += 4) {
                if (d.format == 2) { to[0] = row[4 * x]; to[1] = row[4 * x + 1]; to[2] = row[4 * x + 2]; }
                else if (d.format == 3) { to[0] = row[3 * x]; to[1] = row[3 * x + 1]; to[2] = row[3 * x + 2]; }
                else {
                    u32 p = (u32)row[2 * x] | ((u32)row[2 * x + 1] << 8);
                    to[0] = (u8)(((p >> 11) & 31) * 255 / 31);
                    to[1] = (u8)(((p >> 5) & 63) * 255 / 63);
                    to[2] = (u8)((p & 31) * 255 / 31);
                }
                to[3] = 255;
            }
        }
        mg_java_gfx_unlock_rgba(bm);
        c->ret.z = 1;
    }
    H.unlock(buffer, NULL);
}

/*
 * The app's native code calls these with its JNI's jobjects: Megler's objects under its own runtime, references of ART's
 * under ART (artvm/mg_artvm.h, mg_artvm_in and _out). The functions above take objects; these take what the app has.
 */
static void *g_hb_to_java_app(void *env, void *buffer)
{
    mg_jobj *o = hb_object(buffer, true);
    (void)env;
    {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 2) mg_info("java: AHardwareBuffer_toHardwareBuffer: %s", o ? "a HardwareBuffer of it" : "none: no buffer of the system's");
    }
    return o ? mg_artvm_out(o) : NULL;
}
static void *g_hb_from_java_app(void *env, void *hb) { return g_hb_from_java(env, mg_artvm_in(hb)); }
static int g_bitmap_get_info_app(void *env, void *b, g_bitmap_info *info) { return g_bitmap_get_info(env, mg_artvm_in(b), info); }
static int g_bitmap_lock_app(void *env, void *b, void **address) { return g_bitmap_lock(env, mg_artvm_in(b), address); }
static int g_bitmap_unlock_app(void *env, void *b) { return g_bitmap_unlock(env, mg_artvm_in(b)); }
static mg_nwindow *g_window_from_surface_app(void *env, void *surface) { return g_window_from_surface(env, mg_artvm_in(surface)); }
static void *g_am_from_java_app(void *env, void *am) { return g_am_from_java(env, mg_artvm_in(am)); }

static const mg_sym k_java_ndk[] = {
    MG_WRAP("AHardwareBuffer_toHardwareBuffer", g_hb_to_java_app), MG_WRAP("AHardwareBuffer_fromHardwareBuffer", g_hb_from_java_app),
    MG_WRAP("AndroidBitmap_getInfo", g_bitmap_get_info_app), MG_WRAP("AndroidBitmap_lockPixels", g_bitmap_lock_app),
    MG_WRAP("AndroidBitmap_unlockPixels", g_bitmap_unlock_app),
    MG_WRAP("ANativeWindow_fromSurface", g_window_from_surface_app),
    MG_WRAP("AAssetManager_fromJava", g_am_from_java_app),
    MG_END
};

const mg_sym *mg_java_ndk_table(void) { return k_java_ndk; }

/* ------------------------------------------------------------ NativeActivity
 *
 * android.app.NativeActivity's natives (the framework's overlay), as Android 9's android_app_NativeActivity.cpp has them: an
 * activity of the app's own on top of NativeActivity is run by the Java driver (apk/mg_apk.c), and this is what gives its
 * native code an ANativeActivity whose clazz is that activity. Its JNI calls on clazz are then calls of the app's own Java:
 * KOReader's LuaJIT launcher asks its MainActivity for extractAssets(), the screen's size, the device and eighty more, and
 * under the NativeActivity driver, whose activity is a stand-in with a name, every answer was zero and it ended at its start
 * (issue #23).
 *
 * loadNativeCode, on the main thread in the activity's onCreate: the library the class loader found for android.app.lib_name
 * is opened as bionic's dlopen opens it (the one System.loadLibrary loaded already, as KOReader's constructor loads it; its
 * JNI_OnLoad is not run for this, as Android's OpenNativeLibrary runs none), its entry (android.app.func_name) is called with
 * the activity, and the activity's handle is the ANativeActivity. The callbacks are called on the main thread as the activity
 * hears of each thing: start, resume, the window's surface (its window from ANativeWindow_fromSurface; made again when the
 * surface is another, said resized when its size changes), its input queue (InputQueue's, below), focus, the content's
 * rectangle, the configuration, low memory, pause, stop, destroy. What native code asks of the activity
 * (ANativeActivity_finish and the rest, mg_java_native_activity_ask) is done by the activity on its main thread.
 */
#define MAX_NATIVE_ACTIVITIES 8

typedef struct java_na {
    mg_na_activity activity;           /* first: the ANativeActivity native code holds */
    mg_na_callbacks callbacks;
    mg_jobj *self;                     /* the activity, a root of the collector's; NULL in a free slot */
    char *internal, *external, *obb;
    mg_nwindow *window;                /* the window of the surface native code was told of, a reference of ours */
    int window_w, window_h;
} java_na;

static java_na g_na[MAX_NATIVE_ACTIVITIES];
static bool g_na_rooted;
static mg_lock g_na_lock = MG_LOCK_INIT;
static char g_na_error[400];

#define NA_CALL0(na, slot) do { if ((na)->callbacks.slot) MG_GFN(void (*)(mg_na_activity *), (na)->callbacks.slot)(&(na)->activity); } while (0)
#define NA_CALL1(na, slot, arg) \
    do { if ((na)->callbacks.slot) MG_GFN(void (*)(mg_na_activity *, void *), (na)->callbacks.slot)(&(na)->activity, (void *)(arg)); } while (0)

/* The activity a handle names: one of ours, in use. */
static java_na *na_of(i64 handle)
{
    java_na *na = (java_na *)(intptr_t)handle;
    if (na < &g_na[0] || na >= &g_na[MAX_NATIVE_ACTIVITIES] || !na->self) return NULL;
    return na;
}

static void NA_loadNativeCode(mg_jcall *c)
{
    void *(*dl_open)(const char *, int) = (void *(*)(const char *, int))mg_bionic_find("dlopen");
    void *(*dl_sym)(void *, const char *) = (void *(*)(void *, const char *))mg_bionic_find("dlsym");
    const char *(*dl_error)(void) = (const char *(*)(void))mg_bionic_find("dlerror");
    const char *path = mg_dvm_string_utf8(c->args[0].l), *func = mg_dvm_string_utf8(c->args[1].l), *base;
    mg_jobj *saved = c->args[8].l;
    java_na *na = NULL;
    void *lib, *entry;
    int previous, i;
    c->ret.j = 0;
    g_na_error[0] = 0;
    if (!path || !func || !dl_open || !dl_sym) {
        mg_strlcpy(g_na_error, "no library or entry named", sizeof(g_na_error));
        return;
    }
    base = strrchr(path, '/');
    base = base ? base + 1 : path;
    /* The library is the app's, of the class loader's scope (as Runtime.nativeLoad loads it, dvm/mg_dvm_jvm.c). */
    previous = mg_ld_set_scope(mg_dvm_library_scope(mg_dvm_loader_scope(c->args[9].l)));
    lib = dl_open(path, 2 /* RTLD_NOW */);
    if (!lib) {
        const char *why = dl_error ? dl_error() : NULL;
        mg_strlcpy(g_na_error, why ? why : "dlopen failed", sizeof(g_na_error));
    }
    entry = lib ? dl_sym(lib, func) : NULL;
    mg_ld_set_scope(previous);
    if (!lib) return;
    if (!entry) {
        snprintf(g_na_error, sizeof(g_na_error), "dlsym failed: undefined symbol \"%s\" in \"%s\"", func, base);
        return;
    }
    mg_lock_acquire(&g_na_lock);
    if (!g_na_rooted) {
        for (i = 0; i < MAX_NATIVE_ACTIVITIES; i++) mg_dvm_add_root(&g_na[i].self);
        g_na_rooted = true;
    }
    for (i = 0; i < MAX_NATIVE_ACTIVITIES && !na; i++)
        if (!g_na[i].self) na = &g_na[i];
    if (na) {
        memset(na, 0, sizeof(*na));
        na->self = c->self;
    }
    mg_lock_release(&g_na_lock);
    if (!na) {
        snprintf(g_na_error, sizeof(g_na_error), "more than %d NativeActivities at once", MAX_NATIVE_ACTIVITIES);
        return;
    }
    na->internal = c->args[3].l ? mg_strdup(mg_dvm_string_utf8(c->args[3].l)) : NULL;
    na->obb = c->args[4].l ? mg_strdup(mg_dvm_string_utf8(c->args[4].l)) : NULL;
    na->external = c->args[5].l ? mg_strdup(mg_dvm_string_utf8(c->args[5].l)) : NULL;
    na->activity.callbacks = &na->callbacks;
    na->activity.vm = mg_jni_vm();
    na->activity.env = mg_jni_env();
    /* (The activity as the app's JNI has it: a global reference of ART's under ART, kept by g_na[]'s root.) */
    na->activity.clazz = mg_artvm_routed() ? mg_artvm_ref(c->self) : (void *)c->self;
    na->activity.internalDataPath = na->internal;
    na->activity.externalDataPath = na->external;
    na->activity.sdkVersion = c->args[6].i;
    na->activity.assetManager = g_am_from_java(NULL, c->args[7].l);
    na->activity.obbPath = na->obb;
    mg_info("java: NativeActivity %s: %s, %s", mg_dvm_class_name(c->self), base, func);
    if (saved && saved->kind == MG_J_PRIM_ARRAY && saved->u.arr.len)
        MG_GFN(void (*)(mg_na_activity *, void *, size_t), entry)(&na->activity, saved->u.arr.data, (size_t)saved->u.arr.len);
    else
        MG_GFN(void (*)(mg_na_activity *, void *, size_t), entry)(&na->activity, NULL, 0);
    c->ret.j = (i64)(intptr_t)na;
}

static void NA_getDlError(mg_jcall *c) { c->ret.l = mg_dvm_new_string(g_na_error); }

static void na_window_gone(java_na *na)
{
    if (!na->window) return;
    NA_CALL1(na, onNativeWindowDestroyed, na->window);
    mg_nwindow_release(na->window);
    na->window = NULL;
}

static void NA_unloadNativeCode(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    if (!na) return;
    NA_CALL0(na, onDestroy);
    if (na->window) mg_nwindow_release(na->window);
    free(na->internal);
    free(na->external);
    free(na->obb);
    mg_lock_acquire(&g_na_lock);
    memset(na, 0, sizeof(*na));
    mg_lock_release(&g_na_lock);
}

static void NA_onStart(mg_jcall *c) { java_na *na = na_of(c->args[0].j); if (na) NA_CALL0(na, onStart); }
static void NA_onResume(mg_jcall *c) { java_na *na = na_of(c->args[0].j); if (na) NA_CALL0(na, onResume); }
static void NA_onPause(mg_jcall *c) { java_na *na = na_of(c->args[0].j); if (na) NA_CALL0(na, onPause); }
static void NA_onStop(mg_jcall *c) { java_na *na = na_of(c->args[0].j); if (na) NA_CALL0(na, onStop); }
static void NA_onConfigurationChanged(mg_jcall *c) { java_na *na = na_of(c->args[0].j); if (na) NA_CALL0(na, onConfigurationChanged); }
static void NA_onLowMemory(mg_jcall *c) { java_na *na = na_of(c->args[0].j); if (na) NA_CALL0(na, onLowMemory); }

static void NA_onSaveInstanceState(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    void (*g_free)(void *) = (void (*)(void *))mg_bionic_find("free");
    size_t len = 0;
    void *state;
    c->ret.l = NULL;
    if (!na || !na->callbacks.onSaveInstanceState) return;
    state = MG_GFN(void *(*)(mg_na_activity *, size_t *), na->callbacks.onSaveInstanceState)(&na->activity, &len);
    if (!state) return;
    if (len && len < (1u << 30)) {
        c->ret.l = mg_dvm_new_array("[B", (i32)len);
        if (c->ret.l) memcpy(c->ret.l->u.arr.data, state, len);
    }
    /* Native code made it with malloc: freed as Android frees it. */
    if (g_free) g_free(state);
}

static void NA_onWindowFocusChanged(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    if (na && na->callbacks.onWindowFocusChanged)
        MG_GFN(void (*)(mg_na_activity *, int), na->callbacks.onWindowFocusChanged)(&na->activity, c->args[1].z ? 1 : 0);
}

static void NA_onSurfaceCreated(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    mg_nwindow *w;
    if (!na) return;
    w = g_window_from_surface(NULL, c->args[1].l);
    if (na->window) mg_nwindow_release(na->window);
    na->window = w;
    if (!w) return;
    mg_nwindow_buffer_size(w, &na->window_w, &na->window_h);
    NA_CALL1(na, onNativeWindowCreated, w);
}

/* The surface is another, or the same one at another size: native code's window made again, or said resized. */
static void NA_onSurfaceChanged(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    mg_nwindow *w;
    int width = 0, height = 0;
    if (!na) return;
    w = g_window_from_surface(NULL, c->args[1].l);
    if (w != na->window) {
        na_window_gone(na);
        na->window = w;
        if (w) {
            mg_nwindow_buffer_size(w, &na->window_w, &na->window_h);
            NA_CALL1(na, onNativeWindowCreated, w);
        }
        return;
    }
    if (w) mg_nwindow_release(w);
    if (!na->window) return;
    mg_nwindow_buffer_size(na->window, &width, &height);
    if (width != na->window_w || height != na->window_h) {
        na->window_w = width;
        na->window_h = height;
        NA_CALL1(na, onNativeWindowResized, na->window);
    }
}

static void NA_onSurfaceRedrawNeeded(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    if (na && na->window) NA_CALL1(na, onNativeWindowRedrawNeeded, na->window);
}

static void NA_onSurfaceDestroyed(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    if (na) na_window_gone(na);
}

static void NA_onInputQueueCreated(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    if (na) NA_CALL1(na, onInputQueueCreated, (mg_input_queue *)(intptr_t)c->args[1].j);
}

static void NA_onInputQueueDestroyed(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    if (na) NA_CALL1(na, onInputQueueDestroyed, (mg_input_queue *)(intptr_t)c->args[1].j);
}

static void NA_onContentRectChanged(mg_jcall *c)
{
    java_na *na = na_of(c->args[0].j);
    i32 rect[4];
    if (!na || !na->callbacks.onContentRectChanged) return;
    rect[0] = c->args[1].i;
    rect[1] = c->args[2].i;
    rect[2] = c->args[1].i + c->args[3].i;
    rect[3] = c->args[2].i + c->args[4].i;
    MG_GFN(void (*)(mg_na_activity *, const i32 *), na->callbacks.onContentRectChanged)(&na->activity, rect);
}

bool mg_java_native_activity_ask(mg_na_activity *a, int what, i32 arg1, i32 arg2)
{
    java_na *na = na_of((i64)(intptr_t)a);
    mg_jvalue args[3];
    if (!na) return false;
    if (what == MG_NA_FINISH) mg_info("java: NativeActivity %s: native code asked it to finish", mg_dvm_class_name(na->self));
    args[0].j = args[1].j = args[2].j = 0;
    args[0].i = what;
    args[1].i = arg1;
    args[2].i = arg2;
    if (!mg_dvm_call_virtual(na->self, "meglerFromNative", "(III)V", args, NULL)) mg_dvm_clear_pending();
    return true;
}

/*
 * android.view.InputQueue: the core's AInputQueue (ndk/mg_ndk.c) under a window's InputQueue, its events put in by the
 * framework (meglerSend: the window's touches by pointer, its keys), a key native code finishes unhandled handed back to the
 * queue's Java object, which gives it to the window's activity (meglerUnhandledKey). Each queue has a slot whose Java object
 * is a root while the queue lives.
 */
#define MAX_INPUT_QUEUES 8

typedef struct java_iq {
    mg_input_queue *queue;
    mg_jobj *owner;
} java_iq;

static java_iq g_iq[MAX_INPUT_QUEUES];
static bool g_iq_rooted;

static void iq_unhandled_key(void *ctx, int keycode, bool down)
{
    java_iq *s = (java_iq *)ctx;
    mg_jvalue args[2];
    mg_jobj *owner = s->owner;
    if (!owner) return;
    args[0].j = args[1].j = 0;
    args[0].i = keycode;
    args[1].z = down;
    if (!mg_dvm_call_virtual(owner, "meglerUnhandledKey", "(IZ)V", args, NULL)) mg_dvm_clear_pending();
}

static void IQ_nativeInit(mg_jcall *c)
{
    java_iq *s = NULL;
    int i;
    c->ret.j = 0;
    mg_lock_acquire(&g_na_lock);
    if (!g_iq_rooted) {
        for (i = 0; i < MAX_INPUT_QUEUES; i++) mg_dvm_add_root(&g_iq[i].owner);
        g_iq_rooted = true;
    }
    for (i = 0; i < MAX_INPUT_QUEUES && !s; i++)
        if (!g_iq[i].queue) s = &g_iq[i];
    if (s) {
        s->queue = mg_input_queue_create();
        s->owner = c->args[0].l;
    }
    mg_lock_release(&g_na_lock);
    if (!s) {
        mg_warn("java: more than %d input queues at once: the window's input is not taken", MAX_INPUT_QUEUES);
        return;
    }
    mg_input_queue_on_unhandled_key(s->queue, iq_unhandled_key, s);
    c->ret.j = (i64)(intptr_t)s->queue;
}

static void IQ_nativeDispose(mg_jcall *c)
{
    mg_input_queue *q = (mg_input_queue *)(intptr_t)c->args[0].j;
    int i;
    if (!q) return;
    mg_lock_acquire(&g_na_lock);
    for (i = 0; i < MAX_INPUT_QUEUES; i++)
        if (g_iq[i].queue == q) {
            g_iq[i].queue = NULL;
            g_iq[i].owner = NULL;
        }
    mg_lock_release(&g_na_lock);
    mg_input_queue_destroy(q);
}

static void IQ_nativeTouch(mg_jcall *c)
{
    mg_input_queue_touch((mg_input_queue *)(intptr_t)c->args[0].j, c->args[1].i, c->args[2].i, c->args[3].f, c->args[4].f);
}

static void IQ_nativeKey(mg_jcall *c) { mg_input_queue_key((mg_input_queue *)(intptr_t)c->args[0].j, c->args[1].i, c->args[2].z); }

/* ------------------------------------------- a SurfaceTexture's frames for OpenGL ES
 *
 * SurfaceTexture.updateTexImage, on the consumer's thread with its context current: the newest frame -- the texture's front
 * Bitmap, B, G, R, A premultiplied, rows top first -- turned to R, G, B, A and put on the app's external texture, which is
 * made an EGL image of a texture of the layer's (mg_egl_external_upload: at the first frame and when the size changes; the
 * pixels alone after that), and flushed, for the other contexts of its share group. Its premultiplied alpha stays: a frame
 * cleared to nothing is a texture of nothing, as on Android, where a texture with no buffer latched reads opaque black. The
 * state is the texture's (its long), made at its first frame; detachFromGLContext lets go of the OpenGL objects with the
 * context current, release of the memory alone.
 */
typedef struct st_gl {
    u32 tex;                           /* the app's external texture it was made for */
    u32 helper;
    void *image;
    int helper_w, helper_h;
    u8 *rgba;
    size_t rgba_size;
} st_gl;

static void ST_meglerTexImage(mg_jcall *c)
{
    static volatile i32 said;
    st_gl *g = (st_gl *)(mg_addr)c->args[0].j;
    const u32 tex = (u32)c->args[1].i;
    i64 bm = bitmap_of(c->args[2].l);
    mg_java_gfx_bitmap b;
    size_t need;
    i32 x, y;
    bool ok;
    c->ret.j = c->args[0].j;
    if (!tex || !bm || !mg_java_gfx_bitmap_info(bm, &b) || b.width <= 0 || b.height <= 0) return;
    if (!g) {
        g = (st_gl *)mg_alloc(sizeof(*g));
        c->ret.j = (i64)(mg_addr)g;
    }
    if (g->tex != tex) {
        /* (Another texture, of a context that may not be this one: its objects are left to it.) */
        g->tex = tex;
        g->helper = 0;
        g->image = NULL;
        g->helper_w = g->helper_h = 0;
    }
    need = (size_t)b.width * (size_t)b.height * 4;
    if (g->rgba_size < need) {
        free(g->rgba);
        g->rgba = (u8 *)mg_try_alloc(need);
        g->rgba_size = g->rgba ? need : 0;
        if (!g->rgba) return; /* (no room: the texture keeps the picture it has) */
    }
    for (y = 0; y < b.height; y++) {
        const u8 *src = (const u8 *)b.pixels + (size_t)y * (size_t)b.stride;
        u8 *dst = g->rgba + (size_t)y * (size_t)b.width * 4;
        for (x = 0; x < b.width; x++, src += 4, dst += 4) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = src[3];
        }
    }
    ok = mg_egl_external_upload_flushed(tex, &g->helper, &g->image, &g->helper_w, &g->helper_h, g->rgba, b.width, b.height);
    if (mg_atomic_add(&said, 1) <= 3)
        mg_info("java: a SurfaceTexture's frame of %dx%d %s its OpenGL ES texture %u (updateTexImage)", (int)b.width, (int)b.height,
                ok ? "is on" : "could NOT be put on", (unsigned)tex);
}

static void ST_meglerTexGone(mg_jcall *c)
{
    st_gl *g = (st_gl *)(mg_addr)c->args[0].j;
    if (!g) return;
    if (c->args[1].z) mg_egl_external_forget(&g->helper, &g->image);
    free(g->rgba);
    free(g);
}

/*
 * nativeEvent(ptr, int[] v, float[] axes): a whole event (InputQueue.meglerSend) -- v: key (1/0), action, source, device, meta
 * state, flags, key code, scan code, repeat count, buttons, action button, edge flags, pointer count, milliseconds since the
 * gesture began, then each pointer's id and each one's tool; axes: each pointer's MG_INPUT_AXES axes in turn.
 */
static void IQ_nativeEvent(mg_jcall *c)
{
    mg_input_queue *q = (mg_input_queue *)(intptr_t)c->args[0].j;
    mg_jobj *va = c->args[1].l, *fa = c->args[2].l;
    mg_input_desc d;
    const i32 *v;
    const float *f;
    int i, n;
    if (!q || !va || va->u.arr.len < 14) return;
    v = (const i32 *)va->u.arr.data;
    memset(&d, 0, sizeof(d));
    d.key = v[0] != 0;
    d.action = v[1];
    d.source = v[2];
    d.device = v[3];
    d.meta = v[4];
    d.flags = v[5];
    d.keycode = v[6];
    d.scancode = v[7];
    d.repeat = v[8];
    d.button_state = v[9];
    d.action_button = v[10];
    d.edge_flags = v[11];
    n = d.key ? 0 : v[12];
    if (n < 0 || n > MG_INPUT_POINTERS || va->u.arr.len < 14u + 2u * (u32)n) return;
    if (n && (!fa || fa->u.arr.len < (u32)n * MG_INPUT_AXES)) return;
    d.pointer_count = n;
    d.down_ago_ns = (i64)v[13] * 1000000;
    f = fa ? (const float *)fa->u.arr.data : NULL;
    for (i = 0; i < n; i++) {
        d.ids[i] = v[14 + i];
        d.tools[i] = v[14 + n + i];
        memcpy(d.axes[i], f + i * MG_INPUT_AXES, sizeof(d.axes[i]));
    }
    mg_input_queue_event(q, &d);
}

#define NA(name, sig, fn) { "android/app/NativeActivity", name, sig, fn }

static const mg_jhle k_natives[] = {
    NA("loadNativeCode", "(Ljava/lang/String;Ljava/lang/String;Landroid/os/MessageQueue;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;ILandroid/content/res/AssetManager;[BLjava/lang/ClassLoader;Ljava/lang/String;)J",
       NA_loadNativeCode),
    NA("getDlError", "()Ljava/lang/String;", NA_getDlError),
    NA("unloadNativeCode", "(J)V", NA_unloadNativeCode),
    NA("onStartNative", "(J)V", NA_onStart),
    NA("onResumeNative", "(J)V", NA_onResume),
    NA("onSaveInstanceStateNative", "(J)[B", NA_onSaveInstanceState),
    NA("onPauseNative", "(J)V", NA_onPause),
    NA("onStopNative", "(J)V", NA_onStop),
    NA("onConfigurationChangedNative", "(J)V", NA_onConfigurationChanged),
    NA("onLowMemoryNative", "(J)V", NA_onLowMemory),
    NA("onWindowFocusChangedNative", "(JZ)V", NA_onWindowFocusChanged),
    NA("onSurfaceCreatedNative", "(JLandroid/view/Surface;)V", NA_onSurfaceCreated),
    NA("onSurfaceChangedNative", "(JLandroid/view/Surface;III)V", NA_onSurfaceChanged),
    NA("onSurfaceRedrawNeededNative", "(JLandroid/view/Surface;)V", NA_onSurfaceRedrawNeeded),
    NA("onSurfaceDestroyedNative", "(J)V", NA_onSurfaceDestroyed),
    NA("onInputQueueCreatedNative", "(JJ)V", NA_onInputQueueCreated),
    NA("onInputQueueDestroyedNative", "(JJ)V", NA_onInputQueueDestroyed),
    NA("onContentRectChangedNative", "(JIIII)V", NA_onContentRectChanged),
    { "android/view/InputQueue", "nativeInit", "(Landroid/view/InputQueue;)J", IQ_nativeInit },
    { "android/view/InputQueue", "nativeDispose", "(J)V", IQ_nativeDispose },
    { "android/view/InputQueue", "nativeTouch", "(JIIFF)V", IQ_nativeTouch },
    { "android/view/InputQueue", "nativeKey", "(JIZ)V", IQ_nativeKey },
    { "android/view/InputQueue", "nativeEvent", "(J[I[F)V", IQ_nativeEvent },
    { "android/hardware/HardwareBuffer", "nCreate", "(IIIIJ)J", HB_nCreate },
    { "android/hardware/HardwareBuffer", "nRelease", "(J)V", HB_nRelease },
    { "android/hardware/HardwareBuffer", "nCopy", "(JLandroid/graphics/Bitmap;)Z", HB_nCopy },
    { "android/graphics/SurfaceTexture", "meglerTexImage", "(JILandroid/graphics/Bitmap;)J", ST_meglerTexImage },
    { "android/graphics/SurfaceTexture", "meglerTexGone", "(JZ)V", ST_meglerTexGone },
    { NULL, NULL, NULL, NULL },
};

const mg_jhle *mg_java_ndk_natives(void) { return k_natives; }
