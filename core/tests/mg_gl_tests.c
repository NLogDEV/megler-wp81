/*
 * OpenGL ES and EGL from an app's Java (core/src/drivers/mg_java_gl.c, mg_java_gles.c), called as the runtime calls them:
 * an mg_jcall with one value for each parameter of the Java declaration, arrays, strings and buffers made by the runtime.
 * The OpenGL ES is the stand-in that draws (mg_gl_standin.c), given to the core where ANGLE would be, so what a call drew
 * can be read back; the shell is this file, which keeps every picture it is handed.
 *
 * What is checked is the Java side's own work: that every native the framework declares is bound, values and floats
 * reaching the function, arrays and their offsets, java.nio buffers of each kind and their positions, strings both ways,
 * Android's exceptions; contexts and surfaces of megler.EGLNative; and the window composed of the views' picture and a
 * surface's frame under them -- a hole, a half-transparent row, the frame upside down as OpenGL has it, read back as
 * B, G, R, A and as R, G, B, A, scaled, moved, gone -- with whatever pack buffer and framebuffer the app left bound. And
 * what a swap costs at a phone's size, on this machine, with the stand-in's read-back (a copy of memory, which ANGLE's is
 * not: that one waits for the GPU).
 */
#include <stdio.h>

#include "../src/drivers/mg_java.h"
#include "../src/drivers/mg_java_gl.h"
#ifdef MG_WP81
#include "megler_wp81_graphics.h"
#endif
#include "../src/dvm/mg_dvm.h"
#include "../src/dvm/mg_dvm_internal.h"
#include "../src/bionic/mg_bionic.h"
#include "../src/host/mg_host.h"
#include "../src/ld/mg_ld.h"
#include "../src/ndk/mg_ahb.h"
#include "../src/ndk/mg_egl.h"
#include "../src/ndk/mg_gpuname.h"
#include "../src/ndk/mg_ndk.h"
#include "mg_gfx_tests.h"
#include "mg_gl_standin.h"
#include "../src/drivers/mg_java_gfx.h"

const char *megler_data_dir(void);

static int t_checks, t_failed;
static mg_test_sink t_sink;
static void *t_sink_user;

static void say(const char *fmt, ...)
{
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (t_sink) t_sink(line, t_sink_user);
    else {
        fputs(line, stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
}

#define CHECK(cond)                                                    \
    do {                                                               \
        t_checks++;                                                    \
        if (!(cond)) {                                                 \
            t_failed++;                                                \
            say("  FAIL %s:%d: %s", __FILE__, __LINE__, #cond);        \
        }                                                              \
    } while (0)

#define CHECK_HEX(expr, want)                                                                        \
    do {                                                                                             \
        u32 got_ = (u32)(expr), want_ = (u32)(want);                                                 \
        t_checks++;                                                                                  \
        if (got_ != want_) {                                                                         \
            t_failed++;                                                                              \
            say("  FAIL %s:%d: %s = %08x, expected %08x", __FILE__, __LINE__, #expr, got_, want_);   \
        }                                                                                            \
    } while (0)

/* --------------------------------------------------------- calling a native */

static mg_jvalue I(i32 v)
{
    mg_jvalue x;
    x.j = 0;
    x.i = v;
    return x;
}

static mg_jvalue J(i64 v)
{
    mg_jvalue x;
    x.j = v;
    return x;
}

static mg_jvalue F(float v)
{
    mg_jvalue x;
    x.j = 0;
    x.f = v;
    return x;
}

static mg_jvalue Z(bool v)
{
    mg_jvalue x;
    x.j = 0;
    x.z = v;
    return x;
}

static mg_jvalue L(mg_jobj *v)
{
    mg_jvalue x;
    x.j = 0;
    x.l = v;
    return x;
}

static const mg_jhle *find_native(const char *cls, const char *name, const char *sig)
{
    const mg_jhle *tables[2], *e;
    int t;
    tables[0] = mg_java_gl_natives();
    tables[1] = mg_java_gles_natives();
    for (t = 0; t < 2; t++)
        for (e = tables[t]; e->cls; e++)
            if (!strcmp(e->cls, cls) && !strcmp(e->name, name) && (!e->sig || !strcmp(e->sig, sig))) return e;
    return NULL;
}

/* A native by its class ("GLES20", "EGLNative"), name and signature, with `count` values for its parameters, in the order of the Java declaration. */
static mg_jvalue call(const char *cls, const char *name, const char *sig, int count, ...)
{
    char full[80];
    const mg_jhle *e;
    mg_jvalue args[16];
    mg_jcall c;
    va_list ap;
    int i;
    memset(&c, 0, sizeof(c));
    memset(args, 0, sizeof(args));
    va_start(ap, count);
    for (i = 0; i < count && i < 16; i++) args[i] = va_arg(ap, mg_jvalue);
    va_end(ap);
    snprintf(full, sizeof(full), "%s/%s", !strcmp(cls, "EGLNative") ? "megler" : "android/opengl", cls);
    e = find_native(full, name, sig);
    if (!e) {
        t_failed++;
        say("  FAIL: no native %s.%s%s", full, name, sig);
        return c.ret;
    }
    c.name = e->name;
    c.sig = sig;
    c.args = args;
    e->fn(&c);
    return c.ret;
}

#define GL20(name, sig, ...) call("GLES20", name, sig, __VA_ARGS__)
#define EGL(name, sig, ...) call("EGLNative", name, sig, __VA_ARGS__)

static mg_jobj *ints(int n)
{
    mg_jobj *a = mg_dvm_new_array("[I", n);
    return a;
}
static i32 *ints_of(mg_jobj *a) { return (i32 *)a->u.arr.data; }

static const char *thrown(void)
{
    static char text[300];
    text[0] = 0;
    if (mg_dvm_pending()) {
        mg_dvm_describe_pending(text, sizeof(text));
        mg_dvm_clear_pending();
    }
    return text;
}

static const char *text_of(mg_jobj *s)
{
    const char *t = s ? mg_dvm_string_utf8(s) : NULL;
    return t ? t : "(null)";
}

/* ------------------------------------------------------------- the shell */

/* What the window shows: every picture handed over, kept, and the part each said had changed. */
static struct {
    u8 *pixels;
    int width, height;
    int pictures;
    i32 part[4];
} W;

static void shown(const void *pixels, int width, int height, int stride, const i32 part[4])
{
    int r;
    if (W.width != width || W.height != height) {
        free(W.pixels);
        W.pixels = (u8 *)calloc((size_t)width * (size_t)height, 4);
        W.width = width;
        W.height = height;
    }
    /* As a shell that keeps its last picture: the part alone is copied. */
    for (r = part[1]; r < part[3]; r++)
        memcpy(W.pixels + ((size_t)r * (size_t)width + (size_t)part[0]) * 4, (const u8 *)pixels + (size_t)r * (size_t)stride + (size_t)part[0] * 4,
               (size_t)(part[2] - part[0]) * 4);
    memcpy(W.part, part, sizeof(W.part));
    W.pictures++;
}

/* A pixel of the window as 0xRRGGBB (the shell takes the picture as opaque). */
static u32 window_pixel(int x, int y)
{
    const u8 *p = W.pixels + ((size_t)y * (size_t)W.width + (size_t)x) * 4;
    return (u32)p[2] << 16 | (u32)p[1] << 8 | p[0];
}

/* A picture of the views: B, G, R, A premultiplied, rows top first; opaque grey, with a hole and a row of black at half alpha in it. */
static u8 *views_picture(int width, int height, int hx, int hy, int hw, int hh, int dim_row)
{
    u8 *p = (u8 *)malloc((size_t)width * (size_t)height * 4);
    int x, y;
    for (y = 0; y < height; y++)
        for (x = 0; x < width; x++) {
            u8 *q = p + ((size_t)y * (size_t)width + (size_t)x) * 4;
            bool hole = x >= hx && x < hx + hw && y >= hy && y < hy + hh;
            if (hole && y == dim_row) {
                q[0] = q[1] = q[2] = 0;
                q[3] = 128;
            } else if (hole) {
                q[0] = q[1] = q[2] = q[3] = 0;
            } else {
                q[0] = q[1] = q[2] = 0x80;
                q[3] = 255;
            }
        }
    return p;
}

static const i32 k_all[4] = { 0, 0, 0, 0 };

/* --------------------------------------------------------------- the tests */

/* Every GLES native the framework declares has a function, the generated one's or one by hand. */
static void test_bound(void)
{
    const mg_jhle *d;
    int declared = 0, bound = 0, generated = 0, by_hand = 0;
    say("OpenGL ES from Java: the GLES classes' natives bound");
    for (d = mg_java_gles_declared(); d->cls; d++) {
        const mg_jhle *e = find_native(d->cls, d->name, d->sig);
        declared++;
        if (e) bound++;
        else say("  not bound: %s.%s%s", d->cls, d->name, d->sig);
    }
    for (d = mg_java_gles_natives(); d->cls; d++) generated++;
    /* (The GLES classes' alone: EGL14's natives are in that table too, mg_java_gl.c's "EGL14".) */
    for (d = mg_java_gl_natives(); d->cls; d++)
        if (!strncmp(d->cls, "android/opengl/GLES", 19)) by_hand++;
    say("  %d declared by the framework's GLES10 to GLES32, %d bound: %d generated (tools/gles-natives.py), %d by hand", declared, bound, generated, by_hand);
    CHECK(declared == 832);
    CHECK(bound == declared);
    CHECK(generated + by_hand == declared);
}

/*
 * The entry points of ANGLE's own extensions, which ANGLE names in GL_EXTENSIONS (GL_CHROMIUM_bind_uniform_location,
 * GL_ANGLE_provoking_vertex, ...): given to an app that asks for them, as ANGLE's other functions are, on every processor --
 * on x86_64 and x86 as adapters made from ANGLE's own headers (tools/gl-adapters.py). Flutter's Skia binds
 * glBindUniformLocationCHROMIUM for the first, and with none given for an extension the context said it had it refused its
 * whole interface: "Failed to set up Skia Gr context", and every Flutter app on a PC drew nothing (issue #27), where the
 * phone's 32-bit ARM, which gives ANGLE's functions as they are, drew them.
 */
static void test_angle_extensions(void)
{
    static const char *const names[] = {
        "glBindUniformLocationCHROMIUM", "glCopyTextureCHROMIUM", "glCopySubTextureCHROMIUM", "glLoseContextCHROMIUM",
        "glProvokingVertexANGLE", "glPolygonModeANGLE", "glRequestExtensionANGLE", "glTexStorage2DMultisampleANGLE",
        "glDrawArraysInstancedBaseInstanceANGLE", "glDrawElementsInstancedBaseVertexBaseInstanceANGLE",
        "glMultiDrawArraysInstancedBaseInstanceANGLE", "glMultiDrawElementsInstancedBaseVertexBaseInstanceANGLE",
        "glCopySubTexture3DANGLE", "glGetInteger64vEXT",
    };
    size_t i;
    int given = 0;
    say("the entry points of ANGLE's own extensions given to an app (Flutter's Skia binds glBindUniformLocationCHROMIUM)");
    /* (The stand-in has a function for every name only as a complete driver, as ANGLE has these.) */
    mg_gl_standin_set_complete(true);
    for (i = 0; i < MG_COUNT(names); i++) {
        if (mg_egl_resolve(names[i])) given++;
        else say("  not given: %s", names[i]);
    }
    mg_gl_standin_set_complete(false);
    CHECK(given == (int)MG_COUNT(names));
#if MG_GL_ADAPTERS
    /* (Each an adapter of its own: on x86 the arguments it puts on the stack are its prototype's, 17 words the most.) */
    CHECK(mg_gl_adapter_arg_bytes("glBindUniformLocationCHROMIUM") == 12);
    CHECK(mg_gl_adapter_arg_bytes("glCopySubTexture3DANGLE") == 68);
    CHECK(mg_gl_adapter_arg_bytes("glBlobCacheCallbacksANGLE") == -1);
#endif
}

/*
 * Which graphics processors Mesa's freedreno is tried on, where an app is set to it (megler_run_config.gles, mg_egl.c's
 * mesa_load): an Adreno, by Qualcomm's vendor id or by its name as Windows gives it, and nothing else -- on any other, the app
 * draws with ANGLE. And under a stand-in, which is no Mesa, megler_gles says ANGLE. (The fallbacks themselves, with ANGLE
 * loaded after them: tools/build-tests.sh win, mg_angle_windows.c's Mesa modes.)
 */
static void test_gles_choice(void)
{
    const char *gles;
    say("Mesa's freedreno is tried on an Adreno alone; a stand-in is ANGLE");
    CHECK(mg_egl_gpu_is_adreno("Qualcomm(R) Adreno(TM) 530 GPU", 0x5143));
    CHECK(mg_egl_gpu_is_adreno("Qualcomm(R) Adreno(TM) 304 GPU", 0));
    CHECK(mg_egl_gpu_is_adreno("", 0x5143));
    CHECK(!mg_egl_gpu_is_adreno("NVIDIA GeForce RTX 3060", 0x10de));
    CHECK(!mg_egl_gpu_is_adreno("Microsoft Basic Render Driver", 0x1414));
    CHECK(!mg_egl_gpu_is_adreno(NULL, 0));
    gles = megler_gles();
    CHECK(gles && !strcmp(gles, "angle"));
}

/*
 * What the D3DKMT core's bring-up journal of the start before says (mg_egl.c, mesa_journal; drivers/mesa-arm32's fd_kmt.c):
 * a Lumia 950 XL restarted itself at Minecraft's first frames on Mesa (0.1.0.908), and the start after must draw with ANGLE
 * rather than restart the phone again. A journal that ends with "ok:" or "closed:" ended well; one cut off at a step --
 * and one a restart left the rest of as zeros -- never ended; one with "failed:" failed. Its last line's words are said.
 */
static void test_mesa_journal(void)
{
    static const char ok[] = "  0.001 open: the D3DKMT core\r\n  0.050 submit 1 (fence 1): SubmitCommand 0\r\n"
                             "  0.120 ok: the GPU ran the first 10 submits (fences 1 to 10); nothing more is journaled\r\n";
    static const char closed[] = "  0.001 open: x\r\n  2.000 closed: the device closed; the GPU done through fence 3 of 3 submitted\r\n";
    static const char cut[] = "  0.001 open: x\r\n  0.400 self-test: passed\r\n  0.410 submit 3 (fence 3): 120 dwords at 0x1000\r\n";
    static const char failed[] = "  0.001 open: x\r\n  3.100 failed: the self-test: 4 NOPs (type 2) did not finish in 3000 ms\r\n";
    char zeros[sizeof(cut) + 64];
    char last[200];
    unsigned lines = 0;
    say("Mesa's bring-up journal of the start before: ended, cut off (zeros after a restart), failed");
    CHECK(mg_egl_mesa_journal_verdict(ok, sizeof(ok) - 1, last, sizeof(last), &lines) == 0);
    CHECK(lines == 3 && !strncmp(last, "ok: the GPU ran", 15));
    CHECK(mg_egl_mesa_journal_verdict(closed, sizeof(closed) - 1, last, sizeof(last), NULL) == 0);
    CHECK(mg_egl_mesa_journal_verdict(cut, sizeof(cut) - 1, last, sizeof(last), &lines) == 1);
    CHECK(lines == 3 && !strcmp(last, "submit 3 (fence 3): 120 dwords at 0x1000"));
    memset(zeros, 0, sizeof(zeros));
    memcpy(zeros, cut, sizeof(cut) - 1);
    CHECK(mg_egl_mesa_journal_verdict(zeros, sizeof(zeros), last, sizeof(last), &lines) == 1);
    CHECK(lines == 3 && !strncmp(last, "submit 3", 8));
    CHECK(mg_egl_mesa_journal_verdict(failed, sizeof(failed) - 1, last, sizeof(last), NULL) == 2);
    CHECK(!strncmp(last, "failed: the self-test", 21));
    CHECK(mg_egl_mesa_journal_verdict("", 0, last, sizeof(last), &lines) == 1 && lines == 0 && !last[0]);
}

/*
 * Which attempt makes the app's display (mg_egl.c, make_display) on a graphics processor below the 9_3 ANGLE needs -- a
 * Surface RT's or a Surface 2's 9_1, which the stand-in plays by making a display only on WARP: none where this machine's
 * own processor is 9_3 or more, as every phone's (nothing is tried in software there), and WARP's, the third, with the flag
 * egl-level-9_1, which takes the processor for 9_1. A processor the stand-in does not refuse gets the first attempt's
 * display, as before.
 */
static void test_display_choice(void)
{
    char how[48], flags[700], flag[700];
    const char *data = megler_data_dir();
    const int own = mg_host_d3d11_hardware_level();
    const bool own_below = own > 0 && own < 0x9300;
    int asked = 0, warp = 0;
    FILE *f;
    say("the app's display on a graphics processor below 9_3 (this machine's own: %d_%d%s)", own >> 12, (own >> 8) & 15,
        own ? "" : ", no Direct3D");
    mg_gl_standin_reset(true, false);
    CHECK(mg_egl_display_try(how, sizeof(how)) && !strcmp(how, "Direct3D 11"));
    mg_gl_standin_displays(&asked, &warp);
    CHECK(asked == 1 && warp == 0);
    /* 9_1, the flag off: no display, two attempts and none in software -- unless this machine's own processor is below 9_3. */
    mg_gl_standin_set_level(0x9100);
    CHECK(mg_egl_display_try(how, sizeof(how)) == own_below);
    mg_gl_standin_displays(&asked, &warp);
    CHECK(asked == (own_below ? 3 : 2) && warp == (own_below ? 1 : 0));
    if (!data || !*data) {
        say("  (no data folder for the flag egl-level-9_1: the third attempt is not tried)");
    } else {
        snprintf(flags, sizeof(flags), "%s/flags", data);
        snprintf(flag, sizeof(flag), "%s/flags/egl-level-9_1", data);
        mg_path_mkdirs(flags);
        f = fopen(flag, "w");
        if (f) fclose(f);
        CHECK(mg_egl_display_try(how, sizeof(how)) && !strcmp(how, "Direct3D 11 on WARP, in software"));
        mg_gl_standin_displays(&asked, &warp);
        CHECK(asked == 3 && warp == 1);
        /* And a processor the stand-in does not refuse, the flag on: the first attempt's, as before. */
        mg_gl_standin_set_level(0);
        CHECK(mg_egl_display_try(how, sizeof(how)) && !strcmp(how, "Direct3D 11"));
        mg_gl_standin_displays(&asked, &warp);
        CHECK(asked == 1 && warp == 0);
        mg_path_remove(flag, NULL);
    }
    mg_gl_standin_reset(true, false);
}

/*
 * The EGL version an app is told: the tests' stand-ins for ANGLE say EGL 1.5 and name no fence syncs (EGL_KHR_fence_sync),
 * as ANGLE over Direct3D 11 does on the phone; EGL 1.5 has them, so the app is told 1.4 (mg_egl.c, tell_version).
 */
static void test_version(void)
{
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    unsigned (*init)(void *, int *, int *) = (unsigned (*)(void *, int *, int *))mg_egl_resolve("eglInitialize");
    const char *(*query)(void *, int) = (const char *(*)(void *, int))mg_egl_resolve("eglQueryString");
    void *d;
    int major = 0, minor = 0;
    const char *version;
    say("EGL: the version an app is told, of an EGL 1.5 without fence syncs");
    CHECK(get_display && init && query);
    if (!get_display || !init || !query) return;
    d = get_display(NULL);
    CHECK(d && init(d, &major, &minor));
    version = query(d, 0x3054);
    say("  EGL %d.%d, \"%s\"", major, minor, version ? version : "(none)");
    CHECK(major == 1 && minor == 4);
    CHECK(version && !strncmp(version, "1.4", 3));
}

/*
 * The client extensions an app is told (eglQueryString of EGL_NO_DISPLAY): ANGLE's without its own ways to a display of a
 * renderer or device it picks (EGL_ANGLE_platform_angle_d3d and the other _platform_angle_*, _device_creation*,
 * EGL_EXT_platform_device), so that Chromium's older GL code takes eglGetDisplay's display, as on a phone, and not ANGLE's
 * Direct3D 11 one, which is none of the layer's (CCTV News' UC WebView core ended so).
 */
static void test_client_extensions(void)
{
    const char *(*query)(void *, int) = (const char *(*)(void *, int))mg_egl_resolve("eglQueryString");
    const char *ext;
    say("EGL: the client extensions an app is told");
    CHECK(query != NULL);
    if (!query) return;
    ext = query(NULL, 0x3055);
    say("  \"%s\"", ext ? ext : "(none)");
    CHECK(ext && strstr(ext, "EGL_EXT_client_extensions") && strstr(ext, "EGL_KHR_debug"));
    CHECK(ext && strstr(ext, "EGL_ANGLE_platform_angle") && !strstr(ext, "EGL_ANGLE_platform_angle_"));
    CHECK(ext && !strstr(ext, "EGL_ANGLE_device_creation") && !strstr(ext, "EGL_EXT_platform_device"));
    CHECK(ext && !strstr(ext, "  ") && ext[0] != ' ');
}

/* The core's log while a test listens: lines with "egl: " in them counted, by kind, and handed on to the sink that was there. */
static mg_log_sink t_log_was;
static void *t_log_was_user;
static int t_versions_said, t_refusals_said, t_es1_said;
static char t_version_line[300];

static void listen_egl(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "egl: a context of OpenGL ES ")) {
        t_versions_said++;
        if (!t_version_line[0]) mg_strlcpy(t_version_line, line, sizeof(t_version_line));
    }
    if (strstr(line, "egl: eglCreateContext was refused")) t_refusals_said++;
    if (strstr(line, "egl: OpenGL ES 1: its contexts are made with the configuration of their window surface")) t_es1_said++;
    if (t_log_was) t_log_was(level, line, t_log_was_user);
}

/*
 * Contexts of a version above what the display makes, as the WebView's own ANGLE asks for them over this EGL: 3.2 and 3.1, each
 * with its context lost on a reset and then without, before the 3.0 it gets. The stand-in refuses more than 3.0 as ANGLE over
 * Direct3D 11 does, with EGL_BAD_MATCH, which the app reads with eglGetError; the log says each version once, as what it is,
 * and not as a refusal to look into; 3.0 is made.
 */
static void test_context_versions(void)
{
    typedef void *(*fn_create)(void *, void *, void *, const int *);
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    fn_create create = (fn_create)mg_egl_resolve("eglCreateContext");
    unsigned (*destroy)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyContext");
    int (*get_error)(void) = (int (*)(void))mg_egl_resolve("eglGetError");
    static const int asked[][9] = {
        { 0x3098, 3, 0x30FB, 2, 0x31BD, 0x31BF, 0x3038 },     /* 3.2, lost on a reset (EGL 1.5's name) */
        { 0x3098, 3, 0x30FB, 2, 0x3038 },
        { 0x3098, 3, 0x30FB, 1, 0x31BD, 0x31BF, 0x3038 },
        { 0x3098, 3, 0x30FB, 1, 0x3038 },
    };
    static const int es3[] = { 0x3098, 3, 0x30FB, 0, 0x31BD, 0x31BF, 0x3038 };
    mg_gl_standin_stats st;
    void *d, *ctx;
    int errors[MG_COUNT(asked)], i, refused = 0;
    say("EGL: contexts of OpenGL ES 3.2 and 3.1 refused as ANGLE over Direct3D 11 refuses them, said once each; 3.0 made");
    CHECK(get_display && create && destroy && get_error);
    if (!get_display || !create || !destroy || !get_error) return;
    d = get_display(NULL);
    mg_log_get_sink(&t_log_was, &t_log_was_user);
    t_versions_said = t_refusals_said = 0;
    t_version_line[0] = 0;
    mg_log_set_sink(listen_egl, NULL);
    for (i = 0; i < (int)MG_COUNT(asked); i++) {
        ctx = create(d, NULL, NULL, asked[i]);
        errors[i] = get_error();
        if (!ctx) refused++;
        else destroy(d, ctx);
    }
    ctx = create(d, NULL, NULL, es3);
    mg_log_set_sink(t_log_was, t_log_was_user);
    mg_gl_standin_stats_get(&st);
    say("  %d of 4 refused, errors 0x%x 0x%x 0x%x 0x%x; the versions said %d times, refusals %d; 3.0: %s", refused, (unsigned)errors[0],
        (unsigned)errors[1], (unsigned)errors[2], (unsigned)errors[3], t_versions_said, t_refusals_said, ctx ? "made" : "refused");
    if (t_version_line[0]) say("  %s", t_version_line);
    CHECK(refused == 4 && st.refused_versions >= 4);
    for (i = 0; i < (int)MG_COUNT(asked); i++) CHECK_HEX(errors[i], 0x3009);
    CHECK(t_versions_said == 2 && t_refusals_said == 0);
    CHECK(strstr(t_version_line, "OpenGL ES 3.2 (lost on a reset) asked for and refused (EGL_BAD_MATCH): this display makes OpenGL ES 3.0 at most") != NULL);
    CHECK(ctx != NULL);
    if (ctx) destroy(d, ctx);
}

/*
 * An error is the app's until its next EGL call, as eglGetError says "the error of the last called EGL function": Unity 6 asks
 * for a context of OpenGL ES 3.2, is refused (EGL_BAD_MATCH), gets its 3.0, and later asks eglGetError after an
 * eglGetConfigAttrib that answered -- EGL_NATIVE_VISUAL_ID, which this layer answers itself -- and was told EGL_BAD_MATCH,
 * which it logged as that call's ("[EGL] eglGetConfigAttrib(): EGL_BAD_MATCH", Muv-Luv Girls Garden X). After the refusal
 * the error is EGL_BAD_MATCH; after a call that succeeded, whichever, EGL_SUCCESS.
 */
static void test_error_last_call(void)
{
    typedef void *(*fn_create)(void *, void *, void *, const int *);
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    fn_create create = (fn_create)mg_egl_resolve("eglCreateContext");
    unsigned (*destroy)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyContext");
    unsigned (*choose)(void *, const int *, void **, int, int *) = (unsigned (*)(void *, const int *, void **, int, int *))mg_egl_resolve("eglChooseConfig");
    unsigned (*attrib)(void *, void *, int, int *) = (unsigned (*)(void *, void *, int, int *))mg_egl_resolve("eglGetConfigAttrib");
    int (*get_error)(void) = (int (*)(void))mg_egl_resolve("eglGetError");
    static const int es32[] = { 0x3098, 3, 0x30FB, 2, 0x3038 };
    static const int want[] = { 0x3033, 0x0004, 0x3040, 0x0004, 0x3038 };     /* a window, OpenGL ES 2 */
    /* WebRTC's EglBase.CONFIG_RECORDABLE: 888, OpenGL ES 2, one that can be recorded. */
    static const int recorded[] = { 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3040, 0x0004, 0x3142, 1, 0x3038 };
    void *d, *ctx, *config = NULL, *recordable = NULL;
    int n = 0, visual = -1, after_refusal, after_answer, after_choose, records = -1;
    unsigned answered;
    say("EGL: an error is the app's until its next call -- a refused context's EGL_BAD_MATCH, then eglGetConfigAttrib's EGL_SUCCESS");
    CHECK(get_display && create && destroy && choose && attrib && get_error);
    if (!get_display || !create || !destroy || !choose || !attrib || !get_error) return;
    d = get_display(NULL);
    CHECK(choose(d, want, &config, 1, &n) && n >= 1 && config);
    n = 0;
    CHECK(choose(d, recorded, &recordable, 1, &n) && n >= 1 && recordable && attrib(d, recordable, 0x3142, &records) && records == 1);
    ctx = create(d, NULL, NULL, es32);
    if (ctx) destroy(d, ctx);
    after_refusal = get_error();
    ctx = create(d, NULL, NULL, es32);
    if (ctx) destroy(d, ctx);
    answered = attrib(d, config, 0x302E, &visual);              /* EGL_NATIVE_VISUAL_ID: the layer's own answer */
    after_answer = get_error();
    ctx = create(d, NULL, NULL, es32);
    if (ctx) destroy(d, ctx);
    choose(d, want, &config, 1, &n);
    after_choose = get_error();
    say("  after the refusal 0x%x; after eglGetConfigAttrib (%s, visual %d) 0x%x; after eglChooseConfig 0x%x", (unsigned)after_refusal,
        answered ? "answered" : "refused", visual, (unsigned)after_answer, (unsigned)after_choose);
    CHECK(ctx == NULL);
    CHECK_HEX(after_refusal, 0x3009);
    CHECK(answered && visual == 1);
    CHECK_HEX(after_answer, 0x3000);
    CHECK_HEX(after_choose, 0x3000);
}

/* The core's log while test_reset_said listens: its lines of contexts said to be reset, the first one kept, and of how many. */
static int t_resets_said, t_reset_counts_said;
static char t_reset_line[600], t_reset_count_line[600];
static void listen_reset(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "gl: a context of the app's says it was reset")) {
        t_resets_said++;
        if (!t_reset_line[0]) mg_strlcpy(t_reset_line, line, sizeof(t_reset_line));
    }
    if (strstr(line, "gl: contexts of the app's have said")) {
        t_reset_counts_said++;
        mg_strlcpy(t_reset_count_line, line, sizeof(t_reset_count_line));
    }
    if (t_log_was) t_log_was(level, line, t_log_was_user);
}

/*
 * A context that says it was reset (glGetGraphicsResetStatusKHR, as the app is given it): said in the log the first times
 * with what there was then -- the Direct3D device, the memory, the addresses -- and then only now and then, with how many
 * times; nothing while it says no reset. Chrome 158's contexts were lost so on 0.1.0.778, 8322 times in 30 s, ANGLE losing
 * each on a GL_OUT_OF_MEMORY, and nothing in the log said why. What the app is told is what EGL said. And which context of
 * the app's it is: the one current, by its number among those the app made, with how many were made after it -- the context
 * a new one of Chrome's was run on (its ANGLE runs all of its own on one of ours) is told from a new one of ours so.
 */
static void test_reset_said(void)
{
    typedef void *(*fn_create)(void *, void *, void *, const int *);
    typedef unsigned (*fn_make)(void *, void *, void *, void *);
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    fn_create create = (fn_create)mg_egl_resolve("eglCreateContext");
    fn_make make = (fn_make)mg_egl_resolve("eglMakeCurrent");
    unsigned (*destroy)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyContext");
    u32 (*reset)(void) = (u32 (*)(void))mg_egl_resolve("glGetGraphicsResetStatusKHR");
    static const int es3[] = { 0x3098, 3, 0x31BD, 0x31BF, 0x3038 };
    void *d, *ctx = NULL, *later = NULL;
    u32 got[3];
    int i;
    say("OpenGL ES: a context that says it was reset is said in the log, with the memory and the addresses, the first times, and which context it is");
    CHECK(reset != NULL && get_display && create && make && destroy);
    if (!reset || !get_display || !create || !make || !destroy) return;
    d = get_display(NULL);
    ctx = create(d, NULL, NULL, es3);
    CHECK(ctx && make(d, NULL, NULL, ctx));
    mg_log_get_sink(&t_log_was, &t_log_was_user);
    t_resets_said = t_reset_counts_said = 0;
    t_reset_line[0] = t_reset_count_line[0] = 0;
    mg_log_set_sink(listen_reset, NULL);
    mg_gl_standin_set_reset_status(0);
    got[0] = reset();
    mg_gl_standin_set_reset_status(0x8255);
    got[1] = reset();
    /* Another context made, and the first one still current: it is the one that says it, one made after it. */
    later = create(d, NULL, NULL, es3);
    for (i = 0; i < 20; i++) got[2] = reset();
    mg_gl_standin_set_reset_status(0);
    mg_log_set_sink(t_log_was, t_log_was_user);
    make(d, NULL, NULL, NULL);
    if (later) destroy(d, later);
    if (ctx) destroy(d, ctx);
    say("  told 0x%x, then 0x%x and 0x%x; said %d times, and %d lines of how many; %s; %s", (unsigned)got[0], (unsigned)got[1], (unsigned)got[2],
        t_resets_said, t_reset_counts_said, t_reset_line[0] ? t_reset_line : "(nothing said)", t_reset_count_line[0] ? t_reset_count_line : "(no count)");
    CHECK_HEX(got[0], 0);
    CHECK_HEX(got[1], 0x8255);
    CHECK_HEX(got[2], 0x8255);
    CHECK(t_resets_said == 3 && t_reset_counts_said == 1);
    CHECK(strstr(t_reset_line, "unknown") != NULL && strstr(t_reset_line, "memory:") != NULL);
    CHECK(strstr(t_reset_line, "; the context is the app's ") != NULL && strstr(t_reset_line, "; 0 made after it") != NULL);
    CHECK(strstr(t_reset_count_line, "(the last: the context is the app's ") != NULL && strstr(t_reset_count_line, "; 1 made after it)") != NULL);
}

/* The core's log while test_out_of_memory_said listens: its lines of GL_OUT_OF_MEMORY told, the first one kept. */
static int t_oom_said;
static char t_oom_line[600];
static void listen_oom(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "gl: the app is told GL_OUT_OF_MEMORY")) {
        t_oom_said++;
        if (!t_oom_line[0]) mg_strlcpy(t_oom_line, line, sizeof(t_oom_line));
    }
    if (t_log_was) t_log_was(level, line, t_log_was_user);
}

/*
 * GL_OUT_OF_MEMORY told to the app (glGetError, as the app is given it): what it was told is what ANGLE said, once, and the
 * log says it the first times with the memory and the addresses and which context it was. The app's display has ANGLE's
 * loseContextOnOutOfMemory off (mg_egl.c, k_app_features_off), so such a context is no longer lost, and this line is where
 * the log shows that Direct3D had no room; on 0.1.0.793 Chrome's lost context was the first sign of it.
 */
static void test_out_of_memory_said(void)
{
    typedef void *(*fn_create)(void *, void *, void *, const int *);
    typedef unsigned (*fn_make)(void *, void *, void *, void *);
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    fn_create create = (fn_create)mg_egl_resolve("eglCreateContext");
    fn_make make = (fn_make)mg_egl_resolve("eglMakeCurrent");
    unsigned (*destroy)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyContext");
    u32 (*get_error)(void) = (u32 (*)(void))mg_egl_resolve("glGetError");
    static const int es3[] = { 0x3098, 3, 0x31BD, 0x31BF, 0x3038 };
    void *d, *ctx;
    u32 got[3];
    say("OpenGL ES: GL_OUT_OF_MEMORY told to the app is said in the log, with the memory, the addresses and the context, the first times");
    CHECK(get_display && create && make && destroy && get_error);
    if (!get_display || !create || !make || !destroy || !get_error) return;
    d = get_display(NULL);
    ctx = create(d, NULL, NULL, es3);
    CHECK(ctx && make(d, NULL, NULL, ctx));
    mg_log_get_sink(&t_log_was, &t_log_was_user);
    t_oom_said = 0;
    t_oom_line[0] = 0;
    mg_log_set_sink(listen_oom, NULL);
    got[0] = get_error();
    mg_gl_standin_set_error(0x0502);
    got[1] = get_error();
    mg_gl_standin_set_error(0x0505);
    got[2] = get_error();
    mg_log_set_sink(t_log_was, t_log_was_user);
    make(d, NULL, NULL, NULL);
    if (ctx) destroy(d, ctx);
    say("  told 0x%x, 0x%x, 0x%x; said %d times: %s", (unsigned)got[0], (unsigned)got[1], (unsigned)got[2], t_oom_said, t_oom_line[0] ? t_oom_line : "(nothing said)");
    CHECK_HEX(got[0], 0);
    CHECK_HEX(got[1], 0x502);
    CHECK_HEX(got[2], 0x505);
    CHECK(t_oom_said == 1);
    CHECK(strstr(t_oom_line, "memory:") != NULL && strstr(t_oom_line, "; the context is the app's ") != NULL);
}

/* The core's log while test_device_lost listens: the loss said, the app ended for it, the refused calls counted, contexts let go of. */
static int t_lost_said, t_lost_counts, t_lost_taken;
static volatile i32 t_lost_ended;
static char t_lost_line[1100], t_lost_end_line[900], t_lost_count_line[400];
static void listen_lost(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "egl: Mesa's graphics device is lost (")) {
        t_lost_said++;
        if (!t_lost_line[0]) mg_strlcpy(t_lost_line, line, sizeof(t_lost_line));
    }
    if (strstr(line, "after Mesa's device was lost, ")) {
        mg_strlcpy(t_lost_end_line, line, sizeof(t_lost_end_line));
        mg_atomic_add(&t_lost_ended, 1);
    }
    if (strstr(line, "of the app's refused since Mesa's device was lost")) {
        t_lost_counts++;
        if (!t_lost_count_line[0]) mg_strlcpy(t_lost_count_line, line, sizeof(t_lost_count_line));
    }
    if (strstr(line, "let go of, Mesa's device lost")) t_lost_taken++;
    if (t_log_was) t_log_was(level, line, t_log_was_user);
}

/*
 * Mesa's device lost (mg_egl.c, "a lost device"). Royal Revolt 2 on a Lumia 950 XL (0.1.0.826): the GPU hung on the game's
 * first frame, the kernel reset Mesa's D3DKMT device, every submit after was refused (0xc01e0200) and kept what it used, and
 * the game went on drawing into it at 55 frames a second, 100 MB more every 10 s, until the process had no addresses left;
 * Mesa told it nothing. Here the lines Mesa wrote then are given as its standard error gives them: a refused submit of a
 * device still active is no loss, nor are Mesa's own refused submits below three; the core's "device lost" line of a hung
 * device is, said once. From then on a call that goes to Mesa straight -- as on Mesa every call but those Megler answers
 * itself does, through no thunk -- still reaches it (a clear draws), until the thread's next glGetError, which lets its
 * context go and says GL_CONTEXT_LOST once (the next clear draws nothing, no context is current); the app is told
 * GL_UNKNOWN_CONTEXT_RESET, EGL_CONTEXT_LOST at eglSwapBuffers and eglMakeCurrent -- the Java natives too, through
 * EGLNative.error -- a new context is refused (EGL_BAD_ALLOC), and the app is ended a while later (no app runs here: it is
 * said). The same with the thunks or without them (the arm suite's build has them, the win suite's has none). Without the
 * change both clears draw, the context stays current and every call goes on as before.
 */
static void test_device_lost(void)
{
    typedef void *(*fn_create)(void *, void *, void *, const int *);
    typedef void *(*fn_pbuffer)(void *, void *, const int *);
    typedef unsigned (*fn_make)(void *, void *, void *, void *);
    typedef unsigned (*fn_two)(void *, void *);
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    fn_create create = (fn_create)mg_egl_resolve("eglCreateContext");
    fn_pbuffer pbuffer = (fn_pbuffer)mg_egl_resolve("eglCreatePbufferSurface");
    fn_make make = (fn_make)mg_egl_resolve("eglMakeCurrent");
    fn_two destroy = (fn_two)mg_egl_resolve("eglDestroyContext"), destroy_surface = (fn_two)mg_egl_resolve("eglDestroySurface");
    fn_two swap = (fn_two)mg_egl_resolve("eglSwapBuffers");
    int (*egl_error)(void) = (int (*)(void))mg_egl_resolve("eglGetError");
    void *(*current)(void) = (void *(*)(void))mg_egl_resolve("eglGetCurrentContext");
    u32 (*reset)(void) = (u32 (*)(void))mg_egl_resolve("glGetGraphicsResetStatusKHR");
    u32 (*gl_error)(void) = (u32 (*)(void))mg_egl_resolve("glGetError");
    void (*clear)(u32) = (void (*)(u32))mg_egl_resolve("glClear");
    void (*clear_color)(float, float, float, float) = (void (*)(float, float, float, float))mg_egl_resolve("glClearColor");
    static const int es3[] = { 0x3098, 3, 0x3038 }, size[] = { 0x3057, 8, 0x3056, 8, 0x3038 };
    const char *lines_before[] = {
        "fdkmt: device lost (0xc000000d): execution state 1 (GetDeviceState 0x00000000)",
        "MESA: error: flush_submit_list:73: fd_kmt_submit failed: -5 (nr_cmds=1 nr_bos=6)",
        "fdkmt: SubmitCommand(iova=0x23165000 len=552 priv=0) failed: 0xc000000d",
    };
    const char *eio = "MESA: error: flush_submit_list:73: fd_kmt_submit failed: -5 (nr_cmds=1 nr_bos=6)";
    const u64 grace_was = mg_egl_lost_grace_ns;
    mg_gl_standin_stats before, drawn, raw, after;
    void *d, *ctx, *pb, *cur_before = NULL, *cur = (void *)1, *fresh = (void *)1;
    i64 jctx, jsurf, jfresh = 1;
    u32 lost[7], status[2], gl_errors[2];
    int e_swap = 0, e_make = 0, e_create = 0, je[4] = { 0, 0, 0, 0 }, tries;
    unsigned swapped = 1, made = 1, released;
    bool jswapped, jmade;
    size_t i;
    say("OpenGL ES: Mesa's device lost is found in what Mesa says, said once; the app's contexts are lost as on Android, nothing more is drawn, and the app is ended a while later");
    CHECK(get_display && create && pbuffer && make && destroy && destroy_surface && swap && egl_error && current && reset && gl_error && clear && clear_color);
    if (!get_display || !create || !pbuffer || !make || !destroy || !destroy_surface || !swap || !egl_error || !current || !reset || !gl_error || !clear
        || !clear_color)
        return;
    d = get_display(NULL);
    ctx = create(d, NULL, NULL, es3);
    pb = pbuffer(d, NULL, size);
    CHECK(ctx && pb && make(d, pb, pb, ctx));
    jctx = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    jsurf = EGL("createSurface", "(II)J", 2, I(8), I(8)).j;
    CHECK(jctx && jsurf);
    mg_log_get_sink(&t_log_was, &t_log_was_user);
    t_lost_said = t_lost_ended = t_lost_counts = t_lost_taken = 0;
    t_lost_line[0] = t_lost_end_line[0] = t_lost_count_line[0] = 0;
    mg_log_set_sink(listen_lost, NULL);
    mg_egl_lost_grace_ns = 200000000ull;
    for (i = 0; i < MG_COUNT(lines_before); i++) mg_egl_mesa_said(lines_before[i]);
    lost[0] = mg_egl_lost();
    status[0] = reset();
    clear_color(1, 0, 0, 1);
    mg_gl_standin_stats_get(&before);
    clear(0x4000);
    mg_gl_standin_stats_get(&drawn);
    /* The line the user's log of 0.1.0.826 has, twice. */
    mg_egl_mesa_said("fdkmt: device lost (0xc01e0200): execution state 3 (GetDeviceState 0x00000000)");
    mg_egl_mesa_said("fdkmt: device lost (0xc01e0200): execution state 3 (GetDeviceState 0x00000000)");
    lost[1] = mg_egl_lost();
    clear(0x4000);
    mg_gl_standin_stats_get(&raw);
    cur_before = current();
    gl_errors[0] = gl_error();
    gl_errors[1] = gl_error();
    clear(0x4000);
    mg_gl_standin_stats_get(&after);
    cur = current();
    status[1] = reset();
    swapped = swap(d, pb);
    e_swap = egl_error();
    made = make(d, pb, pb, ctx);
    e_make = egl_error();
    fresh = create(d, NULL, NULL, es3);
    e_create = egl_error();
    released = make(d, NULL, NULL, NULL);
    /* The app's Java (MeglerEGL over megler.EGLNative): the same answers, and why through EGLNative.error. */
    jswapped = EGL("swap", "(JJIIII)Z", 6, J(jsurf), J(jctx), I(0), I(0), I(0), I(0)).z;
    je[0] = EGL("error", "()I", 0).i;
    je[1] = EGL("error", "()I", 0).i;
    jmade = EGL("makeCurrent", "(JJ)Z", 2, J(jsurf), J(jctx)).z;
    je[2] = EGL("error", "()I", 0).i;
    jfresh = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    je[3] = EGL("error", "()I", 0).i;
    for (tries = 0; tries < 300 && !t_lost_ended; tries++) mg_sleep_ns(10000000ull);
    mg_log_set_sink(t_log_was, t_log_was_user);
    mg_egl_lost_grace_ns = grace_was;
    EGL("destroySurface", "(J)V", 1, J(jsurf));
    EGL("destroyContext", "(J)V", 1, J(jctx));
    if (fresh) destroy(d, fresh);
    destroy(d, ctx);
    destroy_surface(d, pb);
    /* Forgotten as another OpenGL ES is given; then Mesa's own refused submits, the core saying nothing: the third is a loss. */
    mg_egl_set_provider(mg_gl_standin);
    lost[2] = mg_egl_lost();
    mg_egl_mesa_said(eio);
    mg_egl_mesa_said(eio);
    lost[3] = mg_egl_lost();
    mg_egl_mesa_said(eio);
    lost[4] = mg_egl_lost();
    mg_egl_set_provider(mg_gl_standin);
    /* A core that found the device active through a refusal: Mesa's refused submits are no loss then; the core giving the
       device up for good is. */
    mg_egl_mesa_said("fdkmt: device lost (0xc01e0100): execution state 1 (GetDeviceState 0x00000000)");
    for (i = 0; i < 3; i++) mg_egl_mesa_said(eio);
    lost[5] = mg_egl_lost();
    mg_egl_mesa_said("fdkmt: device lost for good (0xc01e0200): execution state 3; every submit is refused from now on");
    lost[6] = mg_egl_lost();
    mg_egl_set_provider(mg_gl_standin);
    say("  lost 0x%x before, 0x%x after the line, 0x%x forgotten, 0x%x and 0x%x after Mesa's refused submits 2 and 3, 0x%x "
        "and 0x%x where the core said the device was active and then lost for good; reset 0x%x, then 0x%x", (unsigned)lost[0],
        (unsigned)lost[1], (unsigned)lost[2], (unsigned)lost[3], (unsigned)lost[4], (unsigned)lost[5], (unsigned)lost[6],
        (unsigned)status[0], (unsigned)status[1]);
    say("  clears (and dropped) %d -> %d -> %d (current %p) -> %d; current %p; glGetError 0x%x 0x%x; swap %u (0x%x), make %u (0x%x), create %p "
        "(0x%x), release %u", (int)(before.clears + before.dropped), (int)(drawn.clears + drawn.dropped),
        (int)(raw.clears + raw.dropped), cur_before, (int)(after.clears + after.dropped), cur, (unsigned)gl_errors[0], (unsigned)gl_errors[1], swapped, (unsigned)e_swap, made,
        (unsigned)e_make, fresh, (unsigned)e_create, released);
    say("  Java: swap %d 0x%x 0x%x, make %d 0x%x, create %lld 0x%x; said %d, counts %d, let go %d, ended %d", (int)jswapped,
        (unsigned)je[0], (unsigned)je[1], (int)jmade, (unsigned)je[2], (long long)jfresh, (unsigned)je[3], t_lost_said,
        t_lost_counts, t_lost_taken, (int)t_lost_ended);
    say("  %s", t_lost_line[0] ? t_lost_line : "(the loss not said)");
    say("  %s", t_lost_count_line[0] ? t_lost_count_line : "(no count said)");
    say("  %s", t_lost_end_line[0] ? t_lost_end_line : "(the end not said)");
    CHECK_HEX(lost[0], 0);
    CHECK_HEX(status[0], 0);
    CHECK(drawn.clears + drawn.dropped == before.clears + before.dropped + 1);
    CHECK_HEX(lost[1], 0xC01E0200u);
    CHECK(t_lost_said == 1);
    CHECK(strstr(t_lost_line, "(a submit of Mesa's refused: 0xc01e0200, the device hung)") != NULL && strstr(t_lost_line, "memory:") != NULL);
    CHECK(raw.clears + raw.dropped == drawn.clears + drawn.dropped + 1 && cur_before == ctx);
    CHECK(after.clears + after.dropped == raw.clears + raw.dropped && cur == NULL && t_lost_taken >= 1);
    CHECK_HEX(status[1], 0x8255);
    CHECK_HEX(gl_errors[0], 0x0507);
    CHECK_HEX(gl_errors[1], 0);
    CHECK(swapped == 0 && made == 0 && fresh == NULL && released == 1);
    CHECK_HEX((u32)e_swap, 0x300E);
    CHECK_HEX((u32)e_make, 0x300E);
    CHECK_HEX((u32)e_create, 0x3003);
    CHECK(!jswapped && !jmade && jfresh == 0);
    CHECK_HEX((u32)je[0], 0x300E);
    CHECK_HEX((u32)je[1], 0);
    CHECK_HEX((u32)je[2], 0x300E);
    CHECK_HEX((u32)je[3], 0x3003);
    /* (Six calls refused, and the count said at the 1st, 10th, 100th...: once here, at the first, the swap.) */
    CHECK(t_lost_counts == 1);
    CHECK(strstr(t_lost_count_line, "1 call of the app's refused since Mesa's device was lost (the last: eglSwapBuffers: EGL_CONTEXT_LOST)") != NULL);
    CHECK(t_lost_ended == 1 && strstr(t_lost_end_line, "is ended") != NULL && strstr(t_lost_end_line, "(no app runs here: nothing to end)") != NULL);
    CHECK_HEX(lost[2], 0);
    CHECK_HEX(lost[3], 0);
    CHECK_HEX(lost[4], 1);
    CHECK_HEX(lost[5], 0);
    CHECK_HEX(lost[6], 0xC01E0200u);
}

/*
 * ANGLE's Direct3D device removed (a GPU hang the driver gave up on): the app's Java swap of a surface is told
 * EGL_CONTEXT_LOST, as Android's EGL after a GPU reset, where the layer's swap -- which hands frames to the shell and never
 * calls ANGLE's eglSwapBuffers -- said they were shown (Subway Surfers' Unity on the HP Elite x3, 0.1.0.888, drew only what
 * it had linked before the hang). With the device there again, the swap succeeds as before.
 */
static void test_angle_device_removed(void)
{
    i64 jctx, jsurf;
    bool before, lost, again;
    int e_lost, e_after;
    say("OpenGL ES: ANGLE's device removed: the app's swap is told EGL_CONTEXT_LOST, as on Android after a GPU reset");
    jctx = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    jsurf = EGL("createSurface", "(II)J", 2, I(8), I(8)).j;
    CHECK(jctx && jsurf);
    if (!jctx || !jsurf) return;
    CHECK(EGL("makeCurrent", "(JJ)Z", 2, J(jsurf), J(jctx)).z);
    before = EGL("swap", "(JJIIII)Z", 6, J(jsurf), J(jctx), I(0), I(0), I(0), I(0)).z;
    (void)EGL("error", "()I", 0);
    mg_egl_set_device_removed(0x887A0006u);
    lost = EGL("swap", "(JJIIII)Z", 6, J(jsurf), J(jctx), I(0), I(0), I(0), I(0)).z;
    e_lost = EGL("error", "()I", 0).i;
    mg_egl_set_device_removed(0);
    again = EGL("swap", "(JJIIII)Z", 6, J(jsurf), J(jctx), I(0), I(0), I(0), I(0)).z;
    e_after = EGL("error", "()I", 0).i;
    EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0));
    EGL("destroySurface", "(J)V", 1, J(jsurf));
    EGL("destroyContext", "(J)V", 1, J(jctx));
    say("  swap %d before, %d (0x%x) with the device removed, %d (0x%x) after", (int)before, (int)lost, (unsigned)e_lost, (int)again, (unsigned)e_after);
    CHECK(before && !lost && again);
    CHECK_HEX((u32)e_lost, 0x300E);
    CHECK_HEX((u32)e_after, 0);
}

/*
 * OpenGL ES 1 as ANGLE makes it: only for a context made with a configuration, where every other version is made without one
 * here (EGL_KHR_no_config_context). The stand-in makes version 1 so when asked to. A version-1 context -- asked for with no
 * version, as EGL has it, and with 1 -- is made, with the configuration of its window surface (mg_egl.c, context_config: the
 * one given, an 8888 one), and said once; one of version 2 is still made without one; none of them refused. Where version 1
 * is not made at all, its refusal is said, as before. (Made without a configuration, every version-1 context was refused by
 * ANGLE, and an app's GL10 drew in a context of version 2, where its calls do nothing: Google Maps' legacy renderer.)
 */
static void test_context_es1(void)
{
    typedef void *(*fn_create)(void *, void *, void *, const int *);
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    unsigned (*choose)(void *, const int *, void **, int, int *) = (unsigned (*)(void *, const int *, void **, int, int *))mg_egl_resolve("eglChooseConfig");
    fn_create create = (fn_create)mg_egl_resolve("eglCreateContext");
    unsigned (*destroy)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyContext");
    static const int want[] = { 0x3040 /* EGL_RENDERABLE_TYPE */, 0x4 /* OpenGL ES 2 */, 0x3038 };
    static const int es1[] = { 0x3098, 1, 0x3038 }, es2[] = { 0x3098, 2, 0x3038 };
    mg_gl_standin_stats st;
    void *d, *config = NULL, *none = NULL, *one = NULL, *two = NULL, *refused;
    void *none_with = (void *)1, *one_with = (void *)1, *two_with = (void *)1;
    int n = 0;
    say("EGL: contexts of OpenGL ES 1 made with their window's configuration, as ANGLE makes version 1 only with one; 2 without");
    CHECK(get_display && choose && create && destroy);
    if (!get_display || !choose || !create || !destroy) return;
    d = get_display(NULL);
    CHECK(choose(d, want, &config, 1, &n) && n == 1 && config != NULL);
    mg_log_get_sink(&t_log_was, &t_log_was_user);
    t_versions_said = t_refusals_said = t_es1_said = 0;
    mg_log_set_sink(listen_egl, NULL);
    mg_gl_standin_reset(true, true);
    none = create(d, config, NULL, NULL);
    mg_gl_standin_stats_get(&st);
    none_with = st.last_config;
    one = create(d, config, NULL, es1);
    mg_gl_standin_stats_get(&st);
    one_with = st.last_config;
    two = create(d, config, NULL, es2);
    mg_gl_standin_stats_get(&st);
    two_with = st.last_config;
    say("  version 1 asked with no version: %s, with 1: %s, version 2: %s; %d version-1 contexts refused; the note said %d times",
        none ? "made" : "refused", one ? "made" : "refused", two ? "made" : "refused", (int)st.refused_es1, t_es1_said);
    CHECK(none && none_with == config);
    CHECK(one && one_with == config);
    CHECK(two && two_with == NULL);
    CHECK(st.refused_es1 == 0 && st.refused_es1_no_config == 0);
    CHECK(t_es1_said == 1 && t_refusals_said == 0);
    if (none) destroy(d, none);
    if (one) destroy(d, one);
    if (two) destroy(d, two);
    /* An EGL that does not make version 1: refused, and said as a refusal. */
    mg_gl_standin_reset(true, false);
    refused = create(d, config, NULL, NULL);
    mg_log_set_sink(t_log_was, t_log_was_user);
    mg_gl_standin_stats_get(&st);
    CHECK(refused == NULL && st.refused_es1 == 1 && t_refusals_said == 1);
    if (refused) destroy(d, refused);
}

/*
 * The stand-in's complete mode, the driver of OpenGL ES 2.0 alone that a real app is run over (--java app), says what it is
 * in its configuration as well: asked for a configuration that renders OpenGL ES 3, EGL has none, and the one of 2 says 1
 * and 2, as ANGLE's say 3 only where its renderer makes 3.0; a context of 2 is made with it. (It said 3 and refused the
 * context of 3: LocalSend's Flutter engine, which asks for 3 first and for 2 only when no configuration has it, stopped
 * with "Could not create onscreen context" and then faulted in libflutter.so on the configuration it had not got.) The
 * other mode makes 3.0 and has the configuration of it.
 */
static void test_complete_configs(void)
{
    typedef void *(*fn_create)(void *, void *, void *, const int *);
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    unsigned (*choose)(void *, const int *, void **, int, int *) = (unsigned (*)(void *, const int *, void **, int, int *))mg_egl_resolve("eglChooseConfig");
    unsigned (*attrib)(void *, void *, int, int *) = (unsigned (*)(void *, void *, int, int *))mg_egl_resolve("eglGetConfigAttrib");
    fn_create create = (fn_create)mg_egl_resolve("eglCreateContext");
    unsigned (*destroy)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyContext");
    static const int want3[] = { 0x3033 /* EGL_SURFACE_TYPE */, 0x4 /* window */, 0x3040 /* EGL_RENDERABLE_TYPE */, 0x40 /* OpenGL ES 3 */, 0x3038 };
    static const int want2[] = { 0x3033, 0x4, 0x3040, 0x4 /* OpenGL ES 2 */, 0x3038 };
    static const int any[] = { 0x3040, -1 /* EGL_DONT_CARE */, 0x3038 };
    static const int es2[] = { 0x3098, 2, 0x3038 };
    void *d, *c3 = (void *)1, *c2 = NULL, *c = NULL, *two;
    int n3 = -1, n2 = -1, n = -1, says = 0, conforms = 0;
    say("EGL: the complete stand-in, OpenGL ES 2.0 alone, has no configuration of OpenGL ES 3 and one of 2; the other has one of 3");
    CHECK(get_display && choose && attrib && create && destroy);
    if (!get_display || !choose || !attrib || !create || !destroy) return;
    d = get_display(NULL);
    mg_gl_standin_set_complete(true);
    CHECK(choose(d, want3, &c3, 1, &n3) && n3 == 0);
    CHECK(choose(d, want2, &c2, 1, &n2) && n2 == 1 && c2 != NULL);
    CHECK(choose(d, any, &c, 1, &n) && n == 1 && c == c2);
    CHECK(attrib(d, c2, 0x3040, &says) && says == 0x5);
    CHECK(attrib(d, c2, 0x3042 /* EGL_CONFORMANT */, &conforms) && conforms == 0x5);
    two = create(d, c2, NULL, es2);
    CHECK(two != NULL);
    if (two) destroy(d, two);
    mg_gl_standin_set_complete(false);
    say("  complete: %d configurations of OpenGL ES 3, %d of 2, which renders 0x%x; a context of 2: %s", n3, n2, (unsigned)says, two ? "made" : "refused");
    c3 = NULL;
    n3 = -1;
    says = 0;
    CHECK(choose(d, want3, &c3, 1, &n3) && n3 == 1 && c3 != NULL);
    CHECK(attrib(d, c3, 0x3040, &says) && says == 0x45);
}

/*
 * Hardware buffers (ndk/mg_ahb.c) and EGL images of them (mg_egl.c), as Chromium's GPU service and the ANGLE inside it use
 * them, over the stand-in, whose textures keep their pixels and whose EGL images share them: a 4x2 R8G8B8A8 buffer laid out
 * where ANGLE reads it (the ANativeWindowBuffer two pointers in, laid out with the guest's pointers: 96 bytes in 32-bit
 * Android, 168 in 64-bit), written by the CPU, made an EGL image of with no context, a texture of the test's own made of
 * that image and read through a framebuffer object (the CPU's pixels, rows in the buffer's order), cleared green by the
 * graphics processor and locked for reading (green); formats refused; one sent through a socket of the process and
 * received.
 */
static void test_hardware_buffers(void)
{
    typedef struct { u32 width, height, layers, format; u64 usage; u32 stride, rfu0; u64 rfu1; } desc_t;
    /* Android's ANativeWindowBuffer as ANGLE declares it (android_util.cpp). */
    typedef struct {
        i32 magic, version;
        void *reserved[4];
        void *inc_ref, *dec_ref;
        i32 width, height, stride, format, usage_deprecated;
        uintptr_t layer_count;
        void *reserved1;
        const void *handle;
        u64 usage;
        void *reserved_proc[8 - sizeof(u64) / sizeof(void *)];
    } anwb_t;
    typedef int (*alloc_fn)(const desc_t *, void **);
    typedef void (*ref_fn)(void *);
    typedef void (*describe_fn)(const void *, desc_t *);
    typedef int (*supported_fn)(const desc_t *);
    typedef int (*lock_fn)(void *, u64, i32, const void *, void **);
    typedef int (*unlock_fn)(void *, i32 *);
    typedef int (*send_fn)(const void *, int);
    typedef int (*recv_fn)(int, void **);
    typedef int (*socketpair_fn)(int, int, int, int *);
    typedef int (*close_fn)(int);
    alloc_fn allocate = (alloc_fn)mg_bionic_find("AHardwareBuffer_allocate");
    ref_fn release = (ref_fn)mg_bionic_find("AHardwareBuffer_release");
    describe_fn describe = (describe_fn)mg_bionic_find("AHardwareBuffer_describe");
    supported_fn supported = (supported_fn)mg_bionic_find("AHardwareBuffer_isSupported");
    lock_fn lock = (lock_fn)mg_bionic_find("AHardwareBuffer_lock");
    unlock_fn unlock = (unlock_fn)mg_bionic_find("AHardwareBuffer_unlock");
    send_fn send_handle = (send_fn)mg_bionic_find("AHardwareBuffer_sendHandleToUnixSocket");
    recv_fn recv_handle = (recv_fn)mg_bionic_find("AHardwareBuffer_recvHandleFromUnixSocket");
    socketpair_fn socketpair_ = (socketpair_fn)mg_bionic_find("socketpair");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    const char *(*query)(void *, int) = (const char *(*)(void *, int))mg_egl_resolve("eglQueryString");
    void *(*client_of)(const void *) = (void *(*)(const void *))mg_egl_resolve("eglGetNativeClientBufferANDROID");
    void *(*create_image)(void *, void *, unsigned, void *, const int *) =
        (void *(*)(void *, void *, unsigned, void *, const int *))mg_egl_resolve("eglCreateImageKHR");
    unsigned (*destroy_image)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyImageKHR");
    /* The test's own context and texture: the stand-in's own functions, as an app's GL would be its driver's. */
    void *(MG_GLAPI *create_ctx)(void *, void *, void *, const int *) = (void *(MG_GLAPI *)(void *, void *, void *, const int *))mg_gl_standin("eglCreateContext");
    unsigned (MG_GLAPI *make_current)(void *, void *, void *, void *) = (unsigned (MG_GLAPI *)(void *, void *, void *, void *))mg_gl_standin("eglMakeCurrent");
    unsigned (MG_GLAPI *destroy_ctx)(void *, void *) = (unsigned (MG_GLAPI *)(void *, void *))mg_gl_standin("eglDestroyContext");
    void (MG_GLAPI *gen_textures)(i32, u32 *) = (void (MG_GLAPI *)(i32, u32 *))mg_gl_standin("glGenTextures");
    void (MG_GLAPI *delete_textures)(i32, const u32 *) = (void (MG_GLAPI *)(i32, const u32 *))mg_gl_standin("glDeleteTextures");
    void (MG_GLAPI *bind_texture)(u32, u32) = (void (MG_GLAPI *)(u32, u32))mg_gl_standin("glBindTexture");
    void (MG_GLAPI *target_image)(u32, void *) = (void (MG_GLAPI *)(u32, void *))mg_gl_standin("glEGLImageTargetTexture2DOES");
    void (MG_GLAPI *gen_fbos)(i32, u32 *) = (void (MG_GLAPI *)(i32, u32 *))mg_gl_standin("glGenFramebuffers");
    void (MG_GLAPI *bind_fbo)(u32, u32) = (void (MG_GLAPI *)(u32, u32))mg_gl_standin("glBindFramebuffer");
    void (MG_GLAPI *fbo_texture)(u32, u32, u32, u32, i32) = (void (MG_GLAPI *)(u32, u32, u32, u32, i32))mg_gl_standin("glFramebufferTexture2D");
    void (MG_GLAPI *read_pixels)(i32, i32, i32, i32, u32, u32, void *) = (void (MG_GLAPI *)(i32, i32, i32, i32, u32, u32, void *))mg_gl_standin("glReadPixels");
    void (MG_GLAPI *clear_color)(float, float, float, float) = (void (MG_GLAPI *)(float, float, float, float))mg_gl_standin("glClearColor");
    void (MG_GLAPI *clear)(u32) = (void (MG_GLAPI *)(u32))mg_gl_standin("glClear");
    static const int es2[] = { 0x3098, 2, 0x3038 };
    static const int preserved[] = { 0x30D2, 1, 0x3038 };
    desc_t want = { 4, 2, 1, 1, 0x333, 0, 0, 0 }, got, fp16 = { 4, 2, 1, 0x16, 0x300, 0, 0, 0 };
    void *b = NULL, *again = NULL, *client, *image, *ctx, *d, *bad = (void *)1;
    u8 *px = NULL, read[32];
    const anwb_t *anwb;
    u32 tex = 0, fbo = 0;
    int i, sv[2] = { -1, -1 }, fence = 0;
    bool same = true, green = true;
    say("Hardware buffers and EGL images of them (AHardwareBuffer, EGL_ANDROID_image_native_buffer)");
    CHECK(allocate && release && describe && supported && lock && unlock && send_handle && recv_handle && client_of && create_image && destroy_image);
    if (!allocate || !release || !describe || !supported || !lock || !unlock || !send_handle || !recv_handle || !client_of || !create_image ||
        !destroy_image || !get_display || !query || !socketpair_ || !close_)
        return;
    d = get_display(NULL);
    CHECK(query(d, 0x3055) && strstr(query(d, 0x3055), "EGL_ANDROID_image_native_buffer") &&
          strstr(query(d, 0x3055), "EGL_ANDROID_get_native_client_buffer"));
    CHECK(supported(&want) == 1);
    CHECK(supported(&fp16) == 0);
    CHECK(allocate(&fp16, &bad) == -22 && !bad);
    CHECK(allocate(&want, &b) == 0 && b);
    if (!b) return;
    describe(b, &got);
    CHECK(got.width == 4 && got.height == 2 && got.layers == 1 && got.format == 1 && got.usage == 0x333 && got.stride == 4);
    /* Where ANGLE looks: the ANativeWindowBuffer at two pointers in, its magic, size, width, height, stride, format, layer count, usage. */
    anwb = (const anwb_t *)((const u8 *)b + 2 * sizeof(void *));
    CHECK_HEX((u32)anwb->magic, 0x5f626672);
    CHECK(anwb->version == (i32)sizeof(anwb_t) && sizeof(anwb_t) == (sizeof(void *) == 8 ? 168 : 96));
    CHECK(anwb->width == 4);
    CHECK(anwb->height == 2);
    CHECK(anwb->stride == 4);
    CHECK(anwb->format == 1);
    CHECK(anwb->layer_count == 1);
    CHECK_HEX((u32)anwb->usage, 0x333);
    /* The CPU writes: pixel i is (i * 30, 255 - i * 30, i, 255). */
    CHECK(lock(b, 0x30, -1, NULL, (void **)&px) == 0 && px);
    if (!px) return;
    for (i = 0; i < 8; i++) {
        px[i * 4] = (u8)(i * 30);
        px[i * 4 + 1] = (u8)(255 - i * 30);
        px[i * 4 + 2] = (u8)i;
        px[i * 4 + 3] = 255;
    }
    CHECK(unlock(b, &fence) == 0 && fence == -1);
    client = client_of(b);
    CHECK(client == (void *)anwb);
    image = create_image(d, NULL, 0x3140, client, preserved);
    mg_gl_standin_stats storage;
    mg_gl_standin_stats_get(&storage);
    CHECK(storage.storage_levels == 1);
    CHECK(image != NULL);
    CHECK(create_image(d, NULL, 0x3140, (void *)read, preserved) == NULL);
    if (!image) {
        release(b);
        return;
    }
    /* A texture of the test's own made of the image, read through a framebuffer object: what the CPU wrote. */
    ctx = create_ctx(d, NULL, NULL, es2);
    CHECK(ctx && make_current(d, NULL, NULL, ctx));
    gen_textures(1, &tex);
    bind_texture(0x0DE1, tex);
    target_image(0x0DE1, image);
    gen_fbos(1, &fbo);
    bind_fbo(0x8D40, fbo);
    fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
    memset(read, 0, sizeof(read));
    read_pixels(0, 0, 4, 2, 0x1908, 0x1401, read);
    for (i = 0; i < 32; i++)
        if (read[i] != px[i]) same = false;
    CHECK(same);
    /* The graphics processor draws into it; a lock for reading sees that. */
    clear_color(0, 1, 0, 1);
    clear(0x4000);
    CHECK(lock(b, 0x3, -1, NULL, (void **)&px) == 0 && px);
    for (i = 0; px && i < 8; i++)
        if (px[i * 4] != 0 || px[i * 4 + 1] != 255 || px[i * 4 + 2] != 0 || px[i * 4 + 3] != 255) green = false;
    CHECK(green);
    CHECK(unlock(b, NULL) == 0);
    say("  4x2 R8G8B8A8: written %s, drawn into %s", same ? "and read through an EGL image" : "and NOT read back", green ? "and read by the CPU" : "and NOT read back");
    bind_fbo(0x8D40, 0);
    delete_textures(1, &tex);
    make_current(d, NULL, NULL, NULL);
    destroy_ctx(d, ctx);
    CHECK(destroy_image(d, image));
    /* Through a socket of the process: the same buffer, with a reference for the receiver. */
    CHECK(socketpair_(1, 1, 0, sv) == 0);
    CHECK(send_handle(b, sv[0]) == 0);
    CHECK(recv_handle(sv[1], &again) == 0 && again == b);
    close_(sv[0]);
    close_(sv[1]);
    if (again) release(again);
    release(b);
    CHECK(mg_bionic_find("AHardwareBuffer_getId") != NULL);
}

/*
 * An EGL image of a hardware buffer holds the buffer (mg_egl.c, "hardware buffers"), as Android's EGL holds the GraphicBuffer:
 * the app lets go of the buffer while an image of it lives, as Chrome 158 does, and the buffer and its texture stay until the
 * image is destroyed. Over the stand-in playing ANGLE where Direct3D has no room for the copy of an image's source
 * (mg_gl_standin_set_angle_images): the buffer's texture deleted while the image lived would fail that copy and leave the
 * image's source freed (orphans_failed), where Chrome ended in eglDestroyImageKHR on the HP Elite x3 (0.1.0.792). And the
 * other order, the image destroyed first, ends the buffer at its release as before.
 */
static void test_buffer_images_hold(void)
{
    typedef struct { u32 width, height, layers, format; u64 usage; u32 stride, rfu0; u64 rfu1; } desc_t;
    typedef int (*alloc_fn)(const desc_t *, void **);
    typedef void (*ref_fn)(void *);
    typedef int (*lock_fn)(void *, u64, i32, const void *, void **);
    typedef int (*unlock_fn)(void *, i32 *);
    alloc_fn allocate = (alloc_fn)mg_bionic_find("AHardwareBuffer_allocate");
    ref_fn release = (ref_fn)mg_bionic_find("AHardwareBuffer_release");
    lock_fn lock = (lock_fn)mg_bionic_find("AHardwareBuffer_lock");
    unlock_fn unlock = (unlock_fn)mg_bionic_find("AHardwareBuffer_unlock");
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    void *(*client_of)(const void *) = (void *(*)(const void *))mg_egl_resolve("eglGetNativeClientBufferANDROID");
    void *(*create_image)(void *, void *, unsigned, void *, const int *) =
        (void *(*)(void *, void *, unsigned, void *, const int *))mg_egl_resolve("eglCreateImageKHR");
    unsigned (*destroy_image)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyImageKHR");
    static const int preserved[] = { 0x30D2, 1, 0x3038 };
    desc_t want = { 64, 32, 1, 1, 0x333, 0, 0, 0 };
    mg_gl_standin_stats before, after;
    void *b = NULL, *d, *image;
    u8 *px = NULL;
    int images;
    bool held, gone;
    say("An EGL image of a hardware buffer holds the buffer, as Android's: the buffer released while the image lives stays until it is destroyed");
    CHECK(allocate && release && lock && unlock && get_display && client_of && create_image && destroy_image);
    if (!allocate || !release || !lock || !unlock || !get_display || !client_of || !create_image || !destroy_image) return;
    d = get_display(NULL);
    mg_gl_standin_set_angle_images(true, false);
    mg_gl_standin_stats_get(&before);
    images = mg_egl_buffer_images();
    /* Chrome's order: the buffer let go of while an image of it lives, the image destroyed after. */
    CHECK(allocate(&want, &b) == 0 && b);
    if (!b) goto out;
    CHECK(lock(b, 0x30, -1, NULL, (void **)&px) == 0 && px);
    if (px) memset(px, 0x5A, 64 * 32 * 4);
    CHECK(unlock(b, NULL) == 0);
    image = create_image(d, NULL, 0x3140, client_of(b), preserved);
    CHECK(image != NULL && mg_egl_buffer_images() == images + 1);
    release(b);
    held = mg_ahb_of(b) != NULL;
    mg_gl_standin_stats_get(&after);
    CHECK(held);
    CHECK(after.orphans_failed == before.orphans_failed);
    if (image) CHECK(destroy_image(d, image));
    gone = mg_ahb_of(b) == NULL;
    mg_gl_standin_stats_get(&after);
    CHECK(gone && mg_egl_buffer_images() == images);
    CHECK(after.orphans_failed == before.orphans_failed);
    say("  64x32: released while its image lived, the buffer %s; the image destroyed, the buffer %s; copies failed %d",
        held ? "held by the image" : "NOT held by the image", gone ? "ended" : "NOT ended", after.orphans_failed - before.orphans_failed);
    /* The other order: the image destroyed first, the buffer ended at its release. */
    b = NULL;
    CHECK(allocate(&want, &b) == 0 && b);
    if (!b) goto out;
    image = create_image(d, NULL, 0x3140, client_of(b), preserved);
    CHECK(image && destroy_image(d, image));
    CHECK(mg_ahb_of(b) != NULL);
    release(b);
    CHECK(mg_ahb_of(b) == NULL && mg_egl_buffer_images() == images);
    mg_gl_standin_stats_get(&after);
    CHECK(after.orphans_failed == before.orphans_failed);
out:
    mg_gl_standin_set_angle_images(false, false);
}

/*
 * EGL images of block-compressed textures (mg_egl.c, "images of textures ANGLE cannot copy"), as Chrome 158 makes one of a
 * tab's thumbnail, through the core's EGL and OpenGL ES, over the stand-in, which plays ANGLE over Direct3D there: deleting
 * such a texture while an image of it lives fails ANGLE's copy of it for the image (an error, and orphans_failed: the image
 * left with its source freed, where Chrome ended in eglDestroyImageKHR, package 775), and a target of such an image is made
 * and fails. In a context of no surface: an S3TC texture, an EGL image of it made with the context current, kept by the core;
 * a target of it refused (GL_INVALID_VALUE); the texture deleted with no error and nothing failed, still a texture to the
 * stand-in, as the core keeps it for the image; the image destroyed, and the texture deleted then. An image destroyed with
 * no context current: its texture deleted at the next make-current of its context. An RGBA8 texture's image is kept as well,
 * and a target of it made (test_texture_images_kept has more of it).
 */
static void test_compressed_images(void)
{
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef void *(*image_fn)(void *, void *, unsigned, void *, const int *);
    typedef void (*names_fn)(i32, u32 *);
    typedef void (*del_fn)(i32, const u32 *);
    typedef void (*bind_fn)(u32, u32);
    typedef void (*compressed_fn)(u32, i32, u32, i32, i32, i32, i32, const void *);
    typedef void (*tex_image_fn)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
    typedef u8 (*is_fn)(u32);
    typedef u32 (*error_fn)(void);
    typedef void (*target_fn)(u32, void *);
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    destroy_fn destroy_ctx = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    image_fn create_image = (image_fn)mg_egl_resolve("eglCreateImageKHR");
    destroy_fn destroy_image = (destroy_fn)mg_egl_resolve("eglDestroyImageKHR");
    names_fn gen = (names_fn)mg_egl_resolve("glGenTextures");
    del_fn del = (del_fn)mg_egl_resolve("glDeleteTextures");
    bind_fn bind = (bind_fn)mg_egl_resolve("glBindTexture");
    compressed_fn compressed = (compressed_fn)mg_egl_resolve("glCompressedTexImage2D");
    tex_image_fn tex_image = (tex_image_fn)mg_egl_resolve("glTexImage2D");
    is_fn is_texture = (is_fn)mg_egl_resolve("glIsTexture");
    error_fn get_error = (error_fn)mg_egl_resolve("glGetError");
    target_fn target = (target_fn)mg_egl_resolve("glEGLImageTargetTexture2DOES");
    static const int es2[] = { 0x3098, 2, 0x3038 }, preserved[] = { 0x30D2, 1, 0x3038 };
    static const u8 blocks[32] = { 1, 2, 3, 4, 5, 6, 7, 8 }, rgba[64] = { 9 };
    mg_gl_standin_stats before, after;
    void *d, *ctx, *image;
    u32 tex = 0, tex2 = 0, e, e_target;
    int major = 0, minor = 0, later = -1, kept;
    bool alive, gone;
    say("EGL images of block-compressed textures (a tab's thumbnail in Chrome): the texture deleted once the image is");
    CHECK(get_display && initialize && create && make && destroy_ctx && create_image && destroy_image && gen && del && bind && compressed && tex_image &&
          is_texture && get_error && target);
    if (!get_display || !initialize || !create || !make || !destroy_ctx || !create_image || !destroy_image || !gen || !del || !bind || !compressed ||
        !tex_image || !is_texture || !get_error || !target)
        return;
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    ctx = create(d, NULL, NULL, es2);
    CHECK(ctx && make(d, NULL, NULL, ctx));
    if (!ctx) return;
    while (get_error()) {}
    mg_gl_standin_stats_get(&before);
    /* Chrome's order: the texture deleted while the image lives, the image destroyed after. */
    gen(1, &tex);
    bind(0x0DE1, tex);
    compressed(0x0DE1, 0, 0x83F0 /* GL_COMPRESSED_RGB_S3TC_DXT1_EXT */, 8, 8, 0, (i32)sizeof(blocks), blocks);
    image = create_image(d, ctx, 0x30B1, (void *)(mg_addr)tex, preserved);
    kept = mg_egl_sources_count(&later);
    CHECK(image && kept == 1 && later == 0);
    gen(1, &tex2);
    bind(0x0DE1, tex2);
    target(0x0DE1, image);
    e_target = get_error();
    CHECK_HEX(e_target, 0x0501);
    del(1, &tex2);
    bind(0x0DE1, tex);
    del(1, &tex);
    e = get_error();
    alive = is_texture(tex) != 0;
    mg_gl_standin_stats_get(&after);
    CHECK_HEX(e, 0);
    CHECK(after.orphans_failed == before.orphans_failed);
    CHECK(alive);
    CHECK(image && destroy_image(d, image));
    gone = !is_texture(tex);
    kept = mg_egl_sources_count(&later);
    CHECK(gone && kept == 0 && later == 0);
    say("  an S3TC texture's image: a target of it 0x%x, the texture deleted while it lives 0x%x (%s), the image destroyed: the texture %s",
        (unsigned)e_target, (unsigned)e, alive ? "kept for it" : "NOT kept for it", gone ? "deleted" : "NOT deleted");
    /* The image destroyed with no context current: its texture deleted at the next make-current of its context. */
    gen(1, &tex);
    bind(0x0DE1, tex);
    compressed(0x0DE1, 0, 0x83F0, 8, 8, 0, (i32)sizeof(blocks), blocks);
    image = create_image(d, ctx, 0x30B1, (void *)(mg_addr)tex, preserved);
    del(1, &tex);
    make(d, NULL, NULL, NULL);
    CHECK(image && destroy_image(d, image));
    kept = mg_egl_sources_count(&later);
    CHECK(kept == 0 && later == 1);
    CHECK(make(d, NULL, NULL, ctx));
    kept = mg_egl_sources_count(&later);
    CHECK(later == 0 && !is_texture(tex));
    /* An RGBA8 texture's image: kept as well, and a target of it made; the texture deleted once the image is. */
    gen(1, &tex);
    bind(0x0DE1, tex);
    tex_image(0x0DE1, 0, 0x1908, 4, 4, 0, 0x1908, 0x1401, rgba);
    image = create_image(d, ctx, 0x30B1, (void *)(mg_addr)tex, preserved);
    kept = mg_egl_sources_count(&later);
    CHECK(image && kept == 1);
    gen(1, &tex2);
    bind(0x0DE1, tex2);
    target(0x0DE1, image);
    CHECK_HEX(get_error(), 0);
    del(1, &tex2);
    del(1, &tex);
    CHECK(is_texture(tex) && get_error() == 0);
    if (image) destroy_image(d, image);
    CHECK(!is_texture(tex) && mg_egl_sources_count(&later) == 0 && later == 0);
    mg_gl_standin_stats_get(&after);
    CHECK(after.orphans_failed == before.orphans_failed);
    make(d, NULL, NULL, NULL);
    destroy_ctx(d, ctx);
}

/*
 * Every texture an EGL image is made of is kept for the image (mg_egl.c, "images of textures ANGLE cannot copy"), over the
 * stand-in playing ANGLE where Direct3D has no room for its copy of an image's source, and with share groups whose last
 * context takes their textures (mg_gl_standin_set_angle_images): either way of the texture's going would fail that copy
 * and leave the image's source freed (orphans_failed), as Chrome 158's did on the HP Elite x3 (0.1.0.792) before it ended in
 * eglDestroyImageKHR. An RGBA8 texture's image, a target of it made in a context of another share group (Chrome's display
 * compositor's), the texture deleted while the image lives -- kept, unbound from its unit and its framebuffer -- and then
 * the image destroyed, the texture with it. And the last context of a texture's group destroyed while an image of it lives,
 * as Chrome destroys a context it has lost: kept, and destroyed with the image, the texture then gone with it.
 */
static void test_texture_images_kept(void)
{
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef void *(*image_fn)(void *, void *, unsigned, void *, const int *);
    typedef void (*names_fn)(i32, u32 *);
    typedef void (*del_fn)(i32, const u32 *);
    typedef void (*bind_fn)(u32, u32);
    typedef void (*tex_image_fn)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
    typedef u8 (*is_fn)(u32);
    typedef u32 (*error_fn)(void);
    typedef void (*target_fn)(u32, void *);
    typedef void (*fbo_texture_fn)(u32, u32, u32, u32, i32);
    typedef void (*get_fn)(u32, i32 *);
    typedef void (*attachment_fn)(u32, u32, u32, i32 *);
    attachment_fn attachment = (attachment_fn)mg_egl_resolve("glGetFramebufferAttachmentParameteriv");
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    destroy_fn destroy_ctx = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    image_fn create_image = (image_fn)mg_egl_resolve("eglCreateImageKHR");
    destroy_fn destroy_image = (destroy_fn)mg_egl_resolve("eglDestroyImageKHR");
    names_fn gen = (names_fn)mg_egl_resolve("glGenTextures");
    names_fn gen_fbos = (names_fn)mg_egl_resolve("glGenFramebuffers");
    del_fn del = (del_fn)mg_egl_resolve("glDeleteTextures");
    del_fn del_fbos = (del_fn)mg_egl_resolve("glDeleteFramebuffers");
    bind_fn bind = (bind_fn)mg_egl_resolve("glBindTexture");
    bind_fn bind_fbo = (bind_fn)mg_egl_resolve("glBindFramebuffer");
    fbo_texture_fn fbo_texture = (fbo_texture_fn)mg_egl_resolve("glFramebufferTexture2D");
    get_fn get = (get_fn)mg_egl_resolve("glGetIntegerv");
    tex_image_fn tex_image = (tex_image_fn)mg_egl_resolve("glTexImage2D");
    is_fn is_texture = (is_fn)mg_egl_resolve("glIsTexture");
    error_fn get_error = (error_fn)mg_egl_resolve("glGetError");
    target_fn target = (target_fn)mg_egl_resolve("glEGLImageTargetTexture2DOES");
    static const int es2[] = { 0x3098, 2, 0x3038 }, preserved[] = { 0x30D2, 1, 0x3038 };
    static const u8 rgba[64] = { 9 };
    mg_gl_standin_stats before, after;
    void *d, *ctx, *other, *lost, *image;
    u32 tex = 0, tex2 = 0, fbo = 0, e;
    int major = 0, minor = 0, later = -1, kept, alive0;
    i32 bound = -1, attached = -1;
    bool alive, gone, held, ended;
    say("EGL images of any texture: the texture kept for the image, and the last context of its textures with it (Chrome's lost contexts)");
    CHECK(get_display && initialize && create && make && destroy_ctx && create_image && destroy_image && gen && gen_fbos && del && del_fbos &&
          bind && bind_fbo && fbo_texture && get && tex_image && is_texture && get_error && target && attachment);
    if (!get_display || !initialize || !create || !make || !destroy_ctx || !create_image || !destroy_image || !gen || !gen_fbos || !del ||
        !del_fbos || !bind || !bind_fbo || !fbo_texture || !get || !tex_image || !is_texture || !get_error || !target || !attachment)
        return;
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    mg_gl_standin_set_angle_images(true, true);
    ctx = create(d, NULL, NULL, es2);
    other = create(d, NULL, NULL, es2);
    CHECK(ctx && other && make(d, NULL, NULL, ctx));
    if (!ctx || !other) goto out;
    while (get_error()) {}
    mg_gl_standin_stats_get(&before);
    /* An RGBA8 texture, drawn into through a framebuffer of the app's, and an image of it. */
    gen(1, &tex);
    bind(0x0DE1, tex);
    tex_image(0x0DE1, 0, 0x1908, 4, 4, 0, 0x1908, 0x1401, rgba);
    gen_fbos(1, &fbo);
    bind_fbo(0x8D40, fbo);
    fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
    image = create_image(d, ctx, 0x30B1, (void *)(mg_addr)tex, preserved);
    kept = mg_egl_sources_count(&later);
    CHECK(image && kept == 1 && later == 0);
    if (!image) goto out;
    /* A texture of the image's in a context of another share group: made, no error. */
    CHECK(make(d, NULL, NULL, other));
    gen(1, &tex2);
    bind(0x0DE1, tex2);
    target(0x0DE1, image);
    e = get_error();
    CHECK_HEX(e, 0);
    CHECK(make(d, NULL, NULL, ctx));
    /* The texture deleted while the image lives: kept, unbound, nothing copied. */
    del(1, &tex);
    e = get_error();
    alive = is_texture(tex) != 0;
    get(0x8069, &bound);
    attachment(0x8D40, 0x8CE0, 0x8CD1, &attached);
    mg_gl_standin_stats_get(&after);
    CHECK_HEX(e, 0);
    CHECK(alive && bound == 0 && attached == 0);
    CHECK(after.orphans_failed == before.orphans_failed);
    /* The target's context lets go of it, and the image is destroyed: the texture goes then. */
    CHECK(make(d, NULL, NULL, other));
    del(1, &tex2);
    CHECK(make(d, NULL, NULL, ctx));
    CHECK(destroy_image(d, image));
    gone = !is_texture(tex);
    kept = mg_egl_sources_count(&later);
    CHECK(gone && kept == 0 && later == 0);
    bind_fbo(0x8D40, 0);
    del_fbos(1, &fbo);
    say("  an RGBA8 texture's image: a target of it in another share group 0x%x, the texture deleted while it lives %s (bound %d, attached %d), "
        "the image destroyed: the texture %s", (unsigned)e, alive ? "kept for it" : "NOT kept for it", (int)bound, (int)attached,
        gone ? "deleted" : "NOT deleted");
    /* The last context of a texture's share group destroyed while an image of it lives, as Chrome destroys a lost one. */
    lost = create(d, NULL, NULL, es2);
    CHECK(lost && make(d, NULL, NULL, lost));
    if (!lost) goto out;
    gen(1, &tex);
    bind(0x0DE1, tex);
    tex_image(0x0DE1, 0, 0x1908, 4, 4, 0, 0x1908, 0x1401, rgba);
    image = create_image(d, lost, 0x30B1, (void *)(mg_addr)tex, preserved);
    CHECK(image != NULL);
    CHECK(make(d, NULL, NULL, other));
    mg_gl_standin_stats_get(&before);
    alive0 = before.contexts_alive;
    CHECK(destroy_ctx(d, lost));
    mg_gl_standin_stats_get(&after);
    held = mg_egl_contexts_held() == 1 && after.contexts_alive == alive0;
    CHECK(held);
    CHECK(after.orphans_failed == before.orphans_failed);
    if (image) CHECK(destroy_image(d, image));
    mg_gl_standin_stats_get(&after);
    ended = mg_egl_contexts_held() == 0 && after.contexts_alive == alive0 - 1;
    CHECK(ended);
    CHECK(after.orphans_failed == before.orphans_failed);
    CHECK(mg_egl_sources_count(&later) == 0 && later == 0);
    say("  the last context of a texture's share group destroyed while an image of it lives: %s; the image destroyed: the context %s; copies failed %d",
        held ? "kept" : "NOT kept", ended ? "destroyed with it" : "NOT destroyed", after.orphans_failed - before.orphans_failed);
out:
    make(d, NULL, NULL, NULL);
    if (ctx) destroy_ctx(d, ctx);
    if (other) destroy_ctx(d, other);
    mg_gl_standin_set_angle_images(false, false);
}

/*
 * The stand-in's textures of one and two bytes a pixel (GL_ALPHA, GL_LUMINANCE, GL_LUMINANCE_ALPHA), read through a
 * framebuffer object as OpenGL samples them: alpha alone over black, luminance as grey, rows as the unpack alignment lays
 * them out. (It took every format but RGBA for three bytes a pixel and read past the end of what it was given: LocalSend's
 * Flutter engine, Impeller on OpenGL ES 2, faulted in it giving its glyph atlas, 4096x1024 of GL_ALPHA.)
 */
static void test_texture_formats(void)
{
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    void *(MG_GLAPI *create_ctx)(void *, void *, void *, const int *) = (void *(MG_GLAPI *)(void *, void *, void *, const int *))mg_gl_standin("eglCreateContext");
    unsigned (MG_GLAPI *make_current)(void *, void *, void *, void *) = (unsigned (MG_GLAPI *)(void *, void *, void *, void *))mg_gl_standin("eglMakeCurrent");
    unsigned (MG_GLAPI *destroy_ctx)(void *, void *) = (unsigned (MG_GLAPI *)(void *, void *))mg_gl_standin("eglDestroyContext");
    void (MG_GLAPI *gen_textures)(i32, u32 *) = (void (MG_GLAPI *)(i32, u32 *))mg_gl_standin("glGenTextures");
    void (MG_GLAPI *delete_textures)(i32, const u32 *) = (void (MG_GLAPI *)(i32, const u32 *))mg_gl_standin("glDeleteTextures");
    void (MG_GLAPI *bind_texture)(u32, u32) = (void (MG_GLAPI *)(u32, u32))mg_gl_standin("glBindTexture");
    void (MG_GLAPI *tex_image)(u32, i32, i32, i32, i32, i32, u32, u32, const void *) =
        (void (MG_GLAPI *)(u32, i32, i32, i32, i32, i32, u32, u32, const void *))mg_gl_standin("glTexImage2D");
    void (MG_GLAPI *tex_sub_image)(u32, i32, i32, i32, i32, i32, u32, u32, const void *) =
        (void (MG_GLAPI *)(u32, i32, i32, i32, i32, i32, u32, u32, const void *))mg_gl_standin("glTexSubImage2D");
    void (MG_GLAPI *pixel_store)(u32, i32) = (void (MG_GLAPI *)(u32, i32))mg_gl_standin("glPixelStorei");
    void (MG_GLAPI *gen_fbos)(i32, u32 *) = (void (MG_GLAPI *)(i32, u32 *))mg_gl_standin("glGenFramebuffers");
    void (MG_GLAPI *bind_fbo)(u32, u32) = (void (MG_GLAPI *)(u32, u32))mg_gl_standin("glBindFramebuffer");
    void (MG_GLAPI *fbo_texture)(u32, u32, u32, u32, i32) = (void (MG_GLAPI *)(u32, u32, u32, u32, i32))mg_gl_standin("glFramebufferTexture2D");
    void (MG_GLAPI *read_pixels)(i32, i32, i32, i32, u32, u32, void *) = (void (MG_GLAPI *)(i32, i32, i32, i32, u32, u32, void *))mg_gl_standin("glReadPixels");
    static const int es2[] = { 0x3098, 2, 0x3038 };
    /* Three pixels of luminance and alpha a row, six bytes, each row filled to eight by the unpack alignment of 4. */
    static const u8 la[16] = { 10, 11, 20, 21, 30, 31, 0, 0, 40, 41, 50, 51, 60, 61, 0, 0 };
    static const u8 grey[2] = { 77, 88 };
    u8 *alpha = (u8 *)malloc(16), read[64];
    void *d, *ctx;
    u32 tex = 0, fbo = 0;
    int i;
    bool a_ok = true, la_ok = true, l_ok;
    say("EGL: the stand-in's textures of one and two bytes a pixel, read through a framebuffer object");
    CHECK(get_display && create_ctx && make_current && destroy_ctx && tex_image && tex_sub_image && pixel_store && read_pixels && alpha);
    if (!get_display || !create_ctx || !make_current || !destroy_ctx || !tex_image || !tex_sub_image || !pixel_store || !read_pixels || !alpha) {
        free(alpha);
        return;
    }
    d = get_display(NULL);
    ctx = create_ctx(d, NULL, NULL, es2);
    CHECK(ctx && make_current(d, NULL, NULL, ctx));
    if (!ctx) {
        free(alpha);
        return;
    }
    for (i = 0; i < 16; i++) alpha[i] = (u8)(i * 10 + 5);
    gen_textures(1, &tex);
    bind_texture(0x0DE1, tex);
    /* 8x2 of GL_ALPHA, sixteen bytes and no more. */
    pixel_store(0x0CF5, 1);
    tex_image(0x0DE1, 0, 0x1906, 8, 2, 0, 0x1906, 0x1401, alpha);
    gen_fbos(1, &fbo);
    bind_fbo(0x8D40, fbo);
    fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
    memset(read, 0xee, sizeof(read));
    read_pixels(0, 0, 8, 2, 0x1908, 0x1401, read);
    for (i = 0; i < 16; i++)
        if (read[i * 4] != 0 || read[i * 4 + 1] != 0 || read[i * 4 + 2] != 0 || read[i * 4 + 3] != alpha[i]) a_ok = false;
    CHECK(a_ok);
    /* 3x2 of GL_LUMINANCE_ALPHA at 5,0, and 2x1 of GL_LUMINANCE at 0,1. */
    pixel_store(0x0CF5, 4);
    tex_sub_image(0x0DE1, 0, 5, 0, 3, 2, 0x190A, 0x1401, la);
    pixel_store(0x0CF5, 1);
    tex_sub_image(0x0DE1, 0, 0, 1, 2, 1, 0x1909, 0x1401, grey);
    pixel_store(0x0CF5, 4);
    memset(read, 0xee, sizeof(read));
    read_pixels(0, 0, 8, 2, 0x1908, 0x1401, read);
    for (i = 0; i < 6; i++) {
        const u8 *p = read + ((i / 3) * 8 + 5 + i % 3) * 4, *in = la + (i / 3) * 8 + (i % 3) * 2;
        if (p[0] != in[0] || p[1] != in[0] || p[2] != in[0] || p[3] != in[1]) la_ok = false;
    }
    CHECK(la_ok);
    l_ok = read[8 * 4] == 77 && read[8 * 4 + 1] == 77 && read[8 * 4 + 2] == 77 && read[8 * 4 + 3] == 255 && read[9 * 4] == 88 && read[9 * 4 + 3] == 255;
    CHECK(l_ok);
    /* What neither touched is the alpha still. */
    CHECK(read[10 * 4] == 0 && read[10 * 4 + 3] == alpha[10] && read[4 * 4 + 3] == alpha[4]);
    say("  8x2 of GL_ALPHA %s, 3x2 of GL_LUMINANCE_ALPHA in rows of eight bytes %s, 2x1 of GL_LUMINANCE %s", a_ok ? "read back" : "NOT read back",
        la_ok ? "read back" : "NOT read back", l_ok ? "read back" : "NOT read back");
    bind_fbo(0x8D40, 0);
    delete_textures(1, &tex);
    make_current(d, NULL, NULL, NULL);
    destroy_ctx(d, ctx);
    free(alpha);
}

/* An ASTC void-extent block: one colour, its 16-bit channels each the byte twice. */
static void astc_one_colour(u8 b[16], u8 r, u8 g, u8 bl, u8 a)
{
    static const u8 head[8] = { 0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    memcpy(b, head, 8);
    b[8] = b[9] = r;
    b[10] = b[11] = g;
    b[12] = b[13] = bl;
    b[14] = b[15] = a;
}

/*
 * ASTC and ETC1 packed as DXT5 and BC1 a strip at a time (mg_gltex_dec_packed, which spares a 32-bit process short of
 * addresses the whole level's RGBA8): for footprints of every block height and levels of sizes that are and are not
 * whole blocks, from blocks of random bits (whatever they decode to, error blocks among them) and of one colour each,
 * every packed block as the whole level decoded with mg_astc_image or ETC1's decoding and packed with mg_gltex_dxt5 or
 * mg_gltex_bc1 gives it, and the level said opaque exactly where every pixel is.
 */
static void test_dec_packed(void)
{
    static const struct { u32 internal, w, h; } k_levels[] = {
        { 0x93B4, 1024, 1024 }, { 0x93B0, 4, 4 }, { 0x93B1, 23, 17 }, { 0x93B2, 512, 512 }, { 0x93B2, 17, 9 }, { 0x93B3, 31, 33 },
        { 0x93B5, 40, 21 }, { 0x93B6, 64, 37 }, { 0x93B7, 64, 64 }, { 0x93B8, 50, 11 }, { 0x93B9, 100, 37 }, { 0x93BA, 100, 37 },
        { 0x93BB, 30, 30 }, { 0x93BC, 30, 30 }, { 0x93BD, 1, 1 }, { 0x93B4, 2, 2 }, { 0x93D4, 36, 18 }, { 0x8D64, 36, 20 }, { 0x8D64, 2, 2 },
        { 0x8D64, 256, 64 },
    };
    size_t i;
    u32 seed = 12345;
    say("textures: ASTC and ETC1 packed as DXT5 and BC1 a strip at a time, as the whole level decoded and packed gives them");
    for (i = 0; i < MG_COUNT(k_levels); i++) {
        u32 internal = k_levels[i].internal, w = k_levels[i].w, h = k_levels[i].h, bw = 4, bh = 4, kind;
        bool astc = internal != 0x8D64;
        size_t in_size, px = (size_t)w * h * 4, dxt = mg_gltex_dxt5_size(w, h), n;
        u8 *in, *rgba, *whole, *strips;
        if (astc) mg_astc_footprint(internal, &bw, &bh);
        in_size = astc ? (size_t)((w + bw - 1) / bw) * ((h + bh - 1) / bh) * 16 : (size_t)((w + 3) / 4) * ((h + 3) / 4) * 8;
        in = (u8 *)malloc(in_size);
        rgba = (u8 *)malloc(px);
        whole = (u8 *)malloc(dxt);
        strips = (u8 *)malloc(dxt);
        CHECK(in && rgba && whole && strips);
        if (!in || !rgba || !whole || !strips) {
            free(in);
            free(rgba);
            free(whole);
            free(strips);
            return;
        }
        /* Random blocks, then (ASTC) blocks of one colour each, opaque or not. */
        for (kind = 0; kind < (astc ? 3u : 1u); kind++) {
            bool opaque_whole = true, opaque = false, all;
            for (n = 0; n < in_size; n++) {
                seed = seed * 1103515245u + 12345u;
                in[n] = (u8)(seed >> 16);
            }
            if (kind)
                for (n = 0; n + 16 <= in_size; n += 16) {
                    astc_one_colour(in + n, in[n + 3], in[n + 5], in[n + 7], kind == 1 ? 255 : (u8)(in[n + 9] | 1));
                }
            if (astc) mg_astc_image(internal, in, w, h, rgba, (size_t)w * 4);
            else {
                /* ETC1 decoded block by block, as the layer's whole-level path does. */
                u32 bx, by, x, y;
                u8 blk[16][4];
                for (by = 0; by < (h + 3) / 4; by++)
                    for (bx = 0; bx < (w + 3) / 4; bx++) {
                        mg_gltex_etc_decode(0x8D64, in + ((size_t)by * ((w + 3) / 4) + bx) * 8, blk);
                        for (y = 0; y < 4 && by * 4 + y < h; y++)
                            for (x = 0; x < 4 && bx * 4 + x < w; x++) memcpy(rgba + ((size_t)(by * 4 + y) * w + bx * 4 + x) * 4, blk[y * 4 + x], 4);
                    }
            }
            for (n = 0; n < (size_t)w * h; n++)
                if (rgba[n * 4 + 3] != 255) opaque_whole = false;
            mg_gltex_dxt5(rgba, w, h, (size_t)w * 4, whole);
            memset(strips, 0xA5, dxt);
            all = mg_gltex_dec_packed(internal, in, w, h, strips, false, &opaque);
            CHECK(all);
            if (memcmp(whole, strips, dxt) || opaque != opaque_whole) {
                say("  0x%x %ux%u (%s): DXT5 a strip at a time differs from the whole level's, or its opacity (%d, %d)", (unsigned)internal, (unsigned)w,
                    (unsigned)h, kind ? "blocks of one colour" : "random blocks", (int)opaque, (int)opaque_whole);
                CHECK(false);
            }
            mg_gltex_bc1(rgba, w, h, (size_t)w * 4, whole);
            memset(strips, 0x5A, dxt);
            CHECK(mg_gltex_dec_packed(internal, in, w, h, strips, true, NULL));
            if (memcmp(whole, strips, dxt / 2)) {
                say("  0x%x %ux%u (%s): BC1 a strip at a time differs from the whole level's", (unsigned)internal, (unsigned)w, (unsigned)h,
                    kind ? "blocks of one colour" : "random blocks");
                CHECK(false);
            }
        }
        free(in);
        free(rgba);
        free(whole);
        free(strips);
    }
    say("  %u levels compared", (unsigned)MG_COUNT(k_levels));
}

/*
 * ASTC as an app uploads it, through the functions a guest is given (mg_egl_resolve) on the stand-in for OpenGL ES, which
 * has no ASTC and no DXT: the app told GL_KHR_texture_compression_astc_ldr beside the stand-in's own extensions, and the
 * ASTC formats among the compressed ones; a level of 2x2 blocks in each of six footprints (4x4, 5x4, 6x6, 8x8, 10x5,
 * 12x12), each block of its own colour, and an sRGB one; a level of 6x6 blocks that is not whole blocks (9x7); a block of
 * luminance whose sixteen weights make sixteen shades; a block replaced by glCompressedTexSubImage2D. Each read back through
 * a framebuffer object, every pixel the colour of its block, with no GL error: decoded by the core (mg_astc.c) and given to
 * the stand-in as RGBA8 (mg_gltex.c).
 */
static void test_astc_textures(void)
{
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef void (*names_fn)(i32, u32 *);
    typedef void (*del_fn)(i32, const u32 *);
    typedef void (*bind_fn)(u32, u32);
    typedef void (*compressed_fn)(u32, i32, u32, i32, i32, i32, i32, const void *);
    typedef void (*sub_fn)(u32, i32, i32, i32, i32, i32, u32, i32, const void *);
    typedef const u8 *(*string_fn)(u32);
    typedef void (*integerv_fn)(u32, i32 *);
    typedef u32 (*error_fn)(void);
    typedef void (*fbo_texture_fn)(u32, u32, u32, u32, i32);
    typedef void (*read_fn)(i32, i32, i32, i32, u32, u32, void *);
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    destroy_fn destroy_ctx = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    names_fn gen = (names_fn)mg_egl_resolve("glGenTextures");
    del_fn del = (del_fn)mg_egl_resolve("glDeleteTextures");
    bind_fn bind = (bind_fn)mg_egl_resolve("glBindTexture");
    compressed_fn compressed = (compressed_fn)mg_egl_resolve("glCompressedTexImage2D");
    sub_fn sub = (sub_fn)mg_egl_resolve("glCompressedTexSubImage2D");
    string_fn get_string = (string_fn)mg_egl_resolve("glGetString");
    integerv_fn get_integerv = (integerv_fn)mg_egl_resolve("glGetIntegerv");
    error_fn get_error = (error_fn)mg_egl_resolve("glGetError");
    names_fn gen_fbos = (names_fn)mg_egl_resolve("glGenFramebuffers");
    bind_fn bind_fbo = (bind_fn)mg_egl_resolve("glBindFramebuffer");
    fbo_texture_fn fbo_texture = (fbo_texture_fn)mg_egl_resolve("glFramebufferTexture2D");
    read_fn read_pixels = (read_fn)mg_egl_resolve("glReadPixels");
    static const int es2[] = { 0x3098, 2, 0x3038 };
    static const struct { u32 format, bw, bh; } k_sizes[] = {
        { 0x93B0, 4, 4 }, { 0x93B1, 5, 4 }, { 0x93B4, 6, 6 }, { 0x93B7, 8, 8 }, { 0x93B8, 10, 5 }, { 0x93BD, 12, 12 }, { 0x93D4, 6, 6 },
    };
    u8 blocks[4 * 16], lum[16], *read = (u8 *)malloc(24 * 24 * 4);
    const char *ext;
    i32 n = 0, formats[64];
    u32 tex = 0, fbo = 0, e, k, i, x, y, bad;
    void *d, *ctx;
    int major = 0, minor = 0;
    say("EGL: ASTC textures, told and decoded where the OpenGL has none, read back through a framebuffer object");
    CHECK(get_display && initialize && create && make && destroy_ctx && gen && del && bind && compressed && sub && get_string && get_integerv &&
          get_error && gen_fbos && bind_fbo && fbo_texture && read_pixels && read);
    if (!get_display || !initialize || !create || !make || !destroy_ctx || !gen || !del || !bind || !compressed || !sub || !get_string ||
        !get_integerv || !get_error || !gen_fbos || !bind_fbo || !fbo_texture || !read_pixels || !read) {
        free(read);
        return;
    }
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    ctx = create(d, NULL, NULL, es2);
    CHECK(ctx && make(d, NULL, NULL, ctx));
    if (!ctx) {
        free(read);
        return;
    }
    while (get_error()) {}

    /* Told: the extension after the stand-in's own, the same string each time, and the formats (ETC1's last: test_etc1_textures). */
    ext = (const char *)get_string(0x1F03);
    CHECK(ext && strstr(ext, "GL_OES_EGL_image ") && strstr(ext, " GL_KHR_texture_compression_astc_ldr") && (const char *)get_string(0x1F03) == ext);
    get_integerv(0x86A2, &n);
    CHECK(n >= 29 && n <= (i32)MG_COUNT(formats));
    if (n >= 29 && n <= (i32)MG_COUNT(formats)) {
        get_integerv(0x86A3, formats);
        CHECK(formats[n - 29] == 0x93B0 && formats[n - 16] == 0x93BD && formats[n - 15] == 0x93D0 && formats[n - 2] == 0x93DD);
    }

    gen(1, &tex);
    gen_fbos(1, &fbo);
    bind(0x0DE1, tex);
    /* A level of 2x2 blocks in each footprint, each block a colour of its own, every pixel read back as its block's. */
    for (k = 0, bad = 0; k < MG_COUNT(k_sizes); k++) {
        u32 w = 2 * k_sizes[k].bw, h = 2 * k_sizes[k].bh;
        for (i = 0; i < 4; i++) astc_one_colour(blocks + i * 16, (u8)(40 + i * 50), (u8)(200 - i * 40), (u8)(i * 60 + k), (u8)(255 - i * 30));
        compressed(0x0DE1, 0, k_sizes[k].format, (i32)w, (i32)h, 0, 64, blocks);
        bind_fbo(0x8D40, fbo);
        fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
        memset(read, 0xEE, 24 * 24 * 4);
        read_pixels(0, 0, (i32)w, (i32)h, 0x1908, 0x1401, read);
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                const u8 *p = read + (y * w + x) * 4, *c = blocks + ((y / k_sizes[k].bh) * 2 + x / k_sizes[k].bw) * 16 + 8;
                if (p[0] != c[0] || p[1] != c[2] || p[2] != c[4] || p[3] != c[6]) bad++;
            }
        bind_fbo(0x8D40, 0);
    }
    CHECK_HEX(bad, 0);
    /* 9x7 of 6x6 blocks: the blocks' pixels within the level. */
    for (i = 0; i < 4; i++) astc_one_colour(blocks + i * 16, (u8)(10 + i * 60), 90, (u8)(250 - i * 60), 255);
    compressed(0x0DE1, 0, 0x93B4, 9, 7, 0, 64, blocks);
    bind_fbo(0x8D40, fbo);
    fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
    read_pixels(0, 0, 9, 7, 0x1908, 0x1401, read);
    CHECK(read[0] == 10 && read[(5 * 9 + 5) * 4] == 10 && read[(0 * 9 + 6) * 4] == 70 && read[(6 * 9 + 0) * 4] == 130 && read[(6 * 9 + 8) * 4] == 190 &&
          read[(6 * 9 + 8) * 4 + 2] == 70);
    bind_fbo(0x8D40, 0);
    /* Luminance between 0x20 and 0xE0 by sixteen weights of 2 bits (as test_astc's block): each column one shade. */
    memset(lum, 0, sizeof(lum));
    lum[0] = 0x42;                     /* block mode 0x42: a grid of 4x4 weights of 2 bits */
    lum[2] = 0x20 << 1;                /* endpoint 0x20 at bit 17 */
    lum[3] = (u8)(0xE0 << 1);          /* endpoint 0xE0 at bit 25 (its top bit at 32) */
    lum[4] = 1;
    for (i = 0; i < 16; i++)
        for (k = 0; k < 2; k++)
            if ((i & 3) >> k & 1) lum[(127 - (2 * i + k)) >> 3] |= (u8)(1u << ((127 - (2 * i + k)) & 7));
    compressed(0x0DE1, 0, 0x93B0, 4, 4, 0, 16, lum);
    bind_fbo(0x8D40, fbo);
    fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
    read_pixels(0, 0, 4, 4, 0x1908, 0x1401, read);
    for (i = 0, bad = 0; i < 16; i++) {
        static const u32 k_w[4] = { 0, 21, 43, 64 };
        u32 l = ((0x20u * 257 * (64 - k_w[i & 3]) + 0xE0u * 257 * k_w[i & 3] + 32) >> 6) >> 8;
        if (read[i * 4] != l || read[i * 4 + 1] != l || read[i * 4 + 2] != l || read[i * 4 + 3] != 255) bad++;
    }
    CHECK_HEX(bad, 0);
    bind_fbo(0x8D40, 0);
    /* An 8x8 level of 4x4 blocks of one colour, and the block at 4,4 replaced by another. */
    for (i = 0; i < 4; i++) astc_one_colour(blocks + i * 16, 30, 60, 90, 255);
    compressed(0x0DE1, 0, 0x93B0, 8, 8, 0, 64, blocks);
    astc_one_colour(blocks, 222, 111, 0, 128);
    sub(0x0DE1, 0, 4, 4, 4, 4, 0x93B0, 16, blocks);
    bind_fbo(0x8D40, fbo);
    fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
    read_pixels(0, 0, 8, 8, 0x1908, 0x1401, read);
    CHECK(read[(1 * 8 + 1) * 4] == 30 && read[(1 * 8 + 1) * 4 + 2] == 90 && read[(5 * 8 + 5) * 4] == 222 && read[(5 * 8 + 5) * 4 + 3] == 128 &&
          read[(3 * 8 + 4) * 4] == 30 && read[(7 * 8 + 7) * 4 + 1] == 111);
    bind_fbo(0x8D40, 0);
    e = get_error();
    CHECK_HEX(e, 0);
    del(1, &tex);
    make(d, NULL, NULL, NULL);
    destroy_ctx(d, ctx);
    free(read);
}

/*
 * ETC1 as an app uploads it, through the functions a guest is given (mg_egl_resolve) on the stand-in for OpenGL ES, which
 * names no compressed format: in a context of OpenGL ES 2 and one of OpenGL ES 1 (as DAVA's splash view makes, and reads
 * its family of graphics processor from), GL_OES_compressed_ETC1_RGB8_texture is among the extensions and GL_ETC1_RGB8_OES
 * the last of the compressed formats, as on every Android graphics processor; an 8x8 level of four blocks, each of a
 * colour of its own and moved by +2 or +8, read back through a framebuffer object, every pixel its block's colour worked
 * out by hand from the format, with no GL error: decoded by the core (mg_gltex.c) and given to the stand-in as RGBA8.
 */
static void test_etc1_textures(void)
{
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef unsigned (*choose_fn)(void *, const int *, void **, int, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef void (*names_fn)(i32, u32 *);
    typedef void (*del_fn)(i32, const u32 *);
    typedef void (*bind_fn)(u32, u32);
    typedef void (*compressed_fn)(u32, i32, u32, i32, i32, i32, i32, const void *);
    typedef const u8 *(*string_fn)(u32);
    typedef void (*integerv_fn)(u32, i32 *);
    typedef u32 (*error_fn)(void);
    typedef void (*fbo_texture_fn)(u32, u32, u32, u32, i32);
    typedef void (*read_fn)(i32, i32, i32, i32, u32, u32, void *);
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    choose_fn choose = (choose_fn)mg_egl_resolve("eglChooseConfig");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    destroy_fn destroy_ctx = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    names_fn gen = (names_fn)mg_egl_resolve("glGenTextures");
    del_fn del = (del_fn)mg_egl_resolve("glDeleteTextures");
    bind_fn bind = (bind_fn)mg_egl_resolve("glBindTexture");
    compressed_fn compressed = (compressed_fn)mg_egl_resolve("glCompressedTexImage2D");
    string_fn get_string = (string_fn)mg_egl_resolve("glGetString");
    integerv_fn get_integerv = (integerv_fn)mg_egl_resolve("glGetIntegerv");
    error_fn get_error = (error_fn)mg_egl_resolve("glGetError");
    names_fn gen_fbos = (names_fn)mg_egl_resolve("glGenFramebuffers");
    del_fn del_fbos = (del_fn)mg_egl_resolve("glDeleteFramebuffers");
    bind_fn bind_fbo = (bind_fn)mg_egl_resolve("glBindFramebuffer");
    fbo_texture_fn fbo_texture = (fbo_texture_fn)mg_egl_resolve("glFramebufferTexture2D");
    read_fn read_pixels = (read_fn)mg_egl_resolve("glReadPixels");
    static const int want[] = { 0x3040 /* EGL_RENDERABLE_TYPE */, 0x4 /* OpenGL ES 2 */, 0x3038 };
    static const int es1[] = { 0x3098, 1, 0x3038 }, es2[] = { 0x3098, 2, 0x3038 };
    /* Each block: its colour of 4 bits a channel, and whether its pixels move by +8 (else +2). */
    static const u8 k_colours[4][4] = { { 3, 8, 12, 0 }, { 15, 0, 7, 1 }, { 1, 14, 2, 0 }, { 9, 9, 9, 1 } };
    u8 blocks[32], expect[8 * 8 * 4], read[8 * 8 * 4];
    const char *ext;
    i32 n = 0, formats[64];
    u32 tex = 0, fbo = 0, e, i, bad;
    void *d, *config = NULL, *ctx;
    int major = 0, minor = 0, found = 0, version, x, y, c;
    say("EGL: ETC1 named in contexts of OpenGL ES 1 and 2 where the OpenGL names none, its uploads decoded, read back through a framebuffer object");
    CHECK(get_display && initialize && choose && create && make && destroy_ctx && gen && del && bind && compressed && get_string && get_integerv &&
          get_error && gen_fbos && del_fbos && bind_fbo && fbo_texture && read_pixels);
    if (!get_display || !initialize || !choose || !create || !make || !destroy_ctx || !gen || !del || !bind || !compressed || !get_string ||
        !get_integerv || !get_error || !gen_fbos || !del_fbos || !bind_fbo || !fbo_texture || !read_pixels)
        return;
    /* The blocks (individual mode, table 0: both halves one colour, v * 17; the pixel indices 0, +2, or 1, +8) and their pixels. */
    for (i = 0; i < 4; i++) {
        u8 *b = blocks + i * 8;
        b[0] = (u8)(k_colours[i][0] << 4 | k_colours[i][0]);
        b[1] = (u8)(k_colours[i][1] << 4 | k_colours[i][1]);
        b[2] = (u8)(k_colours[i][2] << 4 | k_colours[i][2]);
        b[3] = b[4] = b[5] = 0;
        b[6] = b[7] = k_colours[i][3] ? 0xFF : 0;
    }
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) {
            const u8 *k = k_colours[(y / 4) * 2 + x / 4];
            for (c = 0; c < 3; c++) {
                int v = k[c] * 17 + (k[3] ? 8 : 2);
                expect[(y * 8 + x) * 4 + c] = (u8)(v > 255 ? 255 : v);
            }
            expect[(y * 8 + x) * 4 + 3] = 255;
        }
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    CHECK(choose(d, want, &config, 1, &found) && found == 1 && config != NULL);
    /* The stand-in makes contexts of version 1 when asked to, with a configuration (as ANGLE does): test_context_es1. */
    mg_gl_standin_reset(true, true);
    for (version = 2; version >= 1; version--) {
        ctx = create(d, version == 1 ? config : NULL, NULL, version == 1 ? es1 : es2);
        CHECK(ctx && make(d, NULL, NULL, ctx));
        if (!ctx) continue;
        while (get_error()) {}
        ext = (const char *)get_string(0x1F03);
        CHECK(ext && strstr(ext, " GL_OES_compressed_ETC1_RGB8_texture") != NULL);
        n = 0;
        get_integerv(0x86A2, &n);
        CHECK(n >= 29 && n <= (i32)MG_COUNT(formats));
        if (n >= 1 && n <= (i32)MG_COUNT(formats)) {
            get_integerv(0x86A3, formats);
            CHECK(formats[n - 1] == 0x8D64);
        }
        gen(1, &tex);
        gen_fbos(1, &fbo);
        bind(0x0DE1, tex);
        compressed(0x0DE1, 0, 0x8D64, 8, 8, 0, 32, blocks);
        bind_fbo(0x8D40, fbo);
        fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex, 0);
        memset(read, 0xEE, sizeof(read));
        read_pixels(0, 0, 8, 8, 0x1908, 0x1401, read);
        for (i = 0, bad = 0; i < 8 * 8 * 4; i++)
#if defined(__APPLE__)
            /* (iOS: an opaque ETC level is given as RGB 565, to keep an iPad's memory -- ndk/mg_gltex.c, etc_as_pixels --
               each colour to its 5 or 6 bits.) */
            if (read[i] > expect[i] + 8 || expect[i] > read[i] + 8) bad++;
#else
            if (read[i] != expect[i]) bad++;
#endif
        say("  OpenGL ES %d: ETC1 %s, the format %s; 8x8 of ETC1 read back with %u bytes wrong", version, ext && strstr(ext, "ETC1") ? "named" : "NOT named",
            n >= 1 && n <= (i32)MG_COUNT(formats) && formats[n - 1] == 0x8D64 ? "listed" : "NOT listed", (unsigned)bad);
        CHECK_HEX(bad, 0);
        bind_fbo(0x8D40, 0);
        e = get_error();
        CHECK_HEX(e, 0);
        del_fbos(1, &fbo);
        del(1, &tex);
        make(d, NULL, NULL, NULL);
        destroy_ctx(d, ctx);
    }
    mg_gl_standin_reset(true, false);
}

/* The core's log while test_trace_textures listens: its "textures: trace:" lines, kept (at most eight). */
static char t_trace_lines[8][400];
static int t_trace_count;

static void listen_trace(int level, const char *line, void *user)
{
    (void)user;
    if (strstr(line, "textures: trace: ") && t_trace_count < 8) mg_strlcpy(t_trace_lines[t_trace_count++], line, sizeof(t_trace_lines[0]));
    if (t_log_was) t_log_was(level, line, t_log_was_user);
}

/* The core's log while test_dump_shaders listens: its "gl: shader " and "gl: program " lines, kept as listen_trace keeps. */
static void listen_dump(int level, const char *line, void *user)
{
    (void)user;
    if ((strstr(line, "gl: shader ") || strstr(line, "gl: program ")) && t_trace_count < 8) mg_strlcpy(t_trace_lines[t_trace_count++], line, sizeof(t_trace_lines[0]));
    if (t_log_was) t_log_was(level, line, t_log_was_user);
}

/* The first kept trace line with `what` in it, or NULL. */
static const char *trace_line(const char *what)
{
    int i;
    for (i = 0; i < t_trace_count; i++)
        if (strstr(t_trace_lines[i], what)) return t_trace_lines[i];
    return NULL;
}

/*
 * The flag trace-textures (mg_gltex.c), through the functions a guest is given on the stand-in: a line for an RGBA4444
 * texture's first level (internal, format, type, size: as the app asked), one for an ASTC level (decoded here, given
 * as RGBA8 on the stand-in, which has no DXT), one for its attachment to a framebuffer, one for a comparison set on a
 * sampler object and one for one set on the texture bound (mg_egl.c), none for its filter; and none with the flag away.
 */
static void test_trace_textures(void)
{
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef void (*names_fn)(i32, u32 *);
    typedef void (*del_fn)(i32, const u32 *);
    typedef void (*bind_fn)(u32, u32);
    typedef void (*image_fn)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
    typedef void (*compressed_fn)(u32, i32, u32, i32, i32, i32, i32, const void *);
    typedef void (*fbo_texture_fn)(u32, u32, u32, u32, i32);
    typedef void (*param_fn)(u32, u32, i32);
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    destroy_fn destroy_ctx = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    names_fn gen = (names_fn)mg_egl_resolve("glGenTextures");
    del_fn del = (del_fn)mg_egl_resolve("glDeleteTextures");
    bind_fn bind = (bind_fn)mg_egl_resolve("glBindTexture");
    image_fn image = (image_fn)mg_egl_resolve("glTexImage2D");
    compressed_fn compressed = (compressed_fn)mg_egl_resolve("glCompressedTexImage2D");
    names_fn gen_fbos = (names_fn)mg_egl_resolve("glGenFramebuffers");
    del_fn del_fbos = (del_fn)mg_egl_resolve("glDeleteFramebuffers");
    bind_fn bind_fbo = (bind_fn)mg_egl_resolve("glBindFramebuffer");
    fbo_texture_fn fbo_texture = (fbo_texture_fn)mg_egl_resolve("glFramebufferTexture2D");
    static const int es2[] = { 0x3098, 2, 0x3038 };
    const char *data = megler_data_dir(), *line;
    char flags[600], flag[600], want[120];
    u8 texels[4 * 4 * 2], block[16];
    u32 tex[2] = { 0, 0 }, fbo = 0;
    param_fn tex_param, sampler_param;
    void *d, *ctx;
    int major = 0, minor = 0, i;
    FILE *f;
    say("textures: the flag trace-textures: a line for each texture made and each attachment, what it is and how it goes, and for "
        "a sampler's parameters and a texture's own");
    CHECK(get_display && initialize && create && make && destroy_ctx && gen && del && bind && image && compressed && gen_fbos && del_fbos && bind_fbo &&
          fbo_texture);
    if (!get_display || !initialize || !create || !make || !destroy_ctx || !gen || !del || !bind || !image || !compressed || !gen_fbos || !del_fbos ||
        !bind_fbo || !fbo_texture)
        return;
    if (!data || !*data) {
        say("  (no data folder for the flag: not tried)");
        return;
    }
    for (i = 0; i < (int)sizeof(texels); i++) texels[i] = (u8)(i * 29);
    astc_one_colour(block, 10, 20, 30, 255);
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    ctx = create(d, NULL, NULL, es2);
    CHECK(ctx && make(d, NULL, NULL, ctx));
    if (!ctx) return;
    snprintf(flags, sizeof(flags), "%s/flags", data);
    snprintf(flag, sizeof(flag), "%s/flags/trace-textures", data);
    mg_path_mkdirs(flags);
    f = fopen(flag, "w");
    if (f) fclose(f);
    mg_gltex_trace_flag_again();
    mg_egl_dump_shaders_again();
    tex_param = (param_fn)mg_egl_resolve("glTexParameteri");
    /* (Sampler objects are the stand-in's in its complete mode alone: there a function that does nothing.) */
    mg_gl_standin_set_complete(true);
    sampler_param = (param_fn)mg_egl_resolve("glSamplerParameteri");
    mg_gl_standin_set_complete(false);
    CHECK(tex_param && sampler_param);
    t_trace_count = 0;
    mg_log_get_sink(&t_log_was, &t_log_was_user);
    mg_log_set_sink(listen_trace, NULL);
    gen(2, tex);
    bind(0x0DE1, tex[0]);
    image(0x0DE1, 0, 0x1908, 4, 4, 0, 0x1908, 0x8033, texels);
    bind(0x0DE1, tex[1]);
    compressed(0x0DE1, 0, 0x93B0, 4, 4, 0, 16, block);
    gen_fbos(1, &fbo);
    bind_fbo(0x8D40, fbo);
    fbo_texture(0x8D40, 0x8CE0, 0x0DE1, tex[1], 0);
    bind_fbo(0x8D40, 0);
    if (sampler_param) sampler_param(5, 0x884C, 0x884E);
    if (tex_param) {
        bind(0x0DE1, tex[0]);
        tex_param(0x0DE1, 0x2801, 0x2601);
        tex_param(0x0DE1, 0x884C, 0x884E);
    }
    mg_log_set_sink(t_log_was, t_log_was_user);
    for (i = 0; i < t_trace_count; i++) say("  %s", t_trace_lines[i]);
    snprintf(want, sizeof(want), "glTexImage2D #%u 2D (0xde1) level 0: internal 0x1908, format 0x1908 type 0x8033, 4x4x1: as the app asked", (unsigned)tex[0]);
    CHECK(trace_line(want) != NULL);
    snprintf(want, sizeof(want), "glCompressedTexImage2D #%u 2D (0xde1) level 0: internal 0x93b0", (unsigned)tex[1]);
    line = trace_line(want);
    CHECK(line && strstr(line, "ASTC decoded here, given as RGBA8"));
    snprintf(want, sizeof(want), "glFramebufferTexture2D attachment 0x8ce0: #%u 2D level 0 layer 0", (unsigned)tex[1]);
    CHECK(trace_line(want) != NULL);
    CHECK(trace_line("glSamplerParameteri sampler 5 COMPARE_MODE (0x884c) 0x884e") != NULL);
    snprintf(want, sizeof(want), "glTexParameteri #%u (0xde1) COMPARE_MODE (0x884c) 0x884e", (unsigned)tex[0]);
    CHECK(trace_line(want) != NULL);
    CHECK_HEX(t_trace_count, 5);
    /* The flag away: nothing said. */
    mg_path_remove(flag, NULL);
    mg_gltex_trace_flag_again();
    mg_egl_dump_shaders_again();
    tex_param = (param_fn)mg_egl_resolve("glTexParameteri");
    t_trace_count = 0;
    mg_log_get_sink(&t_log_was, &t_log_was_user);
    mg_log_set_sink(listen_trace, NULL);
    bind(0x0DE1, tex[0]);
    image(0x0DE1, 0, 0x1908, 4, 4, 0, 0x1908, 0x8033, texels);
    if (tex_param) tex_param(0x0DE1, 0x884C, 0x884E);
    mg_log_set_sink(t_log_was, t_log_was_user);
    CHECK_HEX(t_trace_count, 0);
    del_fbos(1, &fbo);
    del(2, tex);
    make(d, NULL, NULL, NULL);
    destroy_ctx(d, ctx);
}

/*
 * The flag dump-shaders (mg_egl.c): through the functions a guest is given on the stand-in, a vertex shader's source
 * given in two pieces is written whole into the data folder's shaders\<hash>.glsl, and a line says which shader was given
 * which source, and one which program has it; with the flag away, nothing.
 */
static void test_dump_shaders(void)
{
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef u32 (*create_shader_fn)(u32);
    typedef void (*source_fn)(u32, i32, const char *const *, const i32 *);
    typedef u32 (*create_program_fn)(void);
    typedef void (*attach_fn)(u32, u32);
    typedef void (*delete_fn)(u32);
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    destroy_fn destroy_ctx = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    create_shader_fn create_shader = (create_shader_fn)mg_egl_resolve("glCreateShader");
    create_program_fn create_program = (create_program_fn)mg_egl_resolve("glCreateProgram");
    delete_fn delete_shader = (delete_fn)mg_egl_resolve("glDeleteShader");
    delete_fn delete_program = (delete_fn)mg_egl_resolve("glDeleteProgram");
    source_fn source;
    attach_fn attach;
    static const int es2[] = { 0x3098, 2, 0x3038 };
    static const char *const pieces[2] = { "attribute vec2 p;\n", "void main() { gl_Position = vec4(p, 0.0, 1.0); }  -- not this" };
    const i32 lengths[2] = { -1, 48 };
    const char *data = megler_data_dir();
    char flags[600], flag[600], want[120], path[700];
    const char *whole = "attribute vec2 p;\nvoid main() { gl_Position = vec4(p, 0.0, 1.0); }";
    u32 hash = 2166136261u, shader, program;
    void *d, *ctx, *got;
    size_t n, size = 0;
    int major = 0, minor = 0, i;
    FILE *f;
    say("gl: the flag dump-shaders: each shader's source written into the data folder, and which program has which shader");
    CHECK(get_display && initialize && create && make && destroy_ctx && create_shader && create_program && delete_shader && delete_program);
    if (!get_display || !initialize || !create || !make || !destroy_ctx || !create_shader || !create_program || !delete_shader || !delete_program) return;
    if (!data || !*data) {
        say("  (no data folder for the flag: not tried)");
        return;
    }
    for (n = 0; whole[n]; n++) hash = (hash ^ (u8)whole[n]) * 16777619u;
    snprintf(path, sizeof(path), "%s/shaders/%08x.glsl", data, (unsigned)hash);
    mg_path_remove(path, NULL);
    snprintf(flags, sizeof(flags), "%s/flags", data);
    snprintf(flag, sizeof(flag), "%s/flags/dump-shaders", data);
    mg_path_mkdirs(flags);
    f = fopen(flag, "w");
    if (f) fclose(f);
    mg_egl_dump_shaders_again();
    source = (source_fn)mg_egl_resolve("glShaderSource");
    attach = (attach_fn)mg_egl_resolve("glAttachShader");
    CHECK(source && attach);
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    ctx = create(d, NULL, NULL, es2);
    CHECK(ctx && make(d, NULL, NULL, ctx));
    if (!ctx || !source || !attach) goto done;
    t_trace_count = 0;
    mg_log_get_sink(&t_log_was, &t_log_was_user);
    mg_log_set_sink(listen_dump, NULL);
    shader = create_shader(0x8B31);
    source(shader, 2, pieces, lengths);
    program = create_program();
    attach(program, shader);
    mg_log_set_sink(t_log_was, t_log_was_user);
    for (i = 0; i < t_trace_count; i++) say("  %s", t_trace_lines[i]);
    snprintf(want, sizeof(want), "gl: shader %u is given its source %08x (%u bytes): shaders/%08x.glsl", (unsigned)shader, (unsigned)hash,
             (unsigned)strlen(whole), (unsigned)hash);
    CHECK(trace_line(want) != NULL);
    snprintf(want, sizeof(want), "gl: program %u has shader %u", (unsigned)program, (unsigned)shader);
    CHECK(trace_line(want) != NULL);
    got = mg_file_read_all(path, &size);
    CHECK(got && size == strlen(whole) && !memcmp(got, whole, size));
    free(got);
    delete_shader(shader);
    delete_program(program);
    make(d, NULL, NULL, NULL);
    destroy_ctx(d, ctx);
done:
    mg_path_remove(flag, NULL);
    mg_egl_dump_shaders_again();
    /* The flag away: glShaderSource as it is again. */
    source = (source_fn)mg_egl_resolve("glShaderSource");
    CHECK(source != NULL);
}

/*
 * The WebView's display (mg_egl.c, webview_display): Chromium's code is given a display of its own, so that its GPU thread
 * and an app's drawing threads never have contexts of one ANGLE display current at once. Asked for by the library a call
 * comes from: libwebviewchromium.so's gets the WebView's, any other the app's. It is initialised and told the same as the
 * app's -- version, the layer's extensions -- and an image of a hardware buffer asked for on it is made there, by the
 * WebView's own thread and context; the same buffer is refused on the app's display while its texture is on the WebView's.
 */
static void test_webview_display(void)
{
    typedef struct { u32 width, height, layers, format; u64 usage; u32 stride, rfu0; u64 rfu1; } desc_t;
    typedef int (*alloc_fn)(const desc_t *, void **);
    typedef void (*ref_fn)(void *);
    alloc_fn allocate = (alloc_fn)mg_bionic_find("AHardwareBuffer_allocate");
    ref_fn release = (ref_fn)mg_bionic_find("AHardwareBuffer_release");
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    unsigned (*initialize)(void *, int *, int *) = (unsigned (*)(void *, int *, int *))mg_egl_resolve("eglInitialize");
    const char *(*query)(void *, int) = (const char *(*)(void *, int))mg_egl_resolve("eglQueryString");
    void *(*client_of)(const void *) = (void *(*)(const void *))mg_egl_resolve("eglGetNativeClientBufferANDROID");
    void *(*create_image)(void *, void *, unsigned, void *, const int *) =
        (void *(*)(void *, void *, unsigned, void *, const int *))mg_egl_resolve("eglCreateImageKHR");
    unsigned (*destroy_image)(void *, void *) = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyImageKHR");
    desc_t want = { 4, 2, 1, 1, 0x333, 0, 0, 0 };
    void *app, *web, *b = NULL, *image;
    const char *app_version, *web_version, *ext;
    int major = 0, minor = 0;
    say("The WebView's display: one of its own for Chromium's code, beside the app's");
    CHECK(allocate && release && get_display && initialize && query && client_of && create_image && destroy_image);
    if (!allocate || !release || !get_display || !initialize || !query || !client_of || !create_image || !destroy_image) return;
    app = get_display(NULL);
    /* By default Chromium's code shares the app's display; with webview-own-display it has one of its own. */
    mg_egl_webview_own_display(false);
    CHECK(mg_egl_display_for_library("libwebviewchromium.so") == app);
    mg_egl_webview_own_display(true);
    web = mg_egl_webview_display();
    CHECK(app && web && web != app);
    CHECK(mg_egl_webview_display() == web);
    CHECK(mg_egl_display_for_library("libwebviewchromium.so") == web);
    CHECK(mg_egl_display_for_library("/system/app/webview/webview.apk!/lib/armeabi-v7a/libwebviewchromium.so") == web);
    CHECK(mg_egl_display_for_library("libAsphalt9.so") == app && mg_egl_display_for_library(NULL) == app);
    /* The test's own call comes from no guest library: the app's display, as before. */
    CHECK(get_display(NULL) == app);
    CHECK(initialize(web, &major, &minor) && major == 1);
    app_version = query(app, 0x3054);
    web_version = query(web, 0x3054);
    CHECK(app_version && web_version && !strcmp(app_version, web_version));
    ext = query(web, 0x3055);
    CHECK(ext && strstr(ext, "EGL_ANDROID_image_native_buffer") && strstr(ext, "EGL_KHR_fence_sync"));
    CHECK(allocate(&want, &b) == 0 && b);
    if (!b) return;
    image = create_image(web, NULL, 0x3140, client_of(b), NULL);
    CHECK(image && mg_gl_standin_image_display() == web);
    CHECK(!create_image(app, NULL, 0x3140, client_of(b), NULL));
    if (image) destroy_image(web, image);
    release(b);
}

/*
 * Fence syncs (mg_egl.c), which the ANGLE inside Chromium makes through the system's EGL once a canvas is in a hardware
 * buffer: the three extensions named; a fence made with a context current, of type fence, signalled, its condition
 * prior commands; a wait for it satisfied, a server wait done; a native fence made over a descriptor of someone else's,
 * which is closed, signalled, and gives none out; both destroyed; one made with an attribute it does not take refused.
 */
/* Linux's sync file structures (<linux/sync_file.h>), as libsync hands them to ioctl. */
typedef struct t_sync_file_info {
    char name[32];
    i32 status;
    u32 flags, num_fences, pad;
    u64 sync_fence_info;
} t_sync_file_info;
typedef struct t_sync_fence_info {
    char obj_name[32], driver_name[32];
    i32 status;
    u32 flags;
    u64 timestamp_ns;
} t_sync_fence_info;
typedef struct t_sync_merge_data {
    char name[32];
    i32 fd2, fence;
    u32 flags, pad;
} t_sync_merge_data;

/*
 * EGL's fence syncs (mg_egl.c, "fence syncs"), and a native fence's file descriptor: a sync file, signalled, asked as
 * Chrome's libsync asks it -- readable at once (sync_wait's poll), SYNC_IOC_FILE_INFO with no room for the fences and then
 * with room for one (status 1, a time not after now), SYNC_IOC_MERGE with another (a third, itself a sync file), and with
 * something else (EINVAL), the old interface's ioctl (ENOTTY), bad flags (EINVAL); a fence of the other kind has none.
 */
static void test_fence_syncs(void)
{
    typedef void *(*create_fn)(void *, unsigned, const int *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef int (*client_wait_fn)(void *, void *, int, u64);
    typedef unsigned (*attrib_fn)(void *, void *, int, int *);
    typedef int (*wait_fn)(void *, void *, int);
    typedef int (*dup_fn)(void *, void *);
    typedef int (*pipe_fn)(int *);
    typedef int (*close_fn)(int);
    typedef int (*ioctl_fn)(int, unsigned, void *);
    typedef int (*poll_fn)(void *, size_t, int);
    ioctl_fn ioctl_ = (ioctl_fn)mg_bionic_find("ioctl");
    poll_fn poll_ = (poll_fn)mg_bionic_find("poll");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateSyncKHR");
    destroy_fn destroy = (destroy_fn)mg_egl_resolve("eglDestroySyncKHR");
    client_wait_fn client_wait = (client_wait_fn)mg_egl_resolve("eglClientWaitSyncKHR");
    attrib_fn attrib = (attrib_fn)mg_egl_resolve("eglGetSyncAttribKHR");
    wait_fn wait = (wait_fn)mg_egl_resolve("eglWaitSyncKHR");
    dup_fn dup_fd = (dup_fn)mg_egl_resolve("eglDupNativeFenceFDANDROID");
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    const char *(*query)(void *, int) = (const char *(*)(void *, int))mg_egl_resolve("eglQueryString");
    pipe_fn pipe_ = (pipe_fn)mg_bionic_find("pipe");
    close_fn close_ = (close_fn)mg_bionic_find("close");
    void *(MG_GLAPI *create_ctx)(void *, void *, void *, const int *) = (void *(MG_GLAPI *)(void *, void *, void *, const int *))mg_gl_standin("eglCreateContext");
    unsigned (MG_GLAPI *make_current)(void *, void *, void *, void *) = (unsigned (MG_GLAPI *)(void *, void *, void *, void *))mg_gl_standin("eglMakeCurrent");
    unsigned (MG_GLAPI *destroy_ctx)(void *, void *) = (unsigned (MG_GLAPI *)(void *, void *))mg_gl_standin("eglDestroyContext");
    static const int es2[] = { 0x3098, 2, 0x3038 }, none[] = { 0x3038 }, bad[] = { 0x3145, 3, 0x3038 };
    int fds[2] = { -1, -1 }, native_attribs[3], v = 0, fd, fd2, merged = -1;
    struct { int fd; i16 events, revents; } pfd;
    t_sync_file_info info;
    t_sync_fence_info fi;
    t_sync_merge_data m;
    u8 legacy[64];
    u64 before;
    void *d, *ctx, *f, *n;
    const char *ext;
    bool signalled = false;
    say("Fence syncs (EGL_KHR_fence_sync, EGL_KHR_wait_sync, EGL_ANDROID_native_fence_sync)");
    CHECK(create && destroy && client_wait && attrib && wait && dup_fd && pipe_ && close_ && ioctl_ && poll_);
    if (!create || !destroy || !client_wait || !attrib || !wait || !dup_fd || !get_display || !query || !pipe_ || !close_ || !ioctl_ || !poll_) return;
    d = get_display(NULL);
    ext = query(d, 0x3055);
    CHECK(ext && strstr(ext, "EGL_KHR_fence_sync") && strstr(ext, "EGL_KHR_wait_sync") && strstr(ext, "EGL_ANDROID_native_fence_sync"));
    ctx = create_ctx(d, NULL, NULL, es2);
    CHECK(ctx && make_current(d, NULL, NULL, ctx));
    f = create(d, 0x30F9, none);
    CHECK(f != NULL);
    CHECK(attrib(d, f, 0x30F7, &v) && v == 0x30F9);
    CHECK(attrib(d, f, 0x30F1, &v) && v == 0x30F2);
    CHECK(attrib(d, f, 0x30F8, &v) && v == 0x30F0);
    CHECK(client_wait(d, f, 1, 1000000000ull) == 0x30F6);
    CHECK(wait(d, f, 0) == 1);
    CHECK(create(d, 0x30F9, bad) == NULL);
    /* A native fence over a descriptor of someone else's: the descriptor is EGL's to close. */
    CHECK(pipe_(fds) == 0);
    native_attribs[0] = 0x3145;
    native_attribs[1] = fds[0];
    native_attribs[2] = 0x3038;
    n = create(d, 0x3144, native_attribs);
    CHECK(n != NULL);
    CHECK(close_(fds[0]) == -1);
    close_(fds[1]);
    CHECK(attrib(d, n, 0x30F8, &v) && v == 0x3146);
    /* Its sync file, and a fence of the other kind with none. */
    CHECK(dup_fd(d, f) == -1);
    CHECK(destroy(d, n));
    before = mg_time_monotonic_ns();
    n = create(d, 0x3144, none);
    CHECK(n != NULL);
    fd = n ? dup_fd(d, n) : -1;
    fd2 = n ? dup_fd(d, n) : -1;
    CHECK(fd >= 0 && fd2 >= 0 && fd != fd2);
    if (fd >= 0 && fd2 >= 0) {
        pfd.fd = fd;
        pfd.events = 1;
        pfd.revents = 0;
        CHECK(poll_(&pfd, 1, 0) == 1 && (pfd.revents & 1));
        memset(&info, 0, sizeof(info));
        CHECK(ioctl_(fd, 0xC0383E04u, &info) == 0 && info.status == 1 && info.num_fences == 1);
        memset(&info, 0, sizeof(info));
        memset(&fi, 0, sizeof(fi));
        info.num_fences = 1;
        info.sync_fence_info = (u64)(mg_addr)&fi;
        CHECK(ioctl_(fd, 0xC0383E04u, &info) == 0 && info.status == 1 && info.num_fences == 1);
        signalled = fi.status == 1 && fi.timestamp_ns >= before && fi.timestamp_ns <= mg_time_monotonic_ns();
        CHECK(signalled);
        info.flags = 1;
        CHECK(ioctl_(fd, 0xC0383E04u, &info) == -1 && *mg_errno_ptr() == 22);
        memset(legacy, 0, sizeof(legacy));
        CHECK(ioctl_(fd, 0xC0283E02u, legacy) == -1 && *mg_errno_ptr() == 25);
        memset(&m, 0, sizeof(m));
        m.fd2 = fd2;
        CHECK(ioctl_(fd, 0xC0303E03u, &m) == 0 && m.fence >= 0);
        merged = m.fence;
        memset(&info, 0, sizeof(info));
        CHECK(merged >= 0 && ioctl_(merged, 0xC0383E04u, &info) == 0 && info.status == 1);
        CHECK(pipe_(fds) == 0);
        m.fd2 = fds[0];
        m.fence = -1;
        CHECK(ioctl_(fd, 0xC0303E03u, &m) == -1 && *mg_errno_ptr() == 22);
        close_(fds[0]);
        close_(fds[1]);
        CHECK(close_(fd) == 0 && close_(fd2) == 0 && (merged < 0 || close_(merged) == 0));
    }
    say("  a native fence's descriptor: %s", signalled ? "a sync file, signalled when the fence was made" : "NOT a signalled sync file");
    CHECK(destroy(d, f) && destroy(d, n));
    make_current(d, NULL, NULL, NULL);
    destroy_ctx(d, ctx);
}

static void test_calls(void)
{
    mg_jobj *a, *s;
    i64 x, surf;
    i32 shader, program;
    mg_jvalue r;
    static const char vertex[] = "attribute vec4 aPosition;\nuniform vec4 uColor;\nvoid main() { gl_Position = aPosition; }\n";
    say("OpenGL ES from Java: contexts, surfaces, and GLES20's natives with values, arrays and strings");
    x = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    surf = EGL("createSurface", "(II)J", 2, I(64), I(32)).j;
    CHECK(x && surf);
    CHECK(EGL("makeCurrent", "(JJ)Z", 2, J(surf), J(x)).z);
    /* Strings out. */
    CHECK(!strcmp(text_of(GL20("glGetString", "(I)Ljava/lang/String;", 1, I(0x1F00)).l), "Megler"));
    CHECK(!strcmp(text_of(GL20("glGetString", "(I)Ljava/lang/String;", 1, I(0x1F02)).l), "OpenGL ES 2.0 (stand-in)"));
    CHECK(!strcmp(text_of(call("GLES10", "glGetString", "(I)Ljava/lang/String;", 1, I(0x1F01)).l), "stand-in for OpenGL ES"));
    /* Floats in as floats, through the function itself (no adapter): what the stand-in received is read back as a pixel. */
    GL20("glClearColor", "(FFFF)V", 4, F(0.25f), F(0.5f), F(0.75f), F(1.0f));
    GL20("glClear", "(I)V", 1, I(0x4000));
    CHECK_HEX(mg_gl_standin_pixel(3, 3), 0x4080BFFF);
    /* An array and its offset: the element at the offset is the first written, the one before it is left. */
    a = ints(3);
    ints_of(a)[0] = 7;
    GL20("glGetIntegerv", "(I[II)V", 3, I(0x0D33), L(a), I(1));
    CHECK(ints_of(a)[0] == 7 && ints_of(a)[1] == 4096);
    GL20("glGenTextures", "(I[II)V", 3, I(2), L(a), I(1));
    CHECK(ints_of(a)[0] == 7 && ints_of(a)[1] && ints_of(a)[2] && ints_of(a)[1] != ints_of(a)[2]);
    CHECK(GL20("glIsTexture", "(I)Z", 1, I(ints_of(a)[2])).z);
    /* Android's exceptions for a null array and a bad offset; nothing is called. */
    GL20("glGetIntegerv", "(I[II)V", 3, I(0x0D33), L(NULL), I(0));
    CHECK(strstr(thrown(), "IllegalArgumentException: array == null") != NULL);
    GL20("glGetIntegerv", "(I[II)V", 3, I(0x0D33), L(a), I(-1));
    CHECK(strstr(thrown(), "IllegalArgumentException: offset < 0") != NULL);
    GL20("glGetIntegerv", "(I[II)V", 3, I(0x0D33), L(a), I(4));
    CHECK(strstr(thrown(), "IllegalArgumentException") != NULL);
    /* A shader: its source in as a String, its log and its source out as Strings. */
    shader = GL20("glCreateShader", "(I)I", 1, I(0x8B31)).i;
    CHECK(shader > 0);
    s = mg_dvm_new_string(vertex);
    GL20("glShaderSource", "(ILjava/lang/String;)V", 2, I(shader), L(s));
    GL20("glCompileShader", "(I)V", 1, I(shader));
    GL20("glGetShaderiv", "(II[II)V", 4, I(shader), I(0x8B81), L(a), I(0));
    CHECK(ints_of(a)[0] == 1);
    CHECK(strstr(text_of(GL20("glGetShaderInfoLog", "(I)Ljava/lang/String;", 1, I(shader)).l), "compiled") != NULL);
    CHECK(!strcmp(text_of(GL20("glGetShaderSource", "(I)Ljava/lang/String;", 1, I(shader)).l), vertex));
    GL20("glShaderSource", "(ILjava/lang/String;)V", 2, I(shader), L(NULL));
    CHECK(strstr(thrown(), "IllegalArgumentException") != NULL);
    program = GL20("glCreateProgram", "()I", 0).i;
    GL20("glAttachShader", "(II)V", 2, I(program), I(shader));
    GL20("glLinkProgram", "(I)V", 1, I(program));
    GL20("glGetProgramiv", "(II[II)V", 4, I(program), I(0x8B82), L(a), I(2));
    CHECK(ints_of(a)[2] == 1);
    CHECK(strstr(text_of(GL20("glGetProgramInfoLog", "(I)Ljava/lang/String;", 1, I(program)).l), "linked") != NULL);
    /* Names in as Strings; the active attribute's name out as a String, its size and type into arrays at their offsets. */
    CHECK(GL20("glGetAttribLocation", "(ILjava/lang/String;)I", 2, I(program), L(mg_dvm_new_string("aPosition"))).i == 0);
    CHECK(GL20("glGetUniformLocation", "(ILjava/lang/String;)I", 2, I(program), L(mg_dvm_new_string("uColor"))).i == 0);
    CHECK(GL20("glGetUniformLocation", "(ILjava/lang/String;)I", 2, I(program), L(mg_dvm_new_string("nothing"))).i == -1);
    {
        mg_jobj *size = ints(2), *type = ints(3);
        r = GL20("glGetActiveAttrib", "(II[II[II)Ljava/lang/String;", 6, I(program), I(0), L(size), I(1), L(type), I(2));
        CHECK(!strcmp(text_of(r.l), "aPosition") && ints_of(size)[1] == 1 && ints_of(type)[2] == 0x8B52);
        r = GL20("glGetActiveUniform", "(II[II[II)Ljava/lang/String;", 6, I(program), I(0), L(size), I(0), L(type), I(0));
        CHECK(!strcmp(text_of(r.l), "uColor") && ints_of(type)[0] == 0x8B52);
    }
    /* The generated form with a byte[] for the name. */
    {
        mg_jobj *length = ints(1), *size = ints(1), *type = ints(1), *name = mg_dvm_new_array("[B", 32);
        GL20("glGetActiveAttrib", "(III[II[II[II[BI)V", 11, I(program), I(0), I(30), L(length), I(0), L(size), I(0), L(type), I(0), L(name), I(2));
        CHECK(ints_of(length)[0] == 9 && !memcmp((const char *)name->u.arr.data + 2, "aPosition", 10));
    }
    /* A function this OpenGL ES does not have does nothing and says so once. */
    GL20("glSampleCoverage", "(FZ)V", 2, F(0.5f), Z(true));
    CHECK(!mg_dvm_pending());
    CHECK(EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0)).z);
    EGL("destroySurface", "(J)V", 1, J(surf));
    EGL("destroyContext", "(J)V", 1, J(x));
}

/*
 * What an app is told of the graphics processor (ndk/mg_gpuname.c), its OpenGL ES saying what the HP Elite x3's ANGLE says:
 * GLES20's and GLES10's glGetString "Adreno (TM) 530" by "Qualcomm", and the version and the shading language's version as
 * the OpenGL's own; the same through the function native code is given (the tests' own call, of no guest library's: told
 * as an app's code is); EGL_VENDOR "Android", as Android's EGL says it; and the stand-in's own strings, which no name of
 * Android's is known for, as they are.
 */
static void test_gpu_name(void)
{
    static const char angle_renderer[] = "ANGLE (Qualcomm, Qualcomm Adreno 530 (0x46363432) Direct3D11 vs_5_0 ps_5_0, D3D11-11.18.1052.29)";
    const u8 *(*native)(u32) = (const u8 *(*)(u32))mg_egl_resolve("glGetString");
    void *(*get_display)(void *) = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    const char *(*query)(void *, int) = (const char *(*)(void *, int))mg_egl_resolve("eglQueryString");
    const char *vendor;
    i64 x, surf;
    say("OpenGL ES from Java and from native code: the graphics processor named as Android names it");
    mg_gpu_forget();
    mg_gl_standin_set_strings("Google Inc. (Qualcomm)", angle_renderer);
    x = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    surf = EGL("createSurface", "(II)J", 2, I(16), I(16)).j;
    CHECK(x && surf);
    CHECK(EGL("makeCurrent", "(JJ)Z", 2, J(surf), J(x)).z);
    CHECK(!strcmp(text_of(GL20("glGetString", "(I)Ljava/lang/String;", 1, I(0x1F01)).l), "Adreno (TM) 530"));
    CHECK(!strcmp(text_of(GL20("glGetString", "(I)Ljava/lang/String;", 1, I(0x1F00)).l), "Qualcomm"));
    CHECK(!strcmp(text_of(call("GLES10", "glGetString", "(I)Ljava/lang/String;", 1, I(0x1F01)).l), "Adreno (TM) 530"));
    CHECK(!strcmp(text_of(GL20("glGetString", "(I)Ljava/lang/String;", 1, I(0x1F02)).l), "OpenGL ES 2.0 (stand-in)"));
    CHECK(!strcmp(text_of(GL20("glGetString", "(I)Ljava/lang/String;", 1, I(0x8B8C)).l), "OpenGL ES GLSL ES 1.00 (stand-in)"));
    CHECK(native && !strcmp((const char *)native(0x1F01), "Adreno (TM) 530") && !strcmp((const char *)native(0x1F00), "Qualcomm"));
    CHECK(native && !strcmp((const char *)native(0x1F02), "OpenGL ES 2.0 (stand-in)"));
    vendor = get_display && query ? query(get_display(NULL), 0x3053) : NULL;
    CHECK(vendor && !strcmp(vendor, "Android"));
    mg_gl_standin_set_strings(NULL, NULL);
    CHECK(!strcmp(text_of(GL20("glGetString", "(I)Ljava/lang/String;", 1, I(0x1F01)).l), "stand-in for OpenGL ES"));
    CHECK(!strcmp(text_of(GL20("glGetString", "(I)Ljava/lang/String;", 1, I(0x1F00)).l), "Megler"));
    CHECK(EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0)).z);
    EGL("destroySurface", "(J)V", 1, J(surf));
    EGL("destroyContext", "(J)V", 1, J(x));
}

/* java.nio: a direct buffer of floats from a ByteBuffer, with a position; a buffer over an array; one of neither kind. Only on libcore. */
static mg_jobj *jcall_static(const char *cls, const char *name, const char *sig, mg_jvalue arg)
{
    mg_jvalue r;
    r.j = 0;
    if (!mg_dvm_call_static(cls, name, sig, &arg, &r)) return NULL;
    return r.l;
}

static mg_jobj *jcall(mg_jobj *o, const char *name, const char *sig, mg_jvalue arg)
{
    mg_jvalue r;
    r.j = 0;
    if (!o || !mg_dvm_call_virtual(o, name, sig, &arg, &r)) return NULL;
    return r.l;
}

/*
 * A direct FloatBuffer as an app makes one (ByteBuffer.allocateDirect, the native order, asFloatBuffer), with the floats
 * written into its memory from here: FloatBuffer.put on a direct buffer is libcore's native code, which a PC does not run.
 */
static mg_jobj *direct_floats(const float *values, int n)
{
    mg_jobj *bb = jcall_static("java/nio/ByteBuffer", "allocateDirect", "(I)Ljava/nio/ByteBuffer;", I(n * 4)), *order, *fb;
    mg_jvalue none, address;
    none.j = address.j = 0;
    order = jcall_static("java/nio/ByteOrder", "nativeOrder", "()Ljava/nio/ByteOrder;", none);
    bb = jcall(bb, "order", "(Ljava/nio/ByteOrder;)Ljava/nio/ByteBuffer;", L(order));
    fb = jcall(bb, "asFloatBuffer", "()Ljava/nio/FloatBuffer;", none);
    if (!fb || !mg_dvm_get_field(bb, "address", &address) || !address.j) {
        say("  (no direct buffer: %s)", thrown());
        return NULL;
    }
    memcpy((void *)(mg_addr)address.j, values, (size_t)n * 4);
    return fb;
}

static void set_position(mg_jobj *buffer, int position)
{
    if (!jcall(buffer, "position", "(I)Ljava/nio/Buffer;", I(position))) {
        mg_dvm_clear_pending();
        jcall(buffer, "position", "(I)Ljava/nio/FloatBuffer;", I(position));
    }
}

static void test_buffers(void)
{
    /* A triangle over the left half of the surface, and the same one a vertex further on in a longer buffer. */
    static const float tri[6] = { -1, -1, 0, -1, -1, 1 };
    static const float later[8] = { 9, 9, -1, -1, 0, -1, -1, 1 };
    mg_jobj *fb, *bytes, *ib, *heap, *wrong, *a;
    mg_jvalue none;
    i64 x, surf;
    i32 shader, program;
    u8 *p;
    say("OpenGL ES from Java: java.nio buffers");
    if (!mg_dvm_class_exists("java/nio/ByteBuffer")) {
        say("  (not on the built-in java.lang: there is no java.nio)");
        return;
    }
    none.j = 0;
    x = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    surf = EGL("createSurface", "(II)J", 2, I(16), I(16)).j;
    CHECK(x && surf && EGL("makeCurrent", "(JJ)Z", 2, J(surf), J(x)).z);
    shader = GL20("glCreateShader", "(I)I", 1, I(0x8B31)).i;
    GL20("glShaderSource", "(ILjava/lang/String;)V", 2, I(shader), L(mg_dvm_new_string("attribute vec2 aPosition; uniform vec4 uColor;")));
    program = GL20("glCreateProgram", "()I", 0).i;
    GL20("glAttachShader", "(II)V", 2, I(program), I(shader));
    GL20("glLinkProgram", "(I)V", 1, I(program));
    GL20("glUseProgram", "(I)V", 1, I(program));
    GL20("glUniform4f", "(IFFFF)V", 5, I(0), F(1), F(1), F(0), F(1));
    GL20("glClearColor", "(FFFF)V", 4, F(0), F(0), F(1), F(1));
    GL20("glClear", "(I)V", 1, I(0x4000));
    /* A direct FloatBuffer made from a ByteBuffer in the native order: its address. */
    fb = direct_floats(tri, 6);
    CHECK(fb != NULL);
    thrown();
    GL20("glVertexAttribPointer", "(IIIZILjava/nio/Buffer;)V", 6, I(0), I(2), I(0x1406), Z(false), I(0), L(fb));
    GL20("glEnableVertexAttribArray", "(I)V", 1, I(0));
    GL20("glDrawArrays", "(III)V", 3, I(4), I(0), I(3));
    CHECK_HEX(mg_gl_standin_pixel(2, 2), 0xFFFF00FF);
    CHECK_HEX(mg_gl_standin_pixel(14, 14), 0x0000FFFF);
    /* Its position counts, in elements of its own kind: two floats on is one vertex on. */
    GL20("glClear", "(I)V", 1, I(0x4000));
    fb = direct_floats(later, 8);
    set_position(fb, 2);
    GL20("glVertexAttribPointer", "(IIIZILjava/nio/Buffer;)V", 6, I(0), I(2), I(0x1406), Z(false), I(0), L(fb));
    GL20("glDrawArrays", "(III)V", 3, I(4), I(0), I(3));
    CHECK_HEX(mg_gl_standin_pixel(2, 2), 0xFFFF00FF);
    CHECK(!mg_dvm_pending());
    /* A FloatBuffer over an array (FloatBuffer.wrap): the array's own memory. */
    GL20("glClear", "(I)V", 1, I(0x4000));
    a = mg_dvm_new_array("[F", 6);
    memcpy(a->u.arr.data, tri, sizeof(tri));
    heap = jcall_static("java/nio/FloatBuffer", "wrap", "([F)Ljava/nio/FloatBuffer;", L(a));
    GL20("glVertexAttribPointer", "(IIIZILjava/nio/Buffer;)V", 6, I(0), I(2), I(0x1406), Z(false), I(0), L(heap));
    GL20("glDrawArrays", "(III)V", 3, I(4), I(0), I(3));
    CHECK(heap && mg_gl_standin_pixel(2, 2) == 0xFFFF00FF);
    /* Pixels read back into a direct ByteBuffer, R, G, B, A, the bottom row first. */
    bytes = jcall_static("java/nio/ByteBuffer", "allocateDirect", "(I)Ljava/nio/ByteBuffer;", I(16 * 16 * 4));
    CHECK(bytes != NULL);
    GL20("glReadPixels", "(IIIIIILjava/nio/Buffer;)V", 7, I(0), I(0), I(16), I(16), I(0x1908), I(0x1401), L(bytes));
    {
        mg_jvalue address;
        address.j = 0;
        mg_dvm_get_field(bytes, "address", &address);
        p = (u8 *)(mg_addr)address.j;
        CHECK(p && p[0] == 255 && p[1] == 255 && p[2] == 0 && p[(15 * 16 + 15) * 4 + 2] == 255 && p[(15 * 16 + 15) * 4 + 0] == 0);
    }
    /* No buffer where C would write: Android's exception, and nothing written to nowhere. */
    GL20("glReadPixels", "(IIIIIILjava/nio/Buffer;)V", 7, I(0), I(0), I(16), I(16), I(0x1908), I(0x1401), L(NULL));
    CHECK(strstr(thrown(), "IllegalArgumentException") != NULL);
    /* An IntBuffer over an array for a value out, with a position. */
    a = ints(4);
    ib = jcall_static("java/nio/IntBuffer", "wrap", "([I)Ljava/nio/IntBuffer;", L(a));
    jcall(ib, "position", "(I)Ljava/nio/Buffer;", I(3));
    thrown();
    GL20("glGetIntegerv", "(ILjava/nio/IntBuffer;)V", 2, I(0x0D33), L(ib));
    CHECK(ints_of(a)[3] == 4096 && ints_of(a)[0] == 0);
    /* The forms with buffers for the active attribute's size and type. */
    {
        mg_jobj *size = jcall_static("java/nio/IntBuffer", "wrap", "([I)Ljava/nio/IntBuffer;", L(ints(1))), *type = jcall_static("java/nio/IntBuffer", "wrap", "([I)Ljava/nio/IntBuffer;", L(a));
        mg_jvalue r = GL20("glGetActiveAttrib", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", 4, I(program), I(0), L(size), L(type));
        CHECK(!strcmp(text_of(r.l), "aPosition") && ints_of(a)[0] == 0x8B50);
    }
    /* A buffer that is neither direct nor over an array of its own kind (a view of a heap ByteBuffer): Android's exception. */
    wrong = jcall(jcall_static("java/nio/ByteBuffer", "allocate", "(I)Ljava/nio/ByteBuffer;", I(64)), "asFloatBuffer", "()Ljava/nio/FloatBuffer;", none);
    GL20("glVertexAttribPointer", "(IIIZILjava/nio/Buffer;)V", 6, I(0), I(2), I(0x1406), Z(false), I(0), L(wrong));
    CHECK(wrong && strstr(thrown(), "Must use a native order direct Buffer") != NULL);
    /* A null buffer is NULL: glBufferData with no data. */
    {
        mg_jobj *names = ints(1);
        GL20("glGenBuffers", "(I[II)V", 3, I(1), L(names), I(0));
        GL20("glBindBuffer", "(II)V", 2, I(0x8892), I(ints_of(names)[0]));
        GL20("glBufferData", "(IILjava/nio/Buffer;I)V", 4, I(0x8892), I(24), L(NULL), I(0x88E4));
        CHECK(!mg_dvm_pending());
        GL20("glBindBuffer", "(II)V", 2, I(0x8892), I(0));
    }
    EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0));
    EGL("destroySurface", "(J)V", 1, J(surf));
    EGL("destroyContext", "(J)V", 1, J(x));
    thrown();
}

/* A GL frame of one colour, with a triangle over its top left (in OpenGL's terms: y up), into the current surface. */
static void draw_frame(i32 program, mg_jobj *fb, float r, float g, float b)
{
    GL20("glClearColor", "(FFFF)V", 4, F(r), F(g), F(b), F(1));
    GL20("glClear", "(I)V", 1, I(0x4000));
    if (!program) return;
    GL20("glUseProgram", "(I)V", 1, I(program));
    GL20("glUniform4f", "(IFFFF)V", 5, I(0), F(1), F(1), F(0), F(1));
    GL20("glVertexAttribPointer", "(IIIZILjava/nio/Buffer;)V", 6, I(0), I(2), I(0x1406), Z(false), I(0), L(fb));
    GL20("glEnableVertexAttribArray", "(I)V", 1, I(0));
    GL20("glDrawArrays", "(III)V", 3, I(4), I(0), I(3));
}

static i32 triangle_program(void)
{
    i32 shader = GL20("glCreateShader", "(I)I", 1, I(0x8B31)).i, program = GL20("glCreateProgram", "()I", 0).i;
    GL20("glShaderSource", "(ILjava/lang/String;)V", 2, I(shader), L(mg_dvm_new_string("attribute vec2 aPosition; uniform vec4 uColor;")));
    GL20("glAttachShader", "(II)V", 2, I(program), I(shader));
    GL20("glLinkProgram", "(I)V", 1, I(program));
    return program;
}

/*
 * The window: a views' picture of 64 x 48, opaque grey with a hole at (10, 8) 40 x 20 and, in the hole, row 20 black at half
 * alpha (a dimmed dialog's kind); a window surface of the hole's size under it.
 */
static void test_window(void)
{
    static const float top_left[6] = { -1, 1, 0, 1, -1, 0 };
    mg_jobj *view, *fb = NULL;
    u8 *views;
    i64 x, x3, surf, small;
    i32 program = 0;
    int pictures;
    say("OpenGL ES from Java: the window composed of the views and a surface's frame under them");
    memset(&W, 0, sizeof(W));
    mg_java_gl_start(64, 48, shown);
    views = views_picture(64, 48, 10, 8, 40, 20, 20);
    /* Before any window surface the views are not the compositor's business. */
    CHECK(!mg_java_gl_views(views, 64, 48, 64 * 4, k_all));
    view = mg_dvm_new("java/lang/Object", "()V", NULL);
    x = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    surf = EGL("createWindowSurface", "(Ljava/lang/Object;II)J", 3, L(view), I(40), I(20)).j;
    CHECK(x && surf && EGL("makeCurrent", "(JJ)Z", 2, J(surf), J(x)).z);
    if (mg_dvm_class_exists("java/nio/ByteBuffer")) {
        fb = direct_floats(top_left, 6);
        program = triangle_program();
    }
    /* A frame before the views have shown their hole is not shown. */
    draw_frame(program, fb, 1, 0.5f, 0);
    pictures = W.pictures;
    CHECK(EGL("swap", "(JJIIII)Z", 6, J(surf), J(x), I(0), I(0), I(0), I(0)).z);
    CHECK(W.pictures == pictures);
    /* The views say where the view is, and their picture comes: shown whole, the first time, and the frame under the hole. */
    EGL("place", "(Ljava/lang/Object;IIIII)V", 6, L(view), I(10), I(8), I(40), I(20), I(0));
    CHECK(mg_java_gl_views(views, 64, 48, 64 * 4, k_all));
    CHECK(W.pictures == pictures + 1 && W.part[0] == 0 && W.part[1] == 0 && W.part[2] == 64 && W.part[3] == 48);
    CHECK_HEX(window_pixel(5, 5), 0x808080);
    CHECK_HEX(window_pixel(45, 25), 0xFF8000);
    /* Half black over orange: the views' black plus 127/255 of the frame. */
    CHECK_HEX(window_pixel(45, 20), 0x7F4000);
    /* OpenGL's rows run bottom up: what it drew at the top left is at the view's top left, not its bottom. */
    if (program) {
        CHECK_HEX(window_pixel(11, 9), 0xFFFF00);
        CHECK_HEX(window_pixel(11, 26), 0xFF8000);
    }
    /* A new frame under unchanged views: shown as the view's rectangle alone. */
    draw_frame(program, fb, 0, 0.5f, 1);
    CHECK(EGL("swap", "(JJIIII)Z", 6, J(surf), J(x), I(10), I(8), I(40), I(20)).z);
    CHECK(W.part[0] == 10 && W.part[1] == 8 && W.part[2] == 50 && W.part[3] == 28);
    CHECK_HEX(window_pixel(45, 25), 0x0080FF);
    CHECK_HEX(window_pixel(5, 5), 0x808080);
    /* The views change in part (a rectangle over the hole's right end becomes opaque red): the frame stays under the rest. */
    {
        int yy, xx;
        i32 part[4] = { 40, 10, 50, 15 };
        for (yy = 10; yy < 15; yy++)
            for (xx = 40; xx < 50; xx++) {
                u8 *q = views + ((size_t)yy * 64 + (size_t)xx) * 4;
                q[0] = 0;
                q[1] = 0;
                q[2] = 255;
                q[3] = 255;
            }
        CHECK(mg_java_gl_views(views, 64, 48, 64 * 4, part));
        CHECK(W.part[0] == 40 && W.part[1] == 10 && W.part[2] == 50 && W.part[3] == 15);
        CHECK_HEX(window_pixel(45, 12), 0xFF0000);
        CHECK_HEX(window_pixel(30, 12), 0x0080FF);
        draw_frame(program, fb, 0, 1, 0);
        EGL("swap", "(JJIIII)Z", 6, J(surf), J(x), I(10), I(8), I(40), I(20));
        CHECK_HEX(window_pixel(45, 12), 0xFF0000);
        CHECK_HEX(window_pixel(30, 12), 0x00FF00);
    }
    /*
     * ANGLE's programs kept on disk (mg_egl.c, EGL_ANDROID_blob_cache, which the stand-in lists): given their functions when
     * the app has a data folder, they keep a program and find it again.
     */
    {
        const char *data = megler_data_dir();
        if (data && *data) CHECK(mg_gl_standin_blob_given());
        CHECK(mg_gl_standin_blob_check() == 0);
    }
    /* The app's own framebuffer and (OpenGL ES 3) pack buffer bound at the swap: the frame is still the surface's, and both are bound after. */
    mg_gl_standin_reset(false, false);
    mg_java_gl_reset();
    x3 = EGL("createContext", "(IJ)J", 2, I(3), J(0)).j;
    CHECK(x3 && EGL("makeCurrent", "(JJ)Z", 2, J(surf), J(x3)).z);
    {
        mg_jobj *a = ints(2);
        if (fb) program = triangle_program();
        draw_frame(program, fb, 1, 0, 1);
        GL20("glGenBuffers", "(I[II)V", 3, I(1), L(a), I(0));
        GL20("glBindBuffer", "(II)V", 2, I(0x88EB), I(ints_of(a)[0]));
        if (fb) GL20("glBufferData", "(IILjava/nio/Buffer;I)V", 4, I(0x88EB), I(64), L(NULL), I(0x88E4));
        GL20("glBindFramebuffer", "(II)V", 2, I(0x8D40), I(5));
        CHECK(EGL("swap", "(JJIIII)Z", 6, J(surf), J(x3), I(10), I(8), I(40), I(20)).z);
        CHECK_HEX(window_pixel(30, 25), 0xFF00FF);
        GL20("glGetIntegerv", "(I[II)V", 3, I(0x8CA6), L(a), I(1));
        CHECK(ints_of(a)[1] == 5);
        GL20("glGetIntegerv", "(I[II)V", 3, I(0x88ED), L(a), I(1));
        CHECK(ints_of(a)[1] == ints_of(a)[0]);
        GL20("glBindFramebuffer", "(II)V", 2, I(0x8D40), I(0));
        GL20("glBindBuffer", "(II)V", 2, I(0x88EB), I(0));
    }
    /* That frame was read back as R, G, B, A (this stand-in lists no GL_EXT_read_format_bgra now): the same colours. */
    if (program) CHECK_HEX(window_pixel(11, 9), 0xFFFF00);
    /* A surface of half the view's size is scaled into it. */
    small = EGL("createWindowSurface", "(Ljava/lang/Object;II)J", 3, L(view), I(20), I(10)).j;
    CHECK(small && EGL("makeCurrent", "(JJ)Z", 2, J(small), J(x3)).z);
    GL20("glViewport", "(IIII)V", 4, I(0), I(0), I(20), I(10));
    if (fb) program = triangle_program();
    draw_frame(program, fb, 0, 0, 1);
    EGL("swap", "(JJIIII)Z", 6, J(small), J(x3), I(10), I(8), I(40), I(20));
    CHECK_HEX(window_pixel(48, 26), 0x0000FF);
    if (program) {
        /* The triangle's top left corner covers frame pixels (0..9, 9) and so the view's (10..29, 8..9). */
        CHECK_HEX(window_pixel(11, 8), 0xFFFF00);
        CHECK_HEX(window_pixel(12, 9), 0xFFFF00);
    }
    /* A partial update at the last column changes the row classification.
     * Re-sampling a clipped row must use the layer's original x origin. */
    {
        const i32 edge[] = {49, 25, 50, 26};
        u8 *alpha = views + (25 * 64 + 49) * 4 + 3;
        *alpha = 128;
        CHECK(mg_java_gl_views(views, 64, 48, 64 * 4, edge));
        CHECK_HEX(window_pixel(49, 25), 0x00007F);
        CHECK_HEX(window_pixel(48, 25), 0x0000FF);
        *alpha = 0;
        CHECK(mg_java_gl_views(views, 64, 48, 64 * 4, edge));
        CHECK_HEX(window_pixel(49, 25), 0x0000FF);
    }
    /* The view moves (the views' next picture has its hole elsewhere): the old place is the views' again, the new one the frame's. */
    free(views);
    views = views_picture(64, 48, 20, 24, 40, 20, -1);
    EGL("place", "(Ljava/lang/Object;IIIII)V", 6, L(view), I(20), I(24), I(40), I(20), I(0));
    CHECK(mg_java_gl_views(views, 64, 48, 64 * 4, k_all));
    CHECK_HEX(window_pixel(12, 10), 0x808080);
    CHECK_HEX(window_pixel(55, 40), 0x0000FF);
    /* The view loses its surface: what was under the hole is gone. */
    EGL("forget", "(Ljava/lang/Object;)V", 1, L(view));
    CHECK_HEX(window_pixel(55, 40), 0x000000);
    pictures = W.pictures;
    EGL("swap", "(JJIIII)Z", 6, J(small), J(x3), I(20), I(24), I(40), I(20));
    CHECK(W.pictures == pictures);
    EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0));
    EGL("destroySurface", "(J)V", 1, J(small));
    EGL("destroySurface", "(J)V", 1, J(surf));
    EGL("destroyContext", "(J)V", 1, J(x3));
    EGL("destroyContext", "(J)V", 1, J(x));
    free(views);
    thrown();
}

/* A thread that swaps a surface's frames while the views change on the calling thread: the window's lock between them. */
static struct {
    i64 x, surf;
    volatile i32 frames, done;
} G;

static MG_HOSTCB void swapping(void *arg)
{
    int i;
    (void)arg;
    mg_dvm_self();
    EGL("makeCurrent", "(JJ)Z", 2, J(G.surf), J(G.x));
    for (i = 0; i < 40; i++) {
        GL20("glClearColor", "(FFFF)V", 4, F(0), F(1), F(0), F(1));
        GL20("glClear", "(I)V", 1, I(0x4000));
        EGL("swap", "(JJIIII)Z", 6, J(G.surf), J(G.x), I(0), I(0), I(64), I(48));
        mg_atomic_add(&G.frames, 1);
    }
    EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0));
    mg_atomic_xchg(&G.done, 1);
}

static void test_two_threads(void)
{
    mg_jobj *view = mg_dvm_new("java/lang/Object", "()V", NULL);
    u8 *views = views_picture(64, 48, 0, 0, 32, 48, -1);
    mg_thread *t;
    int i, tries;
    say("OpenGL ES from Java: a GL thread swapping while the views change on another");
    memset(&W, 0, sizeof(W));
    memset(&G, 0, sizeof(G));
    mg_java_gl_start(64, 48, shown);
    G.x = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    G.surf = EGL("createWindowSurface", "(Ljava/lang/Object;II)J", 3, L(view), I(64), I(48)).j;
    EGL("place", "(Ljava/lang/Object;IIIII)V", 6, L(view), I(0), I(0), I(64), I(48), I(0));
    t = mg_thread_start(swapping, NULL, 1u << 20, "gl-test");
    CHECK(t != NULL);
    for (i = 0; i < 100 && t; i++) {
        i32 part[4];
        part[0] = i % 64;
        part[1] = 0;
        part[2] = part[0] + 1;
        part[3] = 48;
        mg_java_gl_views(views, 64, 48, 64 * 4, i ? part : k_all);
        mg_sleep_ns(3000000ull);
    }
    for (tries = 0; tries < 500 && !G.done; tries++) mg_sleep_ns(10000000ull);
    if (t) mg_thread_join(t);
    CHECK(G.done && G.frames == 40);
    /* The views' left half is the hole: green there, grey on the right. */
    mg_java_gl_views(views, 64, 48, 64 * 4, k_all);
    CHECK_HEX(window_pixel(5, 5), 0x00FF00);
    CHECK_HEX(window_pixel(40, 5), 0x808080);
    EGL("destroySurface", "(J)V", 1, J(G.surf));
    EGL("destroyContext", "(J)V", 1, J(G.x));
    free(views);
    thrown();
}

/*
 * A SurfaceView's window drawn by native code's render thread, DAVA's way: World of Tanks Blitz makes its window's surface
 * and context on one thread, makes the surface current once on its render thread, and swaps there frame after frame with
 * nothing made current between (core/tests/guest/t_eglswap.c, run from guest code where the build runs it, and the same
 * from here where it does not -- MSVC's build). The window is one of a SurfaceView's, as ANativeWindow_fromSurface gives
 * one (drivers/mg_java_ndk.c): its EGL surfaces are mg_java_gl.c's on the view, shown by a shell that takes the frames.
 * Twice: with the stand-in's surfaces shared as Mesa's are, without a keyed mutex -- each frame then goes to the shell
 * from three pbuffers in turn, and every swap from the second on makes the next one current, through the layer's own
 * eglMakeCurrent -- and as ANGLE's are, with one: each frame handed over from the surface itself. Halfway the window is
 * made smaller, and the swap after makes the app's surface stand for a new one of that size. Every swap goes through, the
 * app's surface is still the render thread's current one after, and the shell is given the frames in order -- on Mesa a
 * frame later, the one at the resize dropped. Before the layer kept its books through its own make-current (mg_egl.c,
 * stood_for), the third swap on Mesa and every one after were refused, EGL_BAD_SURFACE ("not current on this thread"), and
 * the shell was given one frame: the frozen screen of World of Tanks Blitz on Mesa (0.1.0.836 to 841).
 */
static const char *t_guest_dir;

void mg_gl_tests_set_guest_dir(const char *dir) { t_guest_dir = dir; }

static struct {
    mg_nwindow window;
    mg_jobj *view;
    volatile i32 width, height;
    volatile i32 frames, reds[64], last_w, last_h, out_of_order;
    volatile u32 last_px;              /* the last frame's first pixel, 0xRRGGBBAA */
    void *shares[8];
    volatile i32 nshares;
    bool reject;
} DV;

static void dv_size(const mg_nwindow *w, int *width, int *height)
{
    (void)w;
    *width = DV.width;
    *height = DV.height;
}

static bool dv_valid(const mg_nwindow *w) { (void)w; return true; }
static void *dv_egl_create(mg_nwindow *w, void *const *configs, int count) { (void)w; return mg_java_gl_window_surface(DV.view, DV.width, DV.height, configs, count); }
static void *dv_egl_handle(void *p, int *width, int *height) { return mg_java_gl_window_handle(p, width, height); }

/* As mg_java_ndk.c's swap of a window on a view: the frame to the view's layer, the surface made again where the window's size changed. */
#if MG_MOBILE_GRAPHICS
static bool dv_egl_swap(void *p)
{
    mg_java_gl_window_swap(p, DV.width, DV.height);
    return true;
#else
static i32 dv_egl_swap(void *p)
{
    return mg_java_gl_window_swap(p, DV.width, DV.height, 0, NULL);
#endif
}

static void dv_egl_destroy(void *p) { mg_java_gl_window_destroy(p); }

static const mg_nwindow_ops k_dava_window = { dv_size, dv_valid, NULL, NULL, dv_egl_create, dv_egl_handle, dv_egl_swap, dv_egl_destroy, NULL, NULL };

/* The shell: each frame's red (its number), its size, the textures it came from; keyed where the surface has a mutex. */
static MEGLER_CB bool dv_gl_frame(void *user, int layer, void *share, int width, int height)
{
    const u8 *rgba;
    int w, h, i;
    bool keyed;
    (void)user;
    (void)layer;
    if (!share) return true;
    if (DV.reject) return false;
    keyed = mg_gl_standin_keyed(share, true);
    if (mg_gl_standin_shared(share, &rgba, &w, &h) && w > 0 && h > 0) {
        i32 n = DV.frames;
        if (n > 0 && rgba[0] <= (u8)DV.reds[(n - 1) % 64]) DV.out_of_order++;
        DV.reds[n % 64] = rgba[0];
        DV.frames = n + 1;
        DV.last_w = width;
        DV.last_h = height;
        DV.last_px = (u32)rgba[0] << 24 | (u32)rgba[1] << 16 | (u32)rgba[2] << 8 | rgba[3];
    }
    if (keyed) mg_gl_standin_keyed(share, false);
    for (i = 0; i < DV.nshares && DV.shares[i] != share; i++) {}
    if (i == DV.nshares && i < (int)MG_COUNT(DV.shares)) DV.shares[DV.nshares++] = share;
    return true;
}

static MEGLER_CB void dv_gl_place(void *user, int layer, int x, int y, int width, int height, int flags)
{
    (void)user, (void)layer, (void)x, (void)y, (void)width, (void)height, (void)flags;
}

static MEGLER_CB bool dv_present(void *user, void *canvas, int x, int y, int width, int height)
{
    (void)user, (void)canvas, (void)x, (void)y, (void)width, (void)height;
    return true;
}

enum { DAVA_FRAMES = 12, DAVA_RESIZE_AT = 6 };

/* After each swap on the render thread: the window made smaller after the one at DAVA_RESIZE_AT. */
static void dava_after_swap(int frame)
{
    if (frame != DAVA_RESIZE_AT) return;
    DV.width = 32;
    DV.height = 24;
    DV.window.width = 32;
    DV.window.height = 24;
}

#if !MG_GUEST_CODE
/* t_dava_run (core/tests/guest/t_eglswap.c) where no guest code runs: the same calls, through what a guest is given. */
typedef struct dava_host {
    void *d, *surf, *ctx, *loader_ctx;
    volatile i32 loader_up, render_done;
    int *out;
} dava_host;

static struct {
    void *(*get_display)(void *);
    unsigned (*initialize)(void *, int *, int *);
    unsigned (*choose)(void *, const int *, void **, int, int *);
    void *(*window_surface)(void *, void *, void *, const int *);
    void *(*context)(void *, void *, void *, const int *);
    unsigned (*make)(void *, void *, void *, void *);
    unsigned (*swap)(void *, void *);
    void *(*current)(int);
    int (*error)(void);
    unsigned (*destroy_surface)(void *, void *);
    unsigned (*destroy_context)(void *, void *);
    void (*clear_color)(float, float, float, float);
    void (*clear)(u32);
} DH;

static MG_HOSTCB void dava_host_loader(void *p)
{
    dava_host *v = (dava_host *)p;
    v->out[6] = DH.make(v->d, NULL, NULL, v->loader_ctx) != 0;
    mg_atomic_xchg(&v->loader_up, 1);
    while (!v->render_done) mg_sleep_ns(1000000ull);
    DH.make(v->d, NULL, NULL, NULL);
}

static MG_HOSTCB void dava_host_render(void *p)
{
    dava_host *v = (dava_host *)p;
    int n;
    if (!DH.make(v->d, v->surf, v->surf, v->ctx)) {
        v->out[2] = DH.error();
        return;
    }
    for (n = 1; n <= DAVA_FRAMES; n++) {
        DH.clear_color((float)n / 255.0f, 128.0f / 255.0f, 0, 1);
        DH.clear(0x4000);
        if (!DH.swap(v->d, v->surf)) {
            v->out[1] = n;
            v->out[2] = DH.error();
            break;
        }
        v->out[0]++;
        dava_after_swap(n);
    }
    v->out[3] = DH.current(0x3059) == v->surf;
    v->out[4] = DH.current(0x305A) == v->surf;
    DH.make(v->d, NULL, NULL, NULL);
}

static int dava_host_run(void *window, int *out)
{
    static const int attribs[] = { 0x3033, 4, 0x3040, 0x40, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3025, 24, 0x3038 };
    static const int es3[] = { 0x3098, 3, 0x3038 };
    dava_host v;
    void *config = NULL;
    mg_thread *loader, *render;
    int n = 0;
    memset(&v, 0, sizeof(v));
    memset(out, 0, 7 * sizeof(int));
    v.out = out;
    DH.get_display = (void *(*)(void *))mg_egl_resolve("eglGetDisplay");
    DH.initialize = (unsigned (*)(void *, int *, int *))mg_egl_resolve("eglInitialize");
    DH.choose = (unsigned (*)(void *, const int *, void **, int, int *))mg_egl_resolve("eglChooseConfig");
    DH.window_surface = (void *(*)(void *, void *, void *, const int *))mg_egl_resolve("eglCreateWindowSurface");
    DH.context = (void *(*)(void *, void *, void *, const int *))mg_egl_resolve("eglCreateContext");
    DH.make = (unsigned (*)(void *, void *, void *, void *))mg_egl_resolve("eglMakeCurrent");
    DH.swap = (unsigned (*)(void *, void *))mg_egl_resolve("eglSwapBuffers");
    DH.current = (void *(*)(int))mg_egl_resolve("eglGetCurrentSurface");
    DH.error = (int (*)(void))mg_egl_resolve("eglGetError");
    DH.destroy_surface = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroySurface");
    DH.destroy_context = (unsigned (*)(void *, void *))mg_egl_resolve("eglDestroyContext");
    DH.clear_color = (void (*)(float, float, float, float))mg_egl_resolve("glClearColor");
    DH.clear = (void (*)(u32))mg_egl_resolve("glClear");
    v.d = DH.get_display(NULL);
    DH.initialize(v.d, NULL, NULL);
    if (!DH.choose(v.d, attribs, &config, 1, &n) || n < 1) return 0;
    v.surf = DH.window_surface(v.d, config, window, NULL);
    v.ctx = DH.context(v.d, config, NULL, es3);
    v.loader_ctx = v.ctx ? DH.context(v.d, config, v.ctx, es3) : NULL;
    out[5] = v.surf && v.ctx && v.loader_ctx && DH.make(v.d, v.surf, v.surf, v.ctx) && DH.make(v.d, NULL, NULL, NULL);
    if (!out[5]) return 0;
    loader = mg_thread_start(dava_host_loader, &v, 1u << 20, "dava-loader");
    if (!loader) return -1;
    while (!v.loader_up) mg_sleep_ns(1000000ull);
    render = mg_thread_start(dava_host_render, &v, 1u << 20, "dava-render");
    if (render) mg_thread_join(render);
    mg_atomic_xchg(&v.render_done, 1);
    mg_thread_join(loader);
    DH.destroy_surface(v.d, v.surf);
    DH.destroy_context(v.d, v.loader_ctx);
    DH.destroy_context(v.d, v.ctx);
    return render ? 0 : -1;
}
#endif

#if MG_MOBILE_GRAPHICS
static void dava_window(bool mesa)
#else
static void dava_window(bool mesa, bool timeout)
#endif
{
    static megler_gfx_host host;
    const megler_gfx_host *was = mg_java_gl_shell();
    int out[7], rc = -2, last;
    mg_gl_standin_stats before, after;
    const char *how = "from the tests' own code";
    memset(&DV, 0, sizeof(DV));
    memset(out, 0, sizeof(out));
    memset(&host, 0, sizeof(host));
    host.gl_frame = dv_gl_frame;
    host.gl_place = dv_gl_place;
    host.present = dv_present;
    mg_gl_standin_reset(true, false);
    mg_gl_standin_set_mesa_sharing(mesa);
#if !MG_MOBILE_GRAPHICS
    if (timeout) mg_gl_standin_timeout_fence_at(2);
#endif
    mg_java_gl_reset();
    mg_java_gl_set_shell(&host);
    mg_java_gl_start(64, 48, shown);
    DV.view = mg_dvm_new("java/lang/Object", "()V", NULL);
    DV.width = DV.window.width = 64;
    DV.height = DV.window.height = 48;
    DV.window.refs = 1;
    DV.window.format = 1;
    DV.window.ops = &k_dava_window;
    mg_gl_standin_stats_get(&before);
#if MG_GUEST_CODE
    {
        char *path = t_guest_dir ? mg_sprintf("%s/libt_eglswap.so", t_guest_dir) : NULL;
        mg_stat st;
        /* (By its name, in the folder the guest tests' loader searches: mg_tests.c, test_guest.) */
        mg_lib *lib = path && mg_path_stat(path, &st, NULL) ? mg_ld_load("libt_eglswap.so") : NULL;
        void *run = lib && mg_ld_init(lib) ? mg_ld_sym(lib, "t_dava_run") : NULL;
        if (!run) say("  (no libt_eglswap.so in %s: tools/build-guest.sh makes it; nothing drawn from guest code)", t_guest_dir ? t_guest_dir : "(no folder)");
        else rc = MG_GFN(int (*)(void *, int, void (*)(int), int *), run)(&DV.window, DAVA_FRAMES, dava_after_swap, out);
        how = "from guest code";
        free(path);
    }
#else
    rc = dava_host_run(&DV.window, out);
#endif
    if (rc == -2) goto end;
    mg_gl_standin_stats_get(&after);
    say("  the stand-in: %d clears (%d dropped, %d stale), the last clear colour %.3f %.3f %.3f %.3f; the last frame's first pixel %08x",
        (int)(after.clears - before.clears), (int)(after.dropped - before.dropped), (int)(after.stale - before.stale), (double)after.clear[0],
        (double)after.clear[1], (double)after.clear[2], (double)after.clear[3], (unsigned)DV.last_px);
    last = DV.frames > 0 ? DV.reds[(DV.frames - 1) % 64] : 0;
    say("  %s, %s: %d of %d swaps through (refused at %d, error 0x%x), the window's surface current after %d/%d; the shell given %d frames "
        "from %d textures, the last %d at %dx%d, %d out of order",
        mesa ? "Mesa's way (no keyed mutex: three pbuffers in turn)" : "ANGLE's way (a keyed mutex)", how, out[0], DAVA_FRAMES, out[1],
        (unsigned)out[2], out[3], out[4], (int)DV.frames, (int)DV.nshares, last, (int)DV.last_w, (int)DV.last_h, (int)DV.out_of_order);
    CHECK(rc == 0 && out[5] && out[6]);
    CHECK(out[0] == DAVA_FRAMES && out[1] == 0);
    CHECK_HEX((u32)out[2], 0);
    CHECK(out[3] && out[4]);
    CHECK(DV.out_of_order == 0);
#if !MG_MOBILE_GRAPHICS
    if (timeout) {
        /* Wait one delivered frame 1. Wait two failed: frame 2 must never reach the shared-texture consumer. */
        CHECK(DV.frames == 1 && last == 1);
        CHECK(DV.nshares == 1);
        CHECK(after.reads > before.reads);
        goto end;
    }
#endif
    CHECK(DV.last_w == 32 && DV.last_h == 24);
    if (mesa) {
        /* A frame later (the last still in its pbuffer), the one swapped as the window was resized dropped with its pbuffers. */
        CHECK(DV.frames >= DAVA_FRAMES - 3 && last == DAVA_FRAMES - 1);
        CHECK(DV.nshares >= 4);
    } else {
        CHECK(DV.frames == DAVA_FRAMES && last == DAVA_FRAMES);
        CHECK(DV.nshares == 2);
    }
end:
    mg_java_gl_set_shell(was);
    mg_gl_standin_reset(true, false);
    mg_java_gl_reset();
    thrown();
}

// Exercise the Java ES2 path independently of the native EGL guest fixture.
// Use an oversized surface cropped at both edges, as in portrait games.
static void test_shared_surface(void)
{
    megler_gfx_host host = {0};
    const megler_gfx_host *was = mg_java_gl_shell();
    mg_gl_standin_stats before, after;
    mg_jobj *view = mg_dvm_new("java/lang/Object", "()V", NULL);
    i64 x, surf;
    say("OpenGL ES 2: shared SurfaceView and a rejected frame");
    memset(&DV, 0, sizeof(DV));
    host.gl_frame = dv_gl_frame;
    host.gl_place = dv_gl_place;
    host.present = dv_present;
    mg_gl_standin_reset(true, false);
    mg_java_gl_reset();
    mg_java_gl_set_shell(&host);
    mg_java_gl_start(48, 80, shown);
    x = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    surf = EGL("createWindowSurface", "(Ljava/lang/Object;II)J", 3, L(view), I(48), I(85)).j;
    CHECK(EGL("makeCurrent", "(JJ)Z", 2, J(surf), J(x)).z);
    EGL("place", "(Ljava/lang/Object;IIIII)V", 6, L(view), I(0), I(-2), I(48), I(85), I(0));
    mg_java_gl_views_shown();
    mg_gl_standin_stats_get(&before);
    for (int i = 1; i <= 6; ++i) {
        GL20("glClearColor", "(FFFF)V", 4, F((float)i / 6), F(0), F(0), F(1));
        GL20("glClear", "(I)V", 1, I(0x4000));
        CHECK(EGL("swap", "(JJIIII)Z", 6, J(surf), J(x), I(0), I(-2), I(48), I(85)).z);
    }
    mg_gl_standin_stats_get(&after);
    CHECK(after.reads == before.reads && !mg_java_gl_composing());
    CHECK(DV.frames == 6 && DV.out_of_order == 0 && DV.nshares == 1);
    CHECK(DV.last_w == 48 && DV.last_h == 85);
    CHECK_HEX(DV.last_px, 0xFF0000FF);

    // Failure must show the current frame by readback on this very swap.
    DV.reject = true;
    GL20("glClearColor", "(FFFF)V", 4, F(0), F(1), F(0), F(1));
    GL20("glClear", "(I)V", 1, I(0x4000));
    CHECK(EGL("swap", "(JJIIII)Z", 6, J(surf), J(x), I(0), I(-2), I(48), I(85)).z);
    mg_gl_standin_stats_get(&after);
    CHECK(after.reads == before.reads + 1 && mg_java_gl_composing());
    CHECK(DV.frames == 6 && W.width == 48 && W.height == 80);
    if (W.width == 48 && W.height == 80) {
        CHECK_HEX(window_pixel(0, 0), 0x00FF00);
        CHECK_HEX(window_pixel(47, 79), 0x00FF00);
    }
    EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0));
    EGL("destroySurface", "(J)V", 1, J(surf));
    EGL("destroyContext", "(J)V", 1, J(x));
    mg_java_gl_set_shell(was);
    mg_java_gl_reset();
    free(W.pixels);
    memset(&W, 0, sizeof(W));
    thrown();
}

#ifdef MG_WP81
static int uploaded, snapshots;
static bool readable_overlay;

static bool slow_upload(int index, const void *pixels, int w, int h, bool bgra)
{
    (void)bgra;
    if (index || !pixels || w != 48 || h != 85) return false;
    ++uploaded;
    mg_sleep_ns(6000000);
    return true;
}

static bool snapshot_overlay(void *pixels, int w, int h)
{
    ++snapshots;
    if (!readable_overlay || w != 48 || h != 80) return false;
    memset(pixels, 0, 4 * w * h);
    memset(pixels, 255, 4 * w);    /* covered row */
    ((u32 *)pixels)[w] = 0xff0000ff; /* opaque blue in a mixed row */
    return true;
}

static void test_adaptive_upload(bool readable)
{
    megler_gfx_host host = {0};
    const megler_gfx_host *was = mg_java_gl_shell();
    mg_jobj *view = mg_dvm_new("java/lang/Object", "()V", NULL);
    i64 x, surf;
    say("OpenGL ES 2: sustained upload cost, retained overlay %s", readable ? "readable" : "unavailable");
    uploaded = snapshots = 0;
    readable_overlay = readable;
    host.gl_frame = dv_gl_frame;
    host.gl_place = dv_gl_place;
    host.present = dv_present;
    mg_gl_standin_reset(true, false);
    mg_gl_standin_no_sharing();
    mg_java_gl_reset();
    mg_java_gl_set_shell(&host);
    mg_wp81_set_gl_upload(slow_upload, snapshot_overlay);
    mg_java_gl_start(48, 80, shown);
    x = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    surf = EGL("createWindowSurface", "(Ljava/lang/Object;II)J", 3, L(view), I(48), I(85)).j;
    CHECK(EGL("makeCurrent", "(JJ)Z", 2, J(surf), J(x)).z);
    EGL("place", "(Ljava/lang/Object;IIIII)V", 6, L(view), I(0), I(-2), I(48), I(85), I(0));
    CHECK(mg_java_gl_views_shown());
    for (int i = 0; i < 63; ++i) {
        GL20("glClearColor", "(FFFF)V", 4, F(0), F(1), F(0), F(1));
        GL20("glClear", "(I)V", 1, I(0x4000));
        CHECK(EGL("swap", "(JJIIII)Z", 6, J(surf), J(x), I(0), I(-2), I(48), I(85)).z);
        if (i == 59) CHECK(!mg_java_gl_composing());
    }
    CHECK(snapshots == 1 && uploaded == (readable ? 60 : 63));
    CHECK(mg_java_gl_composing() == readable);
    if (readable && W.pixels) {
        CHECK_HEX(window_pixel(47, 0), 0xffffff);
        CHECK_HEX(window_pixel(0, 1), 0x0000ff);
        CHECK_HEX(window_pixel(1, 1), 0x00ff00);
        CHECK_HEX(window_pixel(47, 79), 0x00ff00);
    }
    CHECK(!readable || W.pictures == 3);
    EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0));
    EGL("destroySurface", "(J)V", 1, J(surf));
    EGL("destroyContext", "(J)V", 1, J(x));
    mg_wp81_set_gl_upload(NULL, NULL);
    mg_java_gl_set_shell(was);
    mg_gl_standin_reset(true, false);
    mg_java_gl_reset();
    free(W.pixels);
    memset(&W, 0, sizeof(W));
    thrown();
}
#endif

static void test_dava_window(void)
{
    say("OpenGL ES on a SurfaceView's window from native code: a render thread that makes its surface current once and swaps on and on (DAVA's, World of Tanks Blitz)");
#if MG_MOBILE_GRAPHICS
    dava_window(true);
    dava_window(false);
#else
    dava_window(true, false);
    dava_window(false, false);
    say("  a timed-out producer fence must switch the surface to readback");
    dava_window(true, true);
#endif
}

/*
 * What a swap costs at a phone's size: a window of 720 x 1280, a GLSurfaceView of 720 x 1182 under it (AIDA64's main
 * screen), a hole over all of it but a row of text across it, swapped thirty times. Measured here with the stand-in's
 * read-back, which is a copy of memory: the phone's is ANGLE's, and its log says that one.
 */
static void test_cost(void)
{
    mg_jobj *view = mg_dvm_new("java/lang/Object", "()V", NULL);
    u8 *views;
    mg_java_gl_stats a, b;
    i64 x, surf;
    int i, y, xx;
    u64 t0, t1;
    say("OpenGL ES from Java: what a swap costs at 720 x 1280");
    memset(&W, 0, sizeof(W));
    mg_gl_standin_reset(true, false);
    mg_java_gl_reset();
    mg_java_gl_start(720, 1280, shown);
    views = views_picture(720, 1280, 0, 98, 720, 1182, -1);
    /* A line of text over the GL view: rows where views and frame mix. */
    for (y = 400; y < 440; y++)
        for (xx = 40; xx < 680; xx += 3) views[((size_t)y * 720 + (size_t)xx) * 4 + 3] = 255;
    x = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    surf = EGL("createWindowSurface", "(Ljava/lang/Object;II)J", 3, L(view), I(720), I(1182)).j;
    EGL("makeCurrent", "(JJ)Z", 2, J(surf), J(x));
    EGL("place", "(Ljava/lang/Object;IIIII)V", 6, L(view), I(0), I(98), I(720), I(1182), I(0));
    t0 = mg_time_monotonic_ns();
    mg_java_gl_views(views, 720, 1280, 720 * 4, k_all);
    t1 = mg_time_monotonic_ns();
    mg_java_gl_get_stats(&a);
    for (i = 0; i < 30; i++) {
        GL20("glClearColor", "(FFFF)V", 4, F(0), F((float)i / 30), F(1), F(1));
        GL20("glClear", "(I)V", 1, I(0x4000));
        EGL("swap", "(JJIIII)Z", 6, J(surf), J(x), I(0), I(98), I(720), I(1182));
    }
    mg_java_gl_get_stats(&b);
    CHECK(b.swaps - a.swaps == 30 && b.shown - a.shown == 30);
    CHECK_HEX(window_pixel(700, 1200), 0x00F7FF);
    say("  a swap's own work %.2f ms: reading back %.2f (the stand-in's: a copy), composing %.2f, the shell's copy %.2f; the views' picture "
        "composed over it %.2f ms",
        (double)((b.read_ns - a.read_ns) + (b.compose_ns - a.compose_ns) + (b.show_ns - a.show_ns)) / 30e6, (double)(b.read_ns - a.read_ns) / 30e6,
        (double)(b.compose_ns - a.compose_ns) / 30e6, (double)(b.show_ns - a.show_ns) / 30e6, (double)(t1 - t0) / 1e6);
    EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0));
    EGL("destroySurface", "(J)V", 1, J(surf));
    EGL("destroyContext", "(J)V", 1, J(x));
    free(views);
    thrown();
}

/*
 * Turns (mg_egl.c): two threads, each with a context of the app's display current, clear at once, one through what guests
 * are given (mg_egl_resolve) and one through what the layer's Java natives are (mg_egl_host). The stand-in counts a clear
 * that came while another was still in it, and one of a context other than the one made current last (what ANGLE's
 * renderer draws wrong with, or through a null pointer): none of either, and the threads' contexts made current again in
 * between. The thunks are those of every build whose convention is Android's (MG_GUEST_CODE); elsewhere nothing is checked.
 */
typedef struct turn_side {
    void *d, *ctx;
    bool host;
    int clears;
    volatile i32 ready;                /* 1: its context current; -1: it could not be */
    volatile i32 done;
} turn_side;
static volatile i32 g_turn_go;

static MG_HOSTCB void turn_clearing(void *p)
{
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    typedef void (*clear_fn)(u32);
    turn_side *s = (turn_side *)p;
    make_fn make = (make_fn)(s->host ? mg_egl_host("eglMakeCurrent") : mg_egl_resolve("eglMakeCurrent"));
    clear_fn clear = (clear_fn)(s->host ? mg_egl_host("glClear") : mg_egl_resolve("glClear"));
    int i;
    if (!make || !clear || !make(s->d, NULL, NULL, s->ctx)) {
        mg_atomic_xchg(&s->ready, -1);
        mg_atomic_xchg(&s->done, 1);
        return;
    }
    mg_atomic_xchg(&s->ready, 1);
    while (!g_turn_go) mg_sleep_ns(100000ull);
    for (i = 0; i < 200; i++) {
        clear(0x4000);
        s->clears++;
    }
    make(s->d, NULL, NULL, NULL);
    mg_atomic_xchg(&s->done, 1);
}

/*
 * A pbuffer and a context destroyed while current (mg_egl.c, doom): EGL ends them once no thread has them current, and so
 * does the layer -- a thread's turn makes nothing current for a moment, which ANGLE took for letting them go (Yandex Maps'
 * end in ANGLE, package 528). The stand-in ends at once what it is asked to: the pbuffer is still there after its destroy;
 * the context destroyed by the thread that has it current is let go of there and ended, and the pbuffer with it.
 */
static void test_doomed(void)
{
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef void *(*pbuffer_fn)(void *, void *, const int *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    static const int es2[] = { 0x3098, 2, 0x3038 }, size[] = { 0x3057, 4, 0x3056, 4, 0x3038 };
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    pbuffer_fn pbuffer = (pbuffer_fn)mg_egl_resolve("eglCreatePbufferSurface");
    destroy_fn destroy = (destroy_fn)mg_egl_resolve("eglDestroyContext"), destroy_surface = (destroy_fn)mg_egl_resolve("eglDestroySurface");
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    mg_gl_standin_stats a, b, c;
    int major = 0, minor = 0;
    void *d, *ctx, *pb;
    say("A pbuffer and a context destroyed while current: ended once let go");
    CHECK(get_display && initialize && create && pbuffer && destroy && destroy_surface && make);
    if (!get_display || !initialize || !create || !pbuffer || !destroy || !destroy_surface || !make) return;
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    ctx = create(d, NULL, NULL, es2);
    pb = pbuffer(d, NULL, size);
    CHECK(ctx && pb);
    if (!ctx || !pb) return;
    CHECK(make(d, pb, pb, ctx));
    mg_gl_standin_stats_get(&a);
    CHECK(destroy_surface(d, pb));
    mg_gl_standin_stats_get(&b);
    CHECK(b.surfaces_alive == a.surfaces_alive && b.contexts_alive == a.contexts_alive);
    CHECK(destroy(d, ctx));
    CHECK(make(d, NULL, NULL, NULL));
    mg_gl_standin_stats_get(&c);
    CHECK(c.surfaces_alive == a.surfaces_alive - 1 && c.contexts_alive == a.contexts_alive - 1);
    say("  alive: %d surfaces and %d contexts before, %d and %d after the destroys, %d and %d once let go", (int)a.surfaces_alive, (int)a.contexts_alive,
        (int)b.surfaces_alive, (int)b.contexts_alive, (int)c.surfaces_alive, (int)c.contexts_alive);
}

/*
 * A thread with no context current that makes and ends contexts of the display while another draws, as Google Play
 * services' probe of OpenGL ES did in Play Store's sign-in: ANGLE makes a context current to end it, and then not the other
 * thread's again, so the other's next call has its own made current again (mg_egl.c, turn_forget) -- the WebView's
 * glDrawArrays read ANGLE's state manager through a null pointer (package 569). The stand-in's destroy does what ANGLE's
 * does; none of the drawing thread's clears is of a context ANGLE did not have current.
 */
static MG_HOSTCB void turn_probing(void *p)
{
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    static const int es2[] = { 0x3098, 2, 0x3038 };
    turn_side *s = (turn_side *)p;
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    destroy_fn destroy = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    int i;
    /* Its own context current once, while the other's is: the display's calls take turns from then on. */
    if (!create || !destroy || !make || !make(s->d, NULL, NULL, s->ctx)) {
        mg_atomic_xchg(&s->ready, -1);
        mg_atomic_xchg(&s->done, 1);
        return;
    }
    make(s->d, NULL, NULL, NULL);
    mg_atomic_xchg(&s->ready, 1);
    while (!g_turn_go) mg_sleep_ns(100000ull);
    for (i = 0; i < 40; i++) {
        void *c = create(s->d, NULL, NULL, es2);
        if (c) destroy(s->d, c);
        s->clears++;
        mg_sleep_ns(300000ull);
    }
    mg_atomic_xchg(&s->done, 1);
}

static void test_turns_destroy(void)
{
#if MG_GUEST_CODE
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*destroy_fn)(void *, void *);
    static const int es2[] = { 0x3098, 2, 0x3038 };
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    destroy_fn destroy = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    turn_side a, b;
    mg_thread *ta, *tb;
    mg_gl_standin_stats before, after;
    int major = 0, minor = 0, tries;
    void *d;
    say("Turns: a thread ends contexts of the display while another draws");
    CHECK(get_display && initialize && create && destroy);
    if (!get_display || !initialize || !create || !destroy) return;
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.d = b.d = d;
    a.ctx = create(d, NULL, NULL, es2);
    b.ctx = create(d, NULL, NULL, es2);
    CHECK(a.ctx && b.ctx);
    if (!a.ctx || !b.ctx) return;
    g_turn_go = 0;
    mg_gl_standin_set_dwell(50000ull);
    ta = mg_thread_start(turn_clearing, &a, 1u << 20, "turn-draw");
    for (tries = 0; tries < 500 && !a.ready; tries++) mg_sleep_ns(2000000ull);
    tb = mg_thread_start(turn_probing, &b, 1u << 20, "turn-probe");
    CHECK(ta && tb);
    for (tries = 0; tries < 500 && (!a.ready || !b.ready); tries++) mg_sleep_ns(2000000ull);
    CHECK(a.ready == 1 && b.ready == 1);
    mg_gl_standin_stats_get(&before);
    mg_atomic_xchg(&g_turn_go, 1);
    if (ta) mg_thread_join(ta);
    if (tb) mg_thread_join(tb);
    mg_gl_standin_set_dwell(0);
    mg_gl_standin_stats_get(&after);
    CHECK(a.done && b.done && a.clears == 200 && b.clears == 40);
    CHECK(after.stale == before.stale);
    say("  200 clears while 40 contexts were made and ended: %d of a context ANGLE did not have current", (int)(after.stale - before.stale));
    destroy(d, a.ctx);
    destroy(d, b.ctx);
#else
    say("(Turns: no thunks in a build whose convention is not Android's, nothing is checked here)");
#endif
}

/*
 * A thread whose pbuffer's keyed mutex is let go of and taken back from the layer's own code, in no call of EGL's or OpenGL
 * ES's -- as the WebView's functor hands its frames to the shell (drivers/mg_java_webview.c, wv_draw) -- while another
 * thread draws: taking it back makes the thread's context current again inside ANGLE, and the turns are to know it
 * (mg_egl.c, mg_egl_keyed_mutex_back), or the drawing thread draws on with the other's context ANGLE's last: Chromium's GPU
 * thread's glDrawRangeElements read ANGLE's state manager through a null pointer (0.1.0.815, Play Store's sign-in on the
 * Lumia 950 XL). None of the drawing thread's clears is of a context ANGLE did not have current.
 */
static MG_HOSTCB void turn_handing(void *p)
{
    typedef void *(*pbuffer_fn)(void *, void *, const int *);
    typedef unsigned (*destroy_fn)(void *, void *);
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    static const int size[] = { 0x3057, 4, 0x3056, 4, 0x3038 };
    turn_side *s = (turn_side *)p;
    pbuffer_fn pbuffer = (pbuffer_fn)mg_egl_host("eglCreatePbufferSurface");
    destroy_fn destroy_surface = (destroy_fn)mg_egl_host("eglDestroySurface");
    make_fn make = (make_fn)mg_egl_host("eglMakeCurrent");
    void *pb = pbuffer ? pbuffer(s->d, NULL, size) : NULL, *mutex = pb ? mg_egl_surface_mutex(s->d, pb) : NULL;
    int i;
    if (!mutex || !destroy_surface || !make || !make(s->d, pb, pb, s->ctx)) {
        mg_atomic_xchg(&s->ready, -1);
        mg_atomic_xchg(&s->done, 1);
        return;
    }
    mg_atomic_xchg(&s->ready, 1);
    while (!g_turn_go) mg_sleep_ns(100000ull);
    for (i = 0; i < 40; i++) {
        if (mg_egl_keyed_mutex(mutex, false) && mg_egl_keyed_mutex_back(mutex)) s->clears++;
        mg_sleep_ns(300000ull);
    }
    make(s->d, NULL, NULL, NULL);
    destroy_surface(s->d, pb);
    mg_atomic_xchg(&s->done, 1);
}

static void test_turns_keyed_back(void)
{
#if MG_GUEST_CODE
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*destroy_fn)(void *, void *);
    static const int es2[] = { 0x3098, 2, 0x3038 };
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    destroy_fn destroy = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    turn_side a, b;
    mg_thread *ta, *tb;
    mg_gl_standin_stats before, after;
    int major = 0, minor = 0, tries;
    void *d;
    say("Turns: a pbuffer's keyed mutex taken back in no call while another thread draws");
    CHECK(get_display && initialize && create && destroy);
    if (!get_display || !initialize || !create || !destroy) return;
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.d = b.d = d;
    a.ctx = create(d, NULL, NULL, es2);
    b.ctx = create(d, NULL, NULL, es2);
    CHECK(a.ctx && b.ctx);
    if (!a.ctx || !b.ctx) return;
    g_turn_go = 0;
    mg_gl_standin_set_dwell(50000ull);
    ta = mg_thread_start(turn_clearing, &a, 1u << 20, "turn-draw");
    for (tries = 0; tries < 500 && !a.ready; tries++) mg_sleep_ns(2000000ull);
    tb = mg_thread_start(turn_handing, &b, 1u << 20, "turn-hand");
    CHECK(ta && tb);
    for (tries = 0; tries < 500 && (!a.ready || !b.ready); tries++) mg_sleep_ns(2000000ull);
    CHECK(a.ready == 1 && b.ready == 1);
    mg_gl_standin_stats_get(&before);
    mg_atomic_xchg(&g_turn_go, 1);
    if (ta) mg_thread_join(ta);
    if (tb) mg_thread_join(tb);
    mg_gl_standin_set_dwell(0);
    mg_gl_standin_stats_get(&after);
    CHECK(a.done && b.done && a.clears == 200 && b.clears == 40);
    CHECK(after.stale == before.stale && after.overlaps == before.overlaps);
    say("  200 clears while a keyed mutex was let go of and taken back 40 times: %d of a context ANGLE did not have current, %d overlapping",
        (int)(after.stale - before.stale), (int)(after.overlaps - before.overlaps));
    destroy(d, a.ctx);
    destroy(d, b.ctx);
#else
    say("(Turns: no thunks in a build whose convention is not Android's, nothing is checked here)");
#endif
}

/*
 * The turns go round (mg_egl.c, turn_lock): one thread clears 600 times without a pause while another clears for as long as
 * the first does. The display's lock is no queue -- the first takes it again before the second, woken, runs -- and HERE
 * WeGo's map drew so while Flutter's raster thread waited with the app's whole interface (package 681). A thread whose
 * calls have had the display for a slice while another waits lets that one in: the second clears about as often.
 */
static volatile i32 g_turn_stop;

static MG_HOSTCB void turn_running(void *p)
{
    typedef unsigned (*make_fn)(void *, void *, void *, void *);
    typedef void (*clear_fn)(u32);
    turn_side *s = (turn_side *)p;
    make_fn make = (make_fn)mg_egl_resolve("eglMakeCurrent");
    clear_fn clear = (clear_fn)mg_egl_resolve("glClear");
    int i;
    if (!make || !clear || !make(s->d, NULL, NULL, s->ctx)) {
        mg_atomic_xchg(&s->ready, -1);
        mg_atomic_xchg(&s->done, 1);
        return;
    }
    mg_atomic_xchg(&s->ready, 1);
    while (!g_turn_go) mg_sleep_ns(100000ull);
    /* The first (host) clears 600 times and stops the other; the other clears until then. */
    for (i = 0; s->host ? i < 600 : !g_turn_stop; i++) {
        clear(0x4000);
        s->clears++;
    }
    if (s->host) mg_atomic_xchg(&g_turn_stop, 1);
    make(s->d, NULL, NULL, NULL);
    mg_atomic_xchg(&s->done, 1);
}

static void test_turns_fair(void)
{
#if MG_GUEST_CODE
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*destroy_fn)(void *, void *);
    static const int es2[] = { 0x3098, 2, 0x3038 };
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    destroy_fn destroy = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    turn_side a, b;
    mg_thread *ta, *tb;
    mg_gl_standin_stats before, after;
    int major = 0, minor = 0, tries;
    void *d;
    say("Turns: a thread that calls without a pause, and one that waits for it");
    CHECK(get_display && initialize && create && destroy);
    if (!get_display || !initialize || !create || !destroy) return;
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.d = b.d = d;
    a.host = true;     /* (here: the one that stops) */
    a.ctx = create(d, NULL, NULL, es2);
    b.ctx = create(d, NULL, NULL, es2);
    CHECK(a.ctx && b.ctx);
    if (!a.ctx || !b.ctx) return;
    g_turn_go = 0;
    g_turn_stop = 0;
    mg_gl_standin_set_dwell(50000ull);
    ta = mg_thread_start(turn_running, &a, 1u << 20, "turn-busy");
    tb = mg_thread_start(turn_running, &b, 1u << 20, "turn-waiting");
    CHECK(ta && tb);
    for (tries = 0; tries < 500 && (!a.ready || !b.ready); tries++) mg_sleep_ns(2000000ull);
    CHECK(a.ready == 1 && b.ready == 1);
    mg_gl_standin_stats_get(&before);
    mg_atomic_xchg(&g_turn_go, 1);
    if (ta) mg_thread_join(ta);
    if (tb) mg_thread_join(tb);
    mg_gl_standin_set_dwell(0);
    mg_gl_standin_stats_get(&after);
    say("  600 clears of the one, %d of the other meanwhile; %d overlapping, %d of a context not made current last", b.clears,
        (int)(after.overlaps - before.overlaps), (int)(after.stale - before.stale));
    CHECK(a.done && b.done && a.clears == 600 && b.clears >= 150);
    CHECK(after.overlaps == before.overlaps && after.stale == before.stale);
    destroy(d, a.ctx);
    destroy(d, b.ctx);
#else
    say("(Turns: no thunks in a build whose convention is not Android's, nothing is checked here)");
#endif
}

static void test_turns(void)
{
#if MG_GUEST_CODE
    typedef void *(*display_fn)(void *);
    typedef unsigned (*init_fn)(void *, int *, int *);
    typedef void *(*create_fn)(void *, void *, void *, const int *);
    typedef unsigned (*destroy_fn)(void *, void *);
    static const int es2[] = { 0x3098, 2, 0x3038 };
    display_fn get_display = (display_fn)mg_egl_resolve("eglGetDisplay");
    init_fn initialize = (init_fn)mg_egl_resolve("eglInitialize");
    create_fn create = (create_fn)mg_egl_resolve("eglCreateContext");
    destroy_fn destroy = (destroy_fn)mg_egl_resolve("eglDestroyContext");
    turn_side a, b;
    mg_thread *ta, *tb;
    mg_gl_standin_stats before, after;
    int major = 0, minor = 0, tries;
    void *d;
    say("Turns: two threads with contexts of the app's display current clear at once");
    CHECK(get_display && initialize && create && destroy);
    if (!get_display || !initialize || !create || !destroy) return;
    d = get_display(NULL);
    CHECK(d && initialize(d, &major, &minor));
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.d = b.d = d;
    a.ctx = create(d, NULL, NULL, es2);
    b.ctx = create(d, NULL, NULL, es2);
    b.host = true;
    CHECK(a.ctx && b.ctx);
    if (!a.ctx || !b.ctx) return;
    g_turn_go = 0;
    mg_gl_standin_set_dwell(50000ull);
    ta = mg_thread_start(turn_clearing, &a, 1u << 20, "turn-a");
    tb = mg_thread_start(turn_clearing, &b, 1u << 20, "turn-b");
    CHECK(ta && tb);
    for (tries = 0; tries < 500 && (!a.ready || !b.ready); tries++) mg_sleep_ns(2000000ull);
    CHECK(a.ready == 1 && b.ready == 1);
    mg_gl_standin_stats_get(&before);
    mg_atomic_xchg(&g_turn_go, 1);
    if (ta) mg_thread_join(ta);
    if (tb) mg_thread_join(tb);
    mg_gl_standin_set_dwell(0);
    mg_gl_standin_stats_get(&after);
    CHECK(a.done && b.done && a.clears == 200 && b.clears == 200);
    CHECK(after.overlaps == before.overlaps);
    CHECK(after.stale == before.stale);
    /* Each thread's first clear after the other's made its context current again: none, then its own. */
    CHECK(after.makes - before.makes >= 4);
    say("  400 clears: %d overlapping, %d of a context not made current last; %d make-currents for the turns",
        (int)(after.overlaps - before.overlaps), (int)(after.stale - before.stale), (int)(after.makes - before.makes) - 2);
    destroy(d, a.ctx);
    destroy(d, b.ctx);
#else
    say("(Turns: no thunks in a build whose convention is not Android's, nothing is checked here)");
#endif
}

/*
 * The WebView's draw functor (drivers/mg_java_webview.c): the table Chromium is handed (version 4, OpenGL ES), a functor made
 * with it, and drawn as megler.WebFunctors.draw asks -- on the render thread, not the asker's, on_sync before draw_gl; HWUI's
 * parameters for the part of the view the window shows (the clip the part from the surface's top left, the surface its size
 * rounded up to 64, the transform a translation by the part's corner, sRGB); on a pbuffer of the WebView's display, cleared
 * before each draw; its picture handed to the shell as the functor's id above 0x40000000, the keyed mutex let go for the
 * copy, the part where Chromium drew it. A smaller part keeps the pbuffer. Released: on_context_destroyed, then on_destroyed,
 * on the render thread, and the shell's picture let go.
 */
typedef struct {
    i32 version;
    void *query_render_mode, *create_functor, *release_functor, *create_functor_v3, *report_rendering_threads;
} t_fn_table;
typedef struct {
    void *on_sync, *on_context_destroyed, *on_destroyed, *draw_gl, *init_vk, *draw_vk, *post_draw_vk, *remove_overlays;
} t_fn_callbacks;
typedef struct {
    i32 version, clip_left, clip_top, clip_right, clip_bottom, width, height;
    bool deprecated_0;
    float transform[16], transfer[7], to_xyz[9];
    i32 overlays_mode;
    void *get_surface_control, *merge_transaction;
} t_fn_params;

static struct {
    volatile i32 syncs, draws, context_gone, gone, frames, let_go;
    bool in_order, gone_in_order, keyed;
    u32 sync_thread, draw_thread, gone_thread;
    void *data;
    t_fn_params p;
    u32 before;                        /* the surface's top left pixel when draw_gl began */
    int frame_id, fw, fh;
    void *share;
    u32 corner;                        /* the frame's top left pixel, as the shell copied it */
} FT;

static void fn_on_sync(i32 id, void *data, const i32 *params)
{
    (void)id;
    FT.sync_thread = mg_thread_self_id();
    FT.data = data;
    if (params && params[0] == 4) FT.syncs++;
}

static void fn_draw_gl(i32 id, void *data, const t_fn_params *p)
{
    void (*clear_color)(float, float, float, float) = (void (*)(float, float, float, float))mg_egl_host("glClearColor");
    void (*clear)(u32) = (void (*)(u32))mg_egl_host("glClear");
    (void)id;
    (void)data;
    FT.in_order = FT.syncs == FT.draws + 1;
    FT.draw_thread = mg_thread_self_id();
    FT.p = *p;
    FT.before = mg_gl_standin_pixel(0, p->height - 1);
    /* "Chromium's" frame: red. */
    if (clear_color && clear) {
        clear_color(1, 0, 0, 1);
        clear(0x4000);
    }
    FT.draws++;
}

static void fn_context_destroyed(i32 id, void *data)
{
    (void)id;
    (void)data;
    FT.context_gone++;
}

static void fn_destroyed(i32 id, void *data)
{
    (void)id;
    (void)data;
    FT.gone_in_order = FT.context_gone == 1;
    FT.gone_thread = mg_thread_self_id();
    FT.gone++;
}

static MEGLER_CB bool fn_texture_frame(void *user, int id, void *share, int width, int height)
{
    const u8 *rgba;
    int w, h;
    (void)user;
    (void)width;
    (void)height;
    if (!share) {
        FT.let_go = id;
        return true;
    }
    FT.keyed = mg_gl_standin_keyed(share, true);
    if (FT.keyed && mg_gl_standin_shared(share, &rgba, &w, &h) && w > 0 && h > 0) {
        const u8 *px = rgba + (size_t)(h - 1) * (size_t)w * 4;
        FT.fw = w;
        FT.fh = h;
        FT.corner = (u32)px[0] << 24 | (u32)px[1] << 16 | (u32)px[2] << 8 | px[3];
    }
    if (FT.keyed) mg_gl_standin_keyed(share, false);
    FT.frame_id = id;
    FT.share = share;
    FT.frames++;
    return true;
}

static MEGLER_CB void fn_draw_texture(void *user, void *canvas, int id, float l, float t, float r, float b, int alpha)
{
    (void)user, (void)canvas, (void)id, (void)l, (void)t, (void)r, (void)b, (void)alpha;
}

static void test_java_texture_swap(void)
{
    const megler_gfx_host *was = mg_java_gl_shell();
    megler_gfx_host host = {0};
    i64 ctx, surface;
    memset(&FT, 0, sizeof(FT));
    host.texture_frame = fn_texture_frame;
    host.draw_texture = fn_draw_texture;
    mg_gl_standin_reset(true, false);
    mg_java_gl_reset();
    mg_java_gl_set_shell(&host);
    mg_java_gfx_set_host(&host);
    ctx = EGL("createContext", "(IJ)J", 2, I(2), J(0)).j;
    surface = EGL("createSurface", "(II)J", 2, I(32), I(16)).j;
    CHECK(ctx && surface && EGL("makeCurrent", "(JJ)Z", 2, J(surface), J(ctx)).z);
    CHECK(!EGL("swapTexture", "(JI)Z", 2, J(surface), I(0)).z);
    CHECK(FT.frames == 0);
    CHECK(EGL("swapTexture", "(JI)Z", 2, J(surface), I(17)).z);
    CHECK(FT.frames == 1 && FT.frame_id == 17 && FT.fw == 32 && FT.fh == 16 && FT.keyed);
    CHECK(EGL("resizeSurface", "(JJII)Z", 4, J(surface), J(ctx), I(16), I(32)).z);
    CHECK(EGL("swapTexture", "(JI)Z", 2, J(surface), I(17)).z);
    CHECK(FT.frames == 2 && FT.fw == 16 && FT.fh == 32 && FT.keyed);
    mg_java_gfx_set_host(NULL);
    CHECK(!EGL("swapTexture", "(JI)Z", 2, J(surface), I(17)).z);
    CHECK(FT.frames == 2);
    EGL("pace", "(J)V", 1, J(surface));
    EGL("makeCurrent", "(JJ)Z", 2, J(0), J(0));
    EGL("destroySurface", "(J)V", 1, J(surface));
    EGL("destroyContext", "(J)V", 1, J(ctx));
    mg_java_gl_set_shell(was);
    mg_java_gl_reset();
}

static void test_draw_functor(void)
{
    static t_fn_callbacks cb;
    static megler_gfx_host host;
    const t_fn_table *table = (const t_fn_table *)mg_java_webview_draw_fn_table();
    const megler_gfx_host *was = mg_java_gl_shell();
    static int data;
    void *share;
    i64 drawn;
    i32 id;
    int tries;
    say("The WebView's draw functor: Chromium's page drawn on the render thread, its picture handed to the shell");
    memset(&FT, 0, sizeof(FT));
    memset(&host, 0, sizeof(host));
    host.texture_frame = fn_texture_frame;
    host.draw_texture = fn_draw_texture;
    mg_java_gl_set_shell(&host);
    CHECK(mg_java_gl_shares_frames());
    CHECK(table && table->version == 4 && table->query_render_mode && table->create_functor_v3 && table->release_functor);
    if (!table || !table->create_functor_v3 || !table->release_functor || !table->query_render_mode) goto end;
    CHECK(((i32 (*)(void))table->query_render_mode)() == 0);
    cb.on_sync = (void *)fn_on_sync;
    cb.on_context_destroyed = (void *)fn_context_destroyed;
    cb.on_destroyed = (void *)fn_destroyed;
    cb.draw_gl = (void *)fn_draw_gl;
    id = ((i32 (*)(void *, i32, const t_fn_callbacks *))table->create_functor_v3)(&data, 4, &cb);
    CHECK(id > 0);
    if (id <= 0) goto end;
    /* The part of the view at (10, 20), 100 x 50: a surface of 128 x 64. */
    drawn = mg_java_webview_draw_functor(id, 10, 20, 100, 50);
    CHECK_HEX((u32)drawn, 0x40000000 + id);
    CHECK((drawn >> 32 & 0xFFFF) == 128 && (drawn >> 48 & 0xFFFF) == 64);
    CHECK(FT.syncs == 1 && FT.draws == 1 && FT.in_order && FT.data == &data);
    CHECK(FT.draw_thread && FT.draw_thread == FT.sync_thread && FT.draw_thread != mg_thread_self_id());
    CHECK(FT.p.version == 4 && FT.p.clip_left == 0 && FT.p.clip_top == 0 && FT.p.clip_right == 100 && FT.p.clip_bottom == 50);
    CHECK(FT.p.width == 128 && FT.p.height == 64 && FT.p.overlays_mode == 0);
    CHECK(FT.p.transform[0] == 1 && FT.p.transform[5] == 1 && FT.p.transform[10] == 1 && FT.p.transform[15] == 1);
    CHECK(FT.p.transform[12] == -10 && FT.p.transform[13] == -20 && FT.p.transform[1] == 0 && FT.p.transform[4] == 0);
    CHECK(FT.p.transfer[0] == 2.4f && FT.p.to_xyz[0] > 0.43f && FT.p.to_xyz[0] < 0.44f && FT.p.to_xyz[8] > 0.71f);
    CHECK(FT.frames == 1 && FT.frame_id == 0x40000000 + id && FT.keyed && FT.fw == 128 && FT.fh == 64);
    CHECK_HEX(FT.corner, 0xFF0000FF);
    share = FT.share;
    /* A smaller part: the same surface, cleared before Chromium draws again. */
    drawn = mg_java_webview_draw_functor(id, 0, 0, 90, 40);
    CHECK((u32)drawn == (u32)(0x40000000 + id) && (drawn >> 32 & 0xFFFF) == 128 && (drawn >> 48 & 0xFFFF) == 64);
    CHECK(FT.syncs == 2 && FT.draws == 2 && FT.in_order && FT.frames == 2 && FT.share == share);
    CHECK_HEX(FT.before, 0);
    CHECK(FT.p.clip_right == 90 && FT.p.clip_bottom == 40 && FT.p.transform[12] == 0 && FT.p.transform[13] == 0);
    /* Released: its last callbacks on the render thread, the context's first. */
    ((void (*)(i32))table->release_functor)(id);
    for (tries = 0; tries < 400 && !FT.gone; tries++) mg_sleep_ns(5000000ull);
    CHECK(FT.gone == 1 && FT.context_gone == 1 && FT.gone_in_order && FT.gone_thread == FT.draw_thread);
    for (tries = 0; tries < 100 && FT.let_go != 0x40000000 + id; tries++) mg_sleep_ns(5000000ull);
    CHECK(FT.let_go == 0x40000000 + id);
    /* Gone, it draws nothing. */
    CHECK(mg_java_webview_draw_functor(id, 0, 0, 90, 40) == 0 && FT.draws == 2);
end:
    mg_java_webview_forget_egl();
    mg_java_gl_set_shell(was);
}

/*
 * The hand-over of a draw between the thread that asks for it and the render thread (mg_java_webview.c, wv_ask), with the
 * wait of four seconds made 300 ms. A draw the render thread has begun is waited for to its end, three times the wait
 * here, and answered with its picture: the asker is never back while Chromium is in the functor's callbacks. A request the
 * render thread does not take -- it is in the last callback of another functor, released, which does not return -- is
 * withdrawn at the wait's end: answered -1, as is the next at once, and when the render thread is let go it does not draw
 * what was withdrawn. It says it is back, and the next draw is drawn: the functors were not given up.
 */
static struct {
    volatile i32 slow_ms;              /* how long draw_gl takes */
    volatile i32 hold, held, gone;     /* on_destroyed stays until `hold` is taken back; it is there; it has returned */
} FH;

static void fh_draw_gl(i32 id, void *data, const t_fn_params *p)
{
    if (FH.slow_ms) mg_sleep_ns((u64)FH.slow_ms * 1000000ull);
    fn_draw_gl(id, data, p);
}

static void fh_destroyed(i32 id, void *data)
{
    (void)id;
    (void)data;
    FH.held = 1;
    while (FH.hold) mg_sleep_ns(2000000ull);
    FH.gone = 1;
}

static void test_draw_functor_handover(void)
{
    enum { WAIT_MS = 300 };
    static t_fn_callbacks cb, cb_held;
    static megler_gfx_host host;
    const t_fn_table *table = (const t_fn_table *)mg_java_webview_draw_fn_table();
    const megler_gfx_host *was = mg_java_gl_shell();
    static int data;
    i64 drawn = 0;
    i32 id, held;
    u64 t0, first, second;
    int tries;
    say("The draw functor's hand-over: a draw begun is waited for to its end, one not taken is withdrawn and never drawn");
    if (!table || !table->create_functor_v3 || !table->release_functor) return;
    memset(&FT, 0, sizeof(FT));
    memset(&FH, 0, sizeof(FH));
    memset(&host, 0, sizeof(host));
    host.texture_frame = fn_texture_frame;
    host.draw_texture = fn_draw_texture;
    mg_java_gl_set_shell(&host);
    cb.on_sync = (void *)fn_on_sync;
    cb.on_context_destroyed = (void *)fn_context_destroyed;
    cb.on_destroyed = (void *)fn_destroyed;
    cb.draw_gl = (void *)fh_draw_gl;
    cb_held = cb;
    cb_held.on_destroyed = (void *)fh_destroyed;
    id = ((i32 (*)(void *, i32, const t_fn_callbacks *))table->create_functor_v3)(&data, 4, &cb);
    held = ((i32 (*)(void *, i32, const t_fn_callbacks *))table->create_functor_v3)(&data, 4, &cb_held);
    CHECK(id > 0 && held > 0 && held != id);
    if (id <= 0 || held <= 0) goto end;
    mg_java_webview_wait_ms(WAIT_MS);
    /* A draw that outlasts the wait three times: waited for, and its picture the answer. */
    FH.slow_ms = 3 * WAIT_MS;
    t0 = mg_time_monotonic_ns();
    drawn = mg_java_webview_draw_functor(id, 0, 0, 100, 50);
    first = mg_time_monotonic_ns() - t0;
    CHECK_HEX((u32)drawn, 0x40000000 + id);
    CHECK(first >= 3ull * WAIT_MS * 1000000ull);
    CHECK(FT.syncs == 1 && FT.draws == 1 && FT.frames == 1);
    FH.slow_ms = 0;
    /* And the next is drawn as any: a long draw gives nothing up. */
    drawn = mg_java_webview_draw_functor(id, 0, 0, 100, 50);
    CHECK_HEX((u32)drawn, 0x40000000 + id);
    CHECK(FT.syncs == 2 && FT.draws == 2 && FT.frames == 2);
    /* The render thread kept in the other functor's last callback: a draw asked for now is not taken. */
    FH.hold = 1;
    ((void (*)(i32))table->release_functor)(held);
    for (tries = 0; tries < 1000 && !FH.held; tries++) mg_sleep_ns(2000000ull);
    CHECK(FH.held);
    t0 = mg_time_monotonic_ns();
    drawn = mg_java_webview_draw_functor(id, 0, 0, 100, 50);
    first = mg_time_monotonic_ns() - t0;
    CHECK(drawn == -1);
    CHECK(first >= (u64)WAIT_MS * 1000000ull);
    /* Not asked again while the render thread has not answered: -1 at once. */
    t0 = mg_time_monotonic_ns();
    drawn = mg_java_webview_draw_functor(id, 0, 0, 100, 50);
    second = mg_time_monotonic_ns() - t0;
    CHECK(drawn == -1);
    CHECK(second < (u64)WAIT_MS * 1000000ull / 2);
    CHECK(FT.syncs == 2 && FT.draws == 2 && !FH.gone);
    /* Let go: the render thread is back, and what was withdrawn is not drawn. */
    FH.hold = 0;
    for (tries = 0; tries < 1000 && !FH.gone; tries++) mg_sleep_ns(2000000ull);
    CHECK(FH.gone);
    mg_sleep_ns(100000000ull);
    CHECK(FT.syncs == 2 && FT.draws == 2 && FT.frames == 2);
    /* It answers again (a moment after its callback returned), and the functor is drawn: once. */
    for (tries = 0, drawn = -1; tries < 400 && drawn == -1; tries++) {
        drawn = mg_java_webview_draw_functor(id, 0, 0, 100, 50);
        if (drawn == -1) mg_sleep_ns(5000000ull);
    }
    CHECK_HEX((u32)drawn, 0x40000000 + id);
    CHECK(FT.syncs == 3 && FT.draws == 3 && FT.frames == 3 && FT.in_order);
    ((void (*)(i32))table->release_functor)(id);
    for (tries = 0; tries < 400 && !FT.gone; tries++) mg_sleep_ns(5000000ull);
    CHECK(FT.gone == 1);
end:
    mg_java_webview_wait_ms(0);
    mg_java_webview_forget_egl();
    mg_java_gl_set_shell(was);
}

int mg_gl_natives_tests_run(mg_test_sink sink, void *user, int *checks)
{
    t_sink = sink;
    t_sink_user = user;
    t_checks = t_failed = 0;
    if (!mg_dvm_running()) {
        say("(OpenGL ES from Java: the runtime is not running, nothing is checked)");
        return 0;
    }
    test_bound();
    mg_egl_set_provider(mg_gl_standin);
    test_angle_extensions();
    test_gles_choice();
    test_mesa_journal();
    test_display_choice();
    mg_gl_standin_reset(true, false);
    mg_java_gl_reset();
    test_version();
    test_client_extensions();
    test_context_versions();
    test_error_last_call();
    test_reset_said();
    test_out_of_memory_said();
    test_device_lost();
    test_angle_device_removed();
    test_context_es1();
    test_complete_configs();
    test_hardware_buffers();
    test_buffer_images_hold();
    test_compressed_images();
    test_texture_images_kept();
    test_texture_formats();
    test_astc_textures();
    test_dec_packed();
    test_etc1_textures();
    test_trace_textures();
    test_dump_shaders();
    test_webview_display();
    mg_egl_webview_own_display(false);
    test_java_texture_swap();
    test_draw_functor();
    test_draw_functor_handover();
    test_fence_syncs();
    test_doomed();
    test_turns();
    test_turns_destroy();
    test_turns_keyed_back();
    test_turns_fair();
    test_calls();
    test_gpu_name();
    test_buffers();
    mg_gl_standin_reset(true, false);
    mg_java_gl_reset();
    test_window();
    mg_gl_standin_reset(true, false);
    mg_java_gl_reset();
    test_two_threads();
    test_dava_window();
    test_shared_surface();
#ifdef MG_WP81
    test_adaptive_upload(true);
    test_adaptive_upload(false);
#endif
    test_cost();
    mg_java_gl_start(0, 0, NULL);
    mg_egl_set_provider(NULL);
    mg_java_gl_reset();
    free(W.pixels);
    memset(&W, 0, sizeof(W));
    say("  %d checks, %d failed", t_checks, t_failed);
    *checks += t_checks;
    return t_failed;
}
