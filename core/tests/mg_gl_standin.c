/*
 * A stand-in for EGL and OpenGL ES that draws: mg_gl_standin.h says what it does and does not. Its functions are the
 * host's own, as ANGLE's are: floats are floats, and the calling convention is ANGLE's (MG_GLAPI: Windows' on x86_64 and
 * x86, where the core reaches them through its adapters, ndk/mg_gl_adapters.c).
 */
#include "mg_gl_standin.h"

#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>

#include "../src/host/mg_host.h"
#include "../src/ndk/mg_egl.h"

#define MAX_OBJECTS 256
#define MAX_VARS 16

enum {
    GL_COLOR_BUFFER_BIT = 0x4000, GL_TRIANGLES = 4, GL_TRIANGLE_STRIP = 5, GL_TRIANGLE_FAN = 6, GL_FLOAT = 0x1406, GL_RGBA = 0x1908,
    GL_BGRA_EXT = 0x80E1, GL_VENDOR = 0x1F00, GL_RENDERER = 0x1F01, GL_VERSION = 0x1F02, GL_EXTENSIONS = 0x1F03,
    GL_SHADING_LANGUAGE_VERSION = 0x8B8C, GL_VERTEX_SHADER = 0x8B31, GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82,
    GL_VALIDATE_STATUS = 0x8B83, GL_INFO_LOG_LENGTH = 0x8B84, GL_SHADER_SOURCE_LENGTH = 0x8B88, GL_SHADER_TYPE = 0x8B4F,
    GL_ACTIVE_UNIFORMS = 0x8B86, GL_ACTIVE_UNIFORM_MAX_LENGTH = 0x8B87, GL_ACTIVE_ATTRIBUTES = 0x8B89, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH = 0x8B8A,
    GL_ARRAY_BUFFER = 0x8892, GL_ELEMENT_ARRAY_BUFFER = 0x8893, GL_PIXEL_PACK_BUFFER = 0x88EB, GL_FRAMEBUFFER = 0x8D40,
    GL_READ_FRAMEBUFFER = 0x8CA8, GL_DRAW_FRAMEBUFFER = 0x8CA9, GL_PACK_ALIGNMENT = 0x0D05, GL_UNPACK_ALIGNMENT = 0x0CF5,
    GL_MAX_TEXTURE_SIZE = 0x0D33, GL_VIEWPORT = 0x0BA2, GL_FRAMEBUFFER_BINDING = 0x8CA6, GL_READ_FRAMEBUFFER_BINDING = 0x8CAA,
    GL_PIXEL_PACK_BUFFER_BINDING = 0x88ED, GL_CURRENT_PROGRAM = 0x8B8D, GL_MAX_VERTEX_ATTRIBS = 0x8869, GL_ARRAY_BUFFER_BINDING = 0x8894,
    GL_TEXTURE_BINDING_2D = 0x8069, GL_INVALID_ENUM = 0x0500, GL_INVALID_VALUE = 0x0501, GL_INVALID_OPERATION = 0x0502,
    GL_FLOAT_VEC2 = 0x8B50, GL_FLOAT_VEC3 = 0x8B51, GL_FLOAT_VEC4 = 0x8B52, GL_FLOAT_MAT4 = 0x8B5C, GL_INT = 0x1404, GL_SAMPLER_2D = 0x8B5E,
};

typedef struct sb_surface {
    int w, h;
    u8 *px;                            /* R, G, B, A, rows bottom first */
    int km;                            /* its keyed mutex, as ANGLE's: 0 released (key 0), 1 held by this OpenGL ES, 2 by a shell */
    u32 lets;                          /* how many times this OpenGL ES has let go of that mutex */
} sb_surface;

/* Surfaces shared as Mesa's are, without a keyed mutex (mg_gl_standin_set_mesa_sharing). */
static volatile bool g_mesa_sharing;
#if !MG_MOBILE_GRAPHICS
static volatile i32 g_egl_fence_waits, g_egl_fence_timeout;
#endif

/* What this OpenGL ES does with a surface whose keyed mutex it does not hold: nothing, as Direct3D drops it. (Mesa's have none.) */
static bool held(const sb_surface *s) { return s && (g_mesa_sharing || s->km == 1); }

/* A texture's pixels, R, G, B, A, rows in the order given (bottom first, as OpenGL has it); shared by the EGL images of it. */
typedef struct sb_store {
    int w, h, refs;
    u8 *px;
    bool compressed;                   /* block-compressed (glCompressedTexImage2D): Direct3D cannot draw into it */
    int images;                        /* the EGL images made of it that live */
    u32 source;                        /* the texture they were made of */
} sb_store;

typedef struct sb_image {
    sb_store *store;
} sb_image;

typedef struct sb_attr {
    bool on;
    i32 size, stride;
    u32 type, buffer;
    const void *ptr;
} sb_attr;

typedef struct sb_context {
    int version;
    float clear[4];
    i32 viewport[4];
    u32 program, array_buffer, pack_buffer, texture;
    i32 fb, read_fb, pack_align, unpack_align;
    u32 error;
    sb_attr attr[MAX_VARS];
    /*
     * The surface its draws go to as the "device" has it bound, and how many times that surface's mutex had been let go of
     * then. Direct3D unbinds a texture from the device's output as its keyed mutex is released, and ANGLE binds its
     * framebuffer again only when the context is made current or a framebuffer is bound: a draw (not a clear, which names
     * its target) into a surface let go of since is dropped, as ANGLE's went nowhere (issues #26 and #41).
     */
    const struct sb_surface *bound;
    u32 bound_lets;
    u32 group;                         /* its share group: its own, or that of the context it was made to share with */
} sb_context;

typedef struct sb_var {
    char name[48];
    u32 type;
    i32 location;
} sb_var;

static mg_lock g_lock = MG_LOCK_INIT;

static struct {
    bool bgra, es1;
    mg_gl_standin_stats stats;
    struct { bool alive; u32 type; char *source; } shaders[MAX_OBJECTS];
    struct {
        bool alive, linked;
        u32 shaders[4];
        int nshaders;
        sb_var attrs[MAX_VARS], uniforms[MAX_VARS];
        int nattrs, nuniforms;
        i32 bound[MAX_VARS];           /* glBindAttribLocation: a location for the attribute named in bound_names */
        char bound_names[MAX_VARS][48];
        int nbound;
        float values[MAX_VARS][16];
    } programs[MAX_OBJECTS];
    struct { bool alive; u8 *data; size_t size; } buffers[MAX_OBJECTS];
    struct { bool alive; int w, h; sb_store *store; u32 group; } textures[MAX_OBJECTS];
    struct { bool alive; u32 texture; } framebuffers[MAX_OBJECTS];   /* a framebuffer object's colour texture */
    sb_context *live[64];              /* the contexts made and not destroyed */
    u32 groups;                        /* the share groups made so far */
    bool copies_fail, share_groups;    /* mg_gl_standin_set_angle_images */
} S;

static MG_THREAD_LOCAL sb_context *t_ctx;
static MG_THREAD_LOCAL sb_surface *t_surf;
static sb_context *volatile g_renderer;   /* the context made current last, on any thread */
static u64 g_dwell_ns;
static bool g_complete, g_complete3;  /* the complete mode, and its OpenGL ES 3.0 (mg_gl_standin_set_complete3) */
static bool complete_integer(u32 name, i32 *v);
static bool es2_pack, fail_pack_map, no_sharing;
void mg_gl_standin_no_sharing(void) { no_sharing = true; }
static volatile i32 pack_maps;

void mg_gl_standin_es2_pack(bool fail_map)
{
    es2_pack = true;
    fail_pack_map = fail_map;
    pack_maps = 0;
}

int mg_gl_standin_pack_maps(void) { return pack_maps; }

/* ------------------------------------------------------------------- EGL */

/*
 * The graphics processor played (mg_gl_standin_set_level): below 9_3, eglInitialize makes a display only where it was asked
 * for on WARP (EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, 0x3209, given EGL_PLATFORM_ANGLE_DEVICE_TYPE_D3D_WARP_ANGLE, 0x320B), as
 * ANGLE on a 9_1 Tegra. The displays asked for since mg_gl_standin_displays was last asked, and those on WARP.
 */
static int g_level, g_displays, g_displays_warp;
static bool g_last_warp;
static void display_asked(bool warp)
{
    g_displays++;
    if (warp) g_displays_warp++;
    g_last_warp = warp;
}
void mg_gl_standin_set_level(int level) { g_level = level; }
void mg_gl_standin_displays(int *asked, int *warp)
{
    *asked = g_displays;
    *warp = g_displays_warp;
    g_displays = g_displays_warp = 0;
}

/* Another display for another native display, as ANGLE makes one (the core asks for the WebView's with EGL_D3D11_ONLY_DISPLAY_ANGLE, -3). */
static void *platform_display(void *native) { return (void *)(mg_addr)(native == (void *)(mg_addr)-3 ? 0xD16 : 0xD15); }
static MG_GLAPI void *e_GetPlatformDisplay(unsigned platform, void *native, const int *attribs)
{
    bool warp = false;
    size_t i;
    (void)platform;
    for (i = 0; attribs && attribs[i] != 0x3038; i += 2)
        if (attribs[i] == 0x3209 && attribs[i + 1] == 0x320B) warp = true;
    display_asked(warp);
    return platform_display(native);
}
static MG_GLAPI void *e_GetDisplay(void *native) { (void)native; return (void *)(mg_addr)0xD15; }
/* EGL 1.5's: as above, and the features asked to be turned off for the app's display (EGL_FEATURE_OVERRIDES_DISABLED_ANGLE)
   kept, and those asked to be turned on (EGL_FEATURE_OVERRIDES_ENABLED_ANGLE). */
static char g_app_features_off[200], g_app_features_on[200];
static MG_GLAPI void *e_GetPlatformDisplayAttrib(unsigned platform, void *native, const intptr_t *attribs)
{
    bool warp = false;
    size_t i;
    (void)platform;
    if (native != (void *)(mg_addr)-3) {
        g_app_features_off[0] = g_app_features_on[0] = 0;
        for (i = 0; attribs && attribs[i] != 0x3038; i += 2)
            if ((attribs[i] == 0x3467 || attribs[i] == 0x3466) && attribs[i + 1]) {
                const char *const *names = (const char *const *)attribs[i + 1];
                char *list = attribs[i] == 0x3467 ? g_app_features_off : g_app_features_on;
                for (; *names; names++) {
                    size_t at = strlen(list);
                    snprintf(list + at, sizeof(g_app_features_off) - at, "%s%s", at ? " " : "", *names);
                }
            }
    }
    for (i = 0; attribs && attribs[i] != 0x3038; i += 2)
        if (attribs[i] == 0x3209 && attribs[i + 1] == 0x320B) warp = true;
    display_asked(warp);
    return platform_display(native);
}
const char *mg_gl_standin_app_features_off(void) { return g_app_features_off; }
const char *mg_gl_standin_app_features_on(void) { return g_app_features_on; }
static MG_GLAPI unsigned e_Initialize(void *d, int *major, int *minor)
{
    (void)d;
    /* (A processor below 9_3 has no display but WARP's.) */
    if (g_level && g_level < 0x9300 && !g_last_warp) return 0;
    if (major) *major = 1;
    if (minor) *minor = 5;
    return 1;
}
static MG_GLAPI unsigned e_True(void) { return 1; }
static MG_GLAPI unsigned e_Terminate(void *d) { (void)d; return 1; }
static MG_GLAPI unsigned e_BindAPI(unsigned api) { (void)api; return 1; }
/* The error of the last call that set one on this thread (only eglCreateContext does), given once, as EGL gives it. */
static MG_THREAD_LOCAL int t_egl_error = 0x3000;
static MG_GLAPI int e_GetError(void)
{
    int e = t_egl_error;
    t_egl_error = 0x3000;
    return e;
}
static MG_GLAPI const char *e_QueryString(void *d, int name)
{
    /* (EGL_NO_DISPLAY's: the client extensions, as ANGLE over Direct3D names them) */
    if (!d && name == 0x3055)
        return "EGL_EXT_client_extensions EGL_EXT_platform_base EGL_EXT_platform_device EGL_ANGLE_platform_angle "
               "EGL_ANGLE_platform_angle_d3d EGL_ANGLE_platform_angle_d3d11on12 EGL_ANGLE_device_creation EGL_ANGLE_device_creation_d3d11 "
               "EGL_ANGLE_platform_angle_null EGL_KHR_client_get_all_proc_addresses EGL_KHR_debug";
#if MG_MOBILE_GRAPHICS
    if (name == 0x3055 && (no_sharing || getenv("MG_TEST_UPLOAD")))
        return "EGL_KHR_no_config_context EGL_KHR_surfaceless_context EGL_KHR_create_context EGL_ANGLE_query_surface_pointer "
               "EGL_KHR_image_base EGL_KHR_gl_texture_2D_image EGL_ANDROID_blob_cache";
    return name == 0x3055 ? "EGL_KHR_no_config_context EGL_KHR_surfaceless_context EGL_KHR_create_context EGL_ANGLE_query_surface_pointer "
                            "EGL_ANGLE_surface_d3d_texture_2d_share_handle EGL_KHR_image_base EGL_KHR_gl_texture_2D_image EGL_ANDROID_blob_cache"
           : name == 0x3053 ? "Megler (stand-in)"
                            : "1.5 (stand-in)";
}
#else
#define STANDIN_EGL_EXTENSIONS "EGL_KHR_no_config_context EGL_KHR_surfaceless_context EGL_KHR_create_context EGL_ANGLE_query_surface_pointer " \
                               "EGL_ANGLE_surface_d3d_texture_2d_share_handle EGL_KHR_image_base EGL_KHR_gl_texture_2D_image EGL_ANDROID_blob_cache"
    if (name == 0x3055) return g_mesa_sharing ? STANDIN_EGL_EXTENSIONS " EGL_KHR_fence_sync" : STANDIN_EGL_EXTENSIONS;
#undef STANDIN_EGL_EXTENSIONS
    return name == 0x3053 ? "Megler (stand-in)" : "1.5 (stand-in)";
}
static MG_GLAPI void *e_CreateSyncKHR(void *display, u32 type, const i32 *attrs)
{
    (void)display;
    (void)attrs;
    return g_mesa_sharing && type == 0x30F9 ? mg_alloc(1) : NULL;
}

static MG_GLAPI i32 e_ClientWaitSyncKHR(void *display, void *sync, i32 flags, u64 timeout)
{
    (void)display;
    (void)flags;
    (void)timeout;
    if (!sync) return 0;
    return mg_atomic_add(&g_egl_fence_waits, 1) == g_egl_fence_timeout ? 0x30F5 : 0x30F6;
}

static MG_GLAPI u32 e_DestroySyncKHR(void *display, void *sync)
{
    (void)display;
    free(sync);
    return 1;
}

#endif
/*
 * EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE: the surface itself stands for its texture's shared handle (mg_gl_standin_shared).
 * EGL_DXGI_KEYED_MUTEX_ANGLE: its keyed mutex, which every surface has, as every pbuffer of gecko-w10m's ANGLE has.
 */
static MG_GLAPI unsigned e_QuerySurfacePointer(void *d, void *surface, int attribute, void **value)
{
    (void)d;
    if (!surface || (attribute != 0x3200 && attribute != 0x33A2) || !value) return 0;
    /* The phone probes the handle even when EGL omits the extension. */
#if MG_MOBILE_GRAPHICS
    if (attribute == 0x3200 && (no_sharing || getenv("MG_TEST_UPLOAD"))) return 0;
#endif
    /* (Mesa's pbuffers are shared without one.) */
    if (attribute == 0x33A2 && g_mesa_sharing) return 0;
    *value = attribute == 0x3200 ? surface : (void *)&((sb_surface *)surface)->km;
    return 1;
}

/* A keyed mutex acquired (key 0, not waiting) or released by this OpenGL ES's own "device": the core's seam (ndk/mg_egl.c). */
static unsigned e_KeyedMutex(void *mutex, int acquire)
{
    int *km = (int *)mutex;
    unsigned ok;
    if (!km) return 0;
    mg_lock_acquire(&g_lock);
    ok = acquire ? *km == 0 : *km == 1;
    if (ok) *km = acquire ? 1 : 0;
    if (ok && !acquire) ((sb_surface *)((u8 *)km - offsetof(sb_surface, km)))->lets++;
    mg_lock_release(&g_lock);
    return ok;
}
/*
 * What the one configuration says it renders, and conforms to: OpenGL ES 1, 2 and 3 -- and no 3 in the complete mode, a
 * driver of OpenGL ES 2.0 alone (see there), as ANGLE's configurations have the bit of 3 only where its renderer makes 3.0
 * (Direct3D feature level 10.1 and up). An app chooses by it: LocalSend's Flutter engine (Impeller) asks for a
 * configuration of OpenGL ES 3 first and for one of 2 only when there is none, and, given one of 3 whose context was then
 * refused, went on with no context and read a configuration it had not got.
 */
static int config_renderable(void) { return g_complete && !g_complete3 ? 0x05 : 0x45; }
static MG_GLAPI unsigned e_ChooseConfig(void *d, const int *attribs, void **configs, int size, int *num)
{
    int i;
    (void)d;
    /* Asked for a kind of rendering the configuration has not, EGL has no configuration: none is not an error. */
    for (i = 0; attribs && attribs[i] != 0x3038; i += 2)
        if ((attribs[i] == 0x3040 || attribs[i] == 0x3042) && attribs[i + 1] != -1 && (attribs[i + 1] & ~config_renderable())) {
            if (num) *num = 0;
            return 1;
        }
    /* (EGL_RECORDABLE_ANDROID: as ANGLE's on Direct3D 11, which names the extension and has no such configuration.) */
    for (i = 0; attribs && attribs[i] != 0x3038; i += 2)
        if (attribs[i] == 0x3142 && attribs[i + 1] == 1) {
            if (num) *num = 0;
            return 1;
        }
    if (configs && size > 0) configs[0] = (void *)(mg_addr)0xC0F;
    if (num) *num = 1;
    return 1;
}
static MG_GLAPI unsigned e_GetConfigAttrib(void *d, void *c, int attrib, int *value)
{
    (void)d; (void)c;
    switch (attrib) {
    case 0x3024: case 0x3023: case 0x3022: case 0x3021: *value = 8; break;    /* red, green, blue, alpha */
    case 0x3025: *value = 24; break;                                          /* depth */
    case 0x3026: *value = 8; break;                                           /* stencil */
    case 0x3033: *value = 5; break;                                           /* window and pbuffer */
    case 0x3040: case 0x3042: *value = config_renderable(); break;            /* renderable and conformant: OpenGL ES 1, 2, 3 */
    case 0x302E: *value = 1; break;
    /* And the rest of what a config says, as a driver's one config of 8888 with depth and stencil would. */
    case 0x3020: *value = 32; break;                                          /* buffer size */
    case 0x303F: *value = 0x308E; break;                                      /* colour buffer type: RGB */
    case 0x3027: case 0x3034: *value = 0x3038; break;                         /* caveat, transparency: none */
    case 0x3028: *value = 1; break;                                           /* config id */
    case 0x3039: case 0x303A: *value = 1; break;                              /* binds to RGB and RGBA textures */
    case 0x303C: *value = 1; break;                                           /* max swap interval */
    case 0x302C: case 0x302A: *value = 4096; break;                           /* max pbuffer width, height */
    case 0x302B: *value = 4096 * 4096; break;                                 /* max pbuffer pixels */
    default: *value = 0;
    }
    return 1;
}
static MG_GLAPI void *e_CreateContext(void *d, void *c, void *share, const int *attribs)
{
    sb_context *x;
    int version = 1, minor = 0, i;
    (void)d;
    for (i = 0; attribs && attribs[i] != 0x3038; i += 2) {
        if (attribs[i] == 0x3098) version = attribs[i + 1];
        if (attribs[i] == 0x30FB) minor = attribs[i + 1];
    }
    mg_lock_acquire(&g_lock);
    /* Version 1 where it is made at all as ANGLE makes it: only with a configuration, refused without one ("Invalid config"). */
    if (version == 1 && (!S.es1 || !c)) {
        S.stats.refused_es1++;
        if (S.es1) S.stats.refused_es1_no_config++;
        mg_lock_release(&g_lock);
        t_egl_error = 0x3009;
        return NULL;
    }
    S.stats.last_config = c;
    /*
     * The complete mode is a driver of OpenGL ES 2.0 alone (see there); the other makes 3.0 at most, as ANGLE over
     * Direct3D 11 does. More is refused as they refuse it: EGL_BAD_MATCH.
     */
    if ((version >= 3 && g_complete && !g_complete3) || version > 3 || (version == 3 && minor > 0)) {
        S.stats.refused_versions++;
        mg_lock_release(&g_lock);
        t_egl_error = 0x3009;
        return NULL;
    }
    x = (sb_context *)calloc(1, sizeof(*x));
    x->version = version;
    x->pack_align = x->unpack_align = 4;
    x->group = share ? ((sb_context *)share)->group : ++S.groups;
    for (i = 0; i < (int)MG_COUNT(S.live) && S.live[i]; i++) { }
    if (i < (int)MG_COUNT(S.live)) S.live[i] = x;
    S.stats.contexts++;
    S.stats.contexts_alive++;
    if (version > S.stats.largest_es) S.stats.largest_es = version;
    mg_lock_release(&g_lock);
    return x;
}
static void texture_delete(u32 name);
static MG_GLAPI unsigned e_DestroyContext(void *d, void *ctx)
{
    u32 group = ctx ? ((sb_context *)ctx)->group : 0, t;
    int i;
    bool last = true;
    (void)d;
    if (!ctx) return 0;
    mg_lock_acquire(&g_lock);
    S.stats.contexts_alive--;
    for (i = 0; i < (int)MG_COUNT(S.live); i++) {
        if (S.live[i] == ctx) S.live[i] = NULL;
        else if (S.live[i] && S.live[i]->group == group) last = false;
    }
    /* As ANGLE's: the last context of a share group takes the group's textures with it (where share groups are played). */
    for (t = 1; S.share_groups && last && t < MAX_OBJECTS; t++)
        if (S.textures[t].alive && S.textures[t].group == group) texture_delete(t);
    mg_lock_release(&g_lock);
    if (t_ctx == ctx) t_ctx = NULL;
    /* As ANGLE's Display::destroyContext: the context made current to let go of its objects, then the calling thread's own
       again -- none, for a thread with none: the renderer last had no other thread's context. */
    g_renderer = t_ctx;
    free(ctx);
    return 1;
}
/* Surfaces to refuse (mg_gl_standin_refuse_surfaces): how many more, and of what size. */
static int g_refuse, g_refuse_w, g_refuse_h;
static MG_GLAPI void *e_CreatePbuffer(void *d, void *c, const int *attribs)
{
    sb_surface *s = (sb_surface *)calloc(1, sizeof(*s));
    int i;
    bool refuse;
    (void)d; (void)c;
    s->w = s->h = 1;
    for (i = 0; attribs && attribs[i] != 0x3038; i += 2) {
        if (attribs[i] == 0x3057) s->w = attribs[i + 1];
        if (attribs[i] == 0x3056) s->h = attribs[i + 1];
    }
    /* As a Direct3D with no room for the surface's textures: EGL_BAD_ALLOC. */
    mg_lock_acquire(&g_lock);
    refuse = g_refuse > 0 && s->w == g_refuse_w && s->h == g_refuse_h;
    if (refuse) {
        g_refuse--;
        S.stats.refused_surfaces++;
    }
    mg_lock_release(&g_lock);
    if (refuse) {
        free(s);
        t_egl_error = 0x3003;
        return NULL;
    }
    s->px = (u8 *)calloc((size_t)s->w * (size_t)s->h, 4);
    mg_lock_acquire(&g_lock);
    S.stats.surfaces++;
    S.stats.surfaces_alive++;
    mg_lock_release(&g_lock);
    return s;
}
static MG_GLAPI unsigned e_DestroySurface(void *d, void *surface)
{
    sb_surface *s = (sb_surface *)surface;
    (void)d;
    if (!s) return 0;
    mg_lock_acquire(&g_lock);
    S.stats.surfaces_alive--;
    mg_lock_release(&g_lock);
    if (t_surf == s) t_surf = NULL;
    free(s->px);
    free(s);
    return 1;
}
static MG_GLAPI unsigned e_MakeCurrent(void *d, void *draw, void *read, void *ctx)
{
    (void)d; (void)read;
    t_ctx = (sb_context *)ctx;
    t_surf = ctx ? (sb_surface *)draw : NULL;
    if (ctx) g_renderer = (sb_context *)ctx;
    if (t_ctx) {
        t_ctx->bound = t_surf;
        t_ctx->bound_lets = t_surf ? t_surf->lets : 0;
    }
    mg_lock_acquire(&g_lock);
    S.stats.makes++;
    mg_lock_release(&g_lock);
    /* A context made current the first time gets the surface's size as its viewport, as OpenGL has it. */
    if (t_ctx && t_surf && !t_ctx->viewport[2]) {
        t_ctx->viewport[2] = t_surf->w;
        t_ctx->viewport[3] = t_surf->h;
    }
    return 1;
}
static MG_GLAPI void *e_GetCurrentContext(void) { return t_ctx; }
static MG_GLAPI unsigned e_SwapBuffers(void *d, void *s)
{
    (void)d; (void)s;
    mg_lock_acquire(&g_lock);
    S.stats.swaps++;
    mg_lock_release(&g_lock);
    return 1;
}
static MG_GLAPI unsigned e_SwapInterval(void *d, int interval) { (void)d; (void)interval; return 1; }
/*
 * EGL_ANDROID_blob_cache: the functions the layer gives (mg_egl.c, ANGLE's programs kept on disk), kept for
 * mg_gl_standin_blob_check, which calls them as ANGLE would: as Windows' code (MG_HOSTCB), the headers giving them no other.
 */
typedef void (MG_HOSTCB *standin_set_blob)(const void *key, intptr_t key_size, const void *value, intptr_t value_size);
typedef intptr_t (MG_HOSTCB *standin_get_blob)(const void *key, intptr_t key_size, void *value, intptr_t value_size);
static standin_set_blob g_blob_set;
static standin_get_blob g_blob_get;
static MG_GLAPI void e_SetBlobCacheFuncs(void *d, standin_set_blob set, standin_get_blob get)
{
    (void)d;
    g_blob_set = set;
    g_blob_get = get;
}

bool mg_gl_standin_blob_given(void) { return g_blob_set && g_blob_get; }

int mg_gl_standin_blob_check(void)
{
    static const char key[] = "program: attribute vec4 aPosition; uniform vec4 uColor;", other[] = "another program";
    char value[300], back[300];
    intptr_t size;
    int i;
    if (!g_blob_set || !g_blob_get) return 0;
    for (i = 0; i < (int)sizeof(value); i++) value[i] = (char)(i * 7 + 3);
    g_blob_set(key, sizeof(key), value, sizeof(value));
    /* Asked with no room, the size; with room, the value; another key, nothing; a key of another size, nothing. */
    if (g_blob_get(key, sizeof(key), NULL, 0) != (intptr_t)sizeof(value)) return 2;
    memset(back, 0, sizeof(back));
    size = g_blob_get(key, sizeof(key), back, sizeof(back));
    if (size != (intptr_t)sizeof(value) || memcmp(back, value, sizeof(value))) return 3;
    if (g_blob_get(other, sizeof(other), back, sizeof(back)) != 0) return 4;
    if (g_blob_get(key, sizeof(key) - 1, back, sizeof(back)) != 0) return 5;
    /* Kept again, the new value is the one found. */
    value[0] = 'X';
    g_blob_set(key, sizeof(key), value, 10);
    if (g_blob_get(key, sizeof(key), back, sizeof(back)) != 10 || back[0] != 'X') return 6;
    return 0;
}
static MG_GLAPI unsigned e_QuerySurface(void *d, void *surface, int attrib, int *value)
{
    sb_surface *s = (sb_surface *)surface;
    (void)d;
    *value = !s ? 0 : attrib == 0x3057 ? s->w : attrib == 0x3056 ? s->h : 0;
    return s != NULL;
}

/* ---------------------------------------------------------------- shaders */

static void g_error(u32 e)
{
    if (t_ctx && !t_ctx->error) t_ctx->error = e;
}

static MG_GLAPI u32 g_CreateShader(u32 type)
{
    u32 i;
    mg_lock_acquire(&g_lock);
    for (i = 1; i < MAX_OBJECTS && S.shaders[i].alive; i++) { }
    if (i < MAX_OBJECTS) {
        S.shaders[i].alive = true;
        S.shaders[i].type = type;
        S.shaders[i].source = NULL;
    }
    mg_lock_release(&g_lock);
    return i < MAX_OBJECTS ? i : 0;
}
static MG_GLAPI void g_ShaderSource(u32 shader, i32 count, const char *const *text, const i32 *lengths)
{
    size_t n = 0;
    i32 i;
    char *s;
    if (shader >= MAX_OBJECTS || !S.shaders[shader].alive) {
        g_error(GL_INVALID_VALUE);
        return;
    }
    for (i = 0; i < count; i++) n += lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(text[i]);
    s = (char *)malloc(n + 1);
    n = 0;
    for (i = 0; i < count; i++) {
        size_t k = lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(text[i]);
        memcpy(s + n, text[i], k);
        n += k;
    }
    s[n] = 0;
    free(S.shaders[shader].source);
    S.shaders[shader].source = s;
}
static MG_GLAPI void g_CompileShader(u32 shader) { (void)shader; }
static MG_GLAPI void g_DeleteShader(u32 shader)
{
    if (shader < MAX_OBJECTS && S.shaders[shader].alive) {
        free(S.shaders[shader].source);
        memset(&S.shaders[shader], 0, sizeof(S.shaders[shader]));
    }
}
static const char *shader_log(u32 shader)
{
    static char log[64];
    snprintf(log, sizeof(log), "stand-in: shader %u compiled", (unsigned)shader);
    return log;
}
static MG_GLAPI void g_GetShaderiv(u32 shader, u32 name, i32 *v)
{
    if (shader >= MAX_OBJECTS || !S.shaders[shader].alive) {
        g_error(GL_INVALID_VALUE);
        return;
    }
    switch (name) {
    case GL_COMPILE_STATUS: *v = 1; break;
    case GL_SHADER_TYPE: *v = (i32)S.shaders[shader].type; break;
    case GL_INFO_LOG_LENGTH: *v = (i32)strlen(shader_log(shader)) + 1; break;
    case GL_SHADER_SOURCE_LENGTH: *v = S.shaders[shader].source ? (i32)strlen(S.shaders[shader].source) + 1 : 0; break;
    default: g_error(GL_INVALID_ENUM);
    }
}
static void copy_text(const char *text, i32 size, i32 *length, char *out)
{
    i32 n = (i32)strlen(text);
    if (size <= 0) {
        if (length) *length = 0;
        return;
    }
    if (n > size - 1) n = size - 1;
    memcpy(out, text, (size_t)n);
    out[n] = 0;
    if (length) *length = n;
}
static MG_GLAPI void g_GetShaderInfoLog(u32 shader, i32 size, i32 *length, char *out) { copy_text(shader_log(shader), size, length, out); }
static MG_GLAPI void g_GetShaderSource(u32 shader, i32 size, i32 *length, char *out)
{
    copy_text(shader < MAX_OBJECTS && S.shaders[shader].source ? S.shaders[shader].source : "", size, length, out);
}

/* ---------------------------------------------------------------- programs */

static MG_GLAPI u32 g_CreateProgram(void)
{
    u32 i;
    mg_lock_acquire(&g_lock);
    for (i = 1; i < MAX_OBJECTS && S.programs[i].alive; i++) { }
    if (i < MAX_OBJECTS) {
        memset(&S.programs[i], 0, sizeof(S.programs[i]));
        S.programs[i].alive = true;
    }
    mg_lock_release(&g_lock);
    return i < MAX_OBJECTS ? i : 0;
}
static bool program_ok(u32 p)
{
    if (p < MAX_OBJECTS && S.programs[p].alive) return true;
    g_error(GL_INVALID_VALUE);
    return false;
}
static MG_GLAPI void g_AttachShader(u32 p, u32 shader)
{
    if (program_ok(p) && S.programs[p].nshaders < 4) S.programs[p].shaders[S.programs[p].nshaders++] = shader;
}
static MG_GLAPI void g_DetachShader(u32 p, u32 shader) { (void)p; (void)shader; }
static MG_GLAPI void g_DeleteProgram(u32 p)
{
    if (p < MAX_OBJECTS) S.programs[p].alive = false;
}
static MG_GLAPI void g_BindAttribLocation(u32 p, u32 index, const char *name)
{
    if (!program_ok(p) || S.programs[p].nbound >= MAX_VARS) return;
    S.programs[p].bound[S.programs[p].nbound] = (i32)index;
    snprintf(S.programs[p].bound_names[S.programs[p].nbound++], 48, "%s", name);
}

static u32 type_of(const char *word)
{
    static const struct { const char *name; u32 type; } k[] = {
        { "float", GL_FLOAT }, { "vec2", GL_FLOAT_VEC2 }, { "vec3", GL_FLOAT_VEC3 }, { "vec4", GL_FLOAT_VEC4 }, { "mat4", GL_FLOAT_MAT4 },
        { "int", GL_INT }, { "sampler2D", GL_SAMPLER_2D },
    };
    size_t i;
    for (i = 0; i < MG_COUNT(k); i++)
        if (!strcmp(k[i].name, word)) return k[i].type;
    return GL_FLOAT_VEC4;
}

/* The source's declarations: "attribute|uniform|in [precision] type name;" -- one a statement, which is all the tests write. */
static void declarations(sb_var *attrs, int *nattrs, sb_var *uniforms, int *nuniforms, const char *source, bool vertex)
{
    const char *p = source;
    while (p && *p) {
        char words[4][48];
        int n = 0, k;
        const char *end = strchr(p, ';');
        if (!end) break;
        while (p < end && n < 4) {
            size_t len = 0;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            while (p + len < end && p[len] != ' ' && p[len] != '\t' && p[len] != '\n' && p[len] != '\r' && p[len] != '[') len++;
            if (!len) break;
            snprintf(words[n++], 48, "%.*s", (int)len, p);
            p += len;
            while (p < end && *p == '[') p = end;
        }
        p = end + 1;
        if (n < 3) continue;
        k = !strcmp(words[1], "lowp") || !strcmp(words[1], "mediump") || !strcmp(words[1], "highp") ? 2 : 1;
        if (k + 1 >= n) continue;
        if (!strcmp(words[0], "uniform") && *nuniforms < MAX_VARS) {
            int i, seen = 0;
            for (i = 0; i < *nuniforms; i++) seen |= !strcmp(uniforms[i].name, words[k + 1]);
            if (seen) continue;
            snprintf(uniforms[*nuniforms].name, 48, "%s", words[k + 1]);
            uniforms[*nuniforms].type = type_of(words[k]);
            uniforms[*nuniforms].location = *nuniforms;
            (*nuniforms)++;
        } else if ((!strcmp(words[0], "attribute") || (vertex && !strcmp(words[0], "in"))) && *nattrs < MAX_VARS) {
            snprintf(attrs[*nattrs].name, 48, "%s", words[k + 1]);
            attrs[*nattrs].type = type_of(words[k]);
            attrs[*nattrs].location = -1;
            (*nattrs)++;
        }
    }
}

static MG_GLAPI void g_LinkProgram(u32 p)
{
    int i, j, next = 0;
    if (!program_ok(p)) return;
    S.programs[p].nattrs = S.programs[p].nuniforms = 0;
    for (i = 0; i < S.programs[p].nshaders; i++) {
        u32 s = S.programs[p].shaders[i];
        if (s < MAX_OBJECTS && S.shaders[s].alive)
            declarations(S.programs[p].attrs, &S.programs[p].nattrs, S.programs[p].uniforms, &S.programs[p].nuniforms, S.shaders[s].source,
                         S.shaders[s].type == GL_VERTEX_SHADER);
    }
    /* Attributes bound by name keep their location; the others take the next free one. */
    for (i = 0; i < S.programs[p].nattrs; i++)
        for (j = 0; j < S.programs[p].nbound; j++)
            if (!strcmp(S.programs[p].bound_names[j], S.programs[p].attrs[i].name)) S.programs[p].attrs[i].location = S.programs[p].bound[j];
    for (i = 0; i < S.programs[p].nattrs; i++) {
        if (S.programs[p].attrs[i].location >= 0) continue;
        for (;;) {
            bool taken = false;
            for (j = 0; j < S.programs[p].nattrs; j++) taken |= S.programs[p].attrs[j].location == next;
            if (!taken) break;
            next++;
        }
        S.programs[p].attrs[i].location = next++;
    }
    S.programs[p].linked = true;
}
static const char *program_log(u32 p)
{
    static char log[64];
    snprintf(log, sizeof(log), "stand-in: program %u linked", (unsigned)p);
    return log;
}
static int max_len(int n, const char *s)
{
    int k = (int)strlen(s);
    return k > n ? k : n;
}

static MG_GLAPI void g_GetProgramiv(u32 p, u32 name, i32 *v)
{
    int i, longest = 0;
    if (!program_ok(p)) return;
    switch (name) {
    case GL_LINK_STATUS: *v = S.programs[p].linked; break;
    case GL_VALIDATE_STATUS: *v = 1; break;
    case GL_INFO_LOG_LENGTH: *v = (i32)strlen(program_log(p)) + 1; break;
    case GL_ACTIVE_ATTRIBUTES: *v = S.programs[p].nattrs; break;
    case GL_ACTIVE_UNIFORMS: *v = S.programs[p].nuniforms; break;
    case GL_ACTIVE_ATTRIBUTE_MAX_LENGTH:
        for (i = 0; i < S.programs[p].nattrs; i++) longest = max_len(longest, S.programs[p].attrs[i].name);
        *v = longest + 1;
        break;
    case GL_ACTIVE_UNIFORM_MAX_LENGTH:
        for (i = 0; i < S.programs[p].nuniforms; i++) longest = max_len(longest, S.programs[p].uniforms[i].name);
        *v = longest + 1;
        break;
    default: g_error(GL_INVALID_ENUM);
    }
}
static MG_GLAPI void g_GetProgramInfoLog(u32 p, i32 size, i32 *length, char *out) { copy_text(program_log(p), size, length, out); }
static MG_GLAPI void g_UseProgram(u32 p)
{
    if (t_ctx) t_ctx->program = p;
}
static MG_GLAPI void g_ValidateProgram(u32 p) { (void)p; }
static MG_GLAPI i32 g_GetAttribLocation(u32 p, const char *name)
{
    int i;
    if (!program_ok(p)) return -1;
    for (i = 0; i < S.programs[p].nattrs; i++)
        if (!strcmp(S.programs[p].attrs[i].name, name)) return S.programs[p].attrs[i].location;
    return -1;
}
static MG_GLAPI i32 g_GetUniformLocation(u32 p, const char *name)
{
    int i;
    if (!program_ok(p)) return -1;
    for (i = 0; i < S.programs[p].nuniforms; i++)
        if (!strcmp(S.programs[p].uniforms[i].name, name)) return S.programs[p].uniforms[i].location;
    return -1;
}
static void active(const sb_var *v, int n, u32 index, i32 size, i32 *length, i32 *count, u32 *type, char *name)
{
    if ((int)index >= n) {
        g_error(GL_INVALID_VALUE);
        return;
    }
    copy_text(v[index].name, size, length, name);
    if (count) *count = 1;
    if (type) *type = v[index].type;
}
static MG_GLAPI void g_GetActiveAttrib(u32 p, u32 index, i32 size, i32 *length, i32 *count, u32 *type, char *name)
{
    if (program_ok(p)) active(S.programs[p].attrs, S.programs[p].nattrs, index, size, length, count, type, name);
}
static MG_GLAPI void g_GetActiveUniform(u32 p, u32 index, i32 size, i32 *length, i32 *count, u32 *type, char *name)
{
    if (program_ok(p)) active(S.programs[p].uniforms, S.programs[p].nuniforms, index, size, length, count, type, name);
}
static float *uniform(i32 location)
{
    u32 p = t_ctx ? t_ctx->program : 0;
    if (!p || p >= MAX_OBJECTS || location < 0 || location >= MAX_VARS) return NULL;
    return S.programs[p].values[location];
}
static MG_GLAPI void g_Uniform1f(i32 l, float a)
{
    float *u = uniform(l);
    if (u) u[0] = a;
}
static MG_GLAPI void g_Uniform1i(i32 l, i32 a)
{
    float *u = uniform(l);
    if (u) u[0] = (float)a;
}
static MG_GLAPI void g_Uniform4f(i32 l, float a, float b, float c, float d)
{
    float *u = uniform(l);
    if (!u) return;
    u[0] = a;
    u[1] = b;
    u[2] = c;
    u[3] = d;
}
static MG_GLAPI void g_Uniform4fv(i32 l, i32 count, const float *v)
{
    float *u = uniform(l);
    if (u && count > 0) memcpy(u, v, 4 * sizeof(float));
}
static MG_GLAPI void g_UniformMatrix4fv(i32 l, i32 count, u8 transpose, const float *v)
{
    float *u = uniform(l);
    (void)transpose;
    if (u && count > 0) memcpy(u, v, 16 * sizeof(float));
}

/* ---------------------------------------------------------- buffers, state */

static u32 new_name(int kind)
{
    u32 i;
    mg_lock_acquire(&g_lock);
    for (i = 1; i < MAX_OBJECTS && (kind == 2 ? S.framebuffers[i].alive : kind ? S.textures[i].alive : S.buffers[i].alive); i++) { }
    if (i < MAX_OBJECTS) {
        if (kind == 2) {
            S.framebuffers[i].alive = true;
            S.framebuffers[i].texture = 0;
        } else if (kind) {
            S.textures[i].alive = true;
            S.textures[i].group = t_ctx ? t_ctx->group : 0;
        } else {
            S.buffers[i].alive = true;
        }
    }
    mg_lock_release(&g_lock);
    return i < MAX_OBJECTS ? i : 0;
}
static MG_GLAPI void g_GenBuffers(i32 n, u32 *names)
{
    i32 i;
    for (i = 0; i < n; i++) names[i] = new_name(0);
}
static MG_GLAPI void g_DeleteBuffers(i32 n, const u32 *names)
{
    i32 i;
    for (i = 0; i < n; i++)
        if (names[i] && names[i] < MAX_OBJECTS) {
            free(S.buffers[names[i]].data);
            memset(&S.buffers[names[i]], 0, sizeof(S.buffers[names[i]]));
        }
}
static MG_GLAPI void g_BindBuffer(u32 target, u32 name)
{
    if (!t_ctx) return;
    if (target == GL_ARRAY_BUFFER) t_ctx->array_buffer = name;
    else if (target == GL_PIXEL_PACK_BUFFER) t_ctx->pack_buffer = name;
    else if (target != GL_ELEMENT_ARRAY_BUFFER) g_error(GL_INVALID_ENUM);
}
static MG_GLAPI void g_BufferData(u32 target, intptr_t size, const void *data, u32 usage)
{
    u32 b = !t_ctx ? 0 : target == GL_ARRAY_BUFFER ? t_ctx->array_buffer : target == GL_PIXEL_PACK_BUFFER ? t_ctx->pack_buffer : 0;
    (void)usage;
    if (!b || b >= MAX_OBJECTS) {
        g_error(GL_INVALID_OPERATION);
        return;
    }
    free(S.buffers[b].data);
    S.buffers[b].data = (u8 *)calloc(1, size > 0 ? (size_t)size : 1);
    S.buffers[b].size = (size_t)size;
    if (data && size > 0) memcpy(S.buffers[b].data, data, (size_t)size);
}
static MG_GLAPI void g_GenTextures(i32 n, u32 *names)
{
    i32 i;
    for (i = 0; i < n; i++) names[i] = new_name(1);
}
static void store_release(sb_store *s)
{
    if (s && --s->refs == 0) {
        free(s->px);
        free(s);
    }
}
/* A texture deleted, under the lock: by the app, or with the last context of its share group. */
static void texture_delete(u32 name)
{
    sb_store *s = S.textures[name].store;
    /* An EGL image of it lives: ANGLE over Direct3D copies the texture for the image, which it cannot do from a
       block-compressed one, nor from any where Direct3D has no room for the copy (mg_gl_standin_set_angle_images); it says
       so and deletes the texture all the same, the image's source left freed. */
    if (s && s->images > 0 && s->source == name && (s->compressed || S.copies_fail)) {
        g_error(GL_INVALID_OPERATION);
        S.stats.orphans_failed++;
    }
    S.textures[name].alive = false;
    store_release(S.textures[name].store);
    S.textures[name].store = NULL;
}
static MG_GLAPI void g_DeleteTextures(i32 n, const u32 *names)
{
    i32 i;
    mg_lock_acquire(&g_lock);
    for (i = 0; i < n; i++)
        if (names[i] && names[i] < MAX_OBJECTS) texture_delete(names[i]);
    mg_lock_release(&g_lock);
}
static MG_GLAPI void g_BindTexture(u32 target, u32 name)
{
    (void)target;
    if (t_ctx) t_ctx->texture = name;
}
/*
 * The bytes a pixel of a format and type takes, as OpenGL ES 2.0 has them (and OpenGL ES 3's red, and red and green). Taking
 * every format but RGBA for three bytes read past the end of a glyph atlas of one byte a pixel (GL_ALPHA, 4096x1024:
 * LocalSend's Flutter engine, Impeller on OpenGL ES 2).
 */
static i32 pixel_bytes(u32 format, u32 type)
{
    if (type == 0x8363 || type == 0x8033 || type == 0x8034) return 2;      /* 5-6-5, 4-4-4-4, 5-5-5-1 */
    switch (format) {
    case 0x1906: case 0x1909: case 0x1903: return 1;                       /* GL_ALPHA, GL_LUMINANCE, GL_RED */
    case 0x190A: case 0x8227: return 2;                                    /* GL_LUMINANCE_ALPHA, GL_RG */
    case GL_RGBA: case GL_BGRA_EXT: return 4;
    default: return 3;
    }
}
/*
 * Rows of pixels, as the unpack alignment lays them out, into a store's R, G, B, A: RGBA, RGB, RGB 5-6-5, and the formats of
 * one and two bytes as OpenGL samples them (alpha alone over black, luminance as grey, red and green without blue).
 */
static void store_put(sb_store *s, i32 x, i32 y, i32 w, i32 h, u32 format, u32 type, const u8 *in)
{
    i32 bpp = pixel_bytes(format, type), align = t_ctx ? t_ctx->unpack_align : 4, r, c;
    size_t row = ((size_t)w * (size_t)bpp + (size_t)align - 1) / (size_t)align * (size_t)align;
    if (!in) return;
    for (r = 0; r < h; r++)
        for (c = 0; c < w; c++) {
            const u8 *p = in + (size_t)r * row + (size_t)c * (size_t)bpp;
            u8 *o;
            if (x + c < 0 || y + r < 0 || x + c >= s->w || y + r >= s->h) continue;
            o = s->px + ((size_t)(y + r) * (size_t)s->w + (size_t)(x + c)) * 4;
            if (type == 0x8363) {
                u16 v = (u16)(p[0] | p[1] << 8);
                o[0] = (u8)((v >> 11) * 255 / 31);
                o[1] = (u8)(((v >> 5) & 63) * 255 / 63);
                o[2] = (u8)((v & 31) * 255 / 31);
                o[3] = 255;
            } else if (type == 0x8033) {
                u16 v = (u16)(p[0] | p[1] << 8);
                o[0] = (u8)((v >> 12) * 17);
                o[1] = (u8)(((v >> 8) & 15) * 17);
                o[2] = (u8)(((v >> 4) & 15) * 17);
                o[3] = (u8)((v & 15) * 17);
            } else if (type == 0x8034) {
                u16 v = (u16)(p[0] | p[1] << 8);
                o[0] = (u8)((v >> 11) * 255 / 31);
                o[1] = (u8)(((v >> 6) & 31) * 255 / 31);
                o[2] = (u8)(((v >> 1) & 31) * 255 / 31);
                o[3] = v & 1 ? 255 : 0;
            } else if (format == 0x1906) {
                o[0] = o[1] = o[2] = 0;
                o[3] = p[0];
            } else if (format == 0x1909 || format == 0x190A) {
                o[0] = o[1] = o[2] = p[0];
                o[3] = bpp == 2 ? p[1] : 255;
            } else if (format == 0x1903 || format == 0x8227) {
                o[0] = p[0];
                o[1] = bpp == 2 ? p[1] : 0;
                o[2] = 0;
                o[3] = 255;
            } else {
                o[0] = p[format == GL_BGRA_EXT ? 2 : 0];
                o[1] = p[1];
                o[2] = p[format == GL_BGRA_EXT ? 0 : 2];
                o[3] = bpp == 4 ? p[3] : 255;
            }
        }
}
static MG_GLAPI void g_TexImage2D(u32 target, i32 level, i32 internal, i32 w, i32 h, i32 border, u32 format, u32 type, const void *pixels)
{
    u32 t = t_ctx ? t_ctx->texture : 0;
    sb_store *s;
    (void)target; (void)level; (void)internal; (void)border;
    if (!t || t >= MAX_OBJECTS || w <= 0 || h <= 0) return;
    s = (sb_store *)calloc(1, sizeof(*s));
    s->w = w;
    s->h = h;
    s->refs = 1;
    s->px = (u8 *)calloc((size_t)w * (size_t)h, 4);
    store_put(s, 0, 0, w, h, format, type, (const u8 *)pixels);
    mg_lock_acquire(&g_lock);
    store_release(S.textures[t].store);
    S.textures[t].store = s;
    S.textures[t].w = w;
    S.textures[t].h = h;
    mg_lock_release(&g_lock);
}
/* Model level zero, the only level the hardware-buffer bridge exports. */
static MG_GLAPI void g_TexStorage2DEXT(u32 target, i32 levels, u32 internal, i32 w, i32 h)
{
    g_TexImage2D(target, 0, (i32)internal, w, h, 0, GL_RGBA, 0x1401, NULL);
    mg_lock_acquire(&g_lock);
    S.stats.storage_levels = levels;
    mg_lock_release(&g_lock);
}
static MG_GLAPI void g_TexSubImage2D(u32 target, i32 level, i32 x, i32 y, i32 w, i32 h, u32 format, u32 type, const void *pixels)
{
    u32 t = t_ctx ? t_ctx->texture : 0;
    (void)target; (void)level;
    if (!t || t >= MAX_OBJECTS || !S.textures[t].store) {
        g_error(GL_INVALID_OPERATION);
        return;
    }
    store_put(S.textures[t].store, x, y, w, h, format, type, (const u8 *)pixels);
}
/* A block-compressed level: its pixels are not decoded here (they read as nothing), the store is marked so. */
static MG_GLAPI void g_CompressedTexImage2D(u32 target, i32 level, u32 internal, i32 w, i32 h, i32 border, i32 size, const void *data)
{
    u32 t = t_ctx ? t_ctx->texture : 0;
    sb_store *s;
    (void)target; (void)level; (void)internal; (void)border; (void)size; (void)data;
    if (!t || t >= MAX_OBJECTS || w <= 0 || h <= 0) {
        g_error(GL_INVALID_OPERATION);
        return;
    }
    s = (sb_store *)calloc(1, sizeof(*s));
    s->w = w;
    s->h = h;
    s->refs = 1;
    s->px = (u8 *)calloc((size_t)w * (size_t)h, 4);
    s->compressed = true;
    mg_lock_acquire(&g_lock);
    store_release(S.textures[t].store);
    S.textures[t].store = s;
    S.textures[t].w = w;
    S.textures[t].h = h;
    mg_lock_release(&g_lock);
}
/* A part of a block-compressed level: there must be a level, and it is still one; its pixels are not decoded here either. */
static MG_GLAPI void g_CompressedTexSubImage2D(u32 target, i32 level, i32 x, i32 y, i32 w, i32 h, u32 format, i32 size, const void *data)
{
    u32 t = t_ctx ? t_ctx->texture : 0;
    (void)target; (void)level; (void)x; (void)y; (void)w; (void)h; (void)format; (void)size; (void)data;
    if (!t || t >= MAX_OBJECTS || !S.textures[t].store) g_error(GL_INVALID_OPERATION);
}
/* GL_ANGLE_get_tex_level_parameter's, for GL_TEXTURE_COMPRESSED alone (the core asks it of an EGL image's texture). */
static MG_GLAPI void g_GetTexLevelParameteriv(u32 target, i32 level, u32 pname, i32 *v)
{
    u32 t = t_ctx ? t_ctx->texture : 0;
    (void)target; (void)level;
    if (pname != 0x86A1) {
        g_error(GL_INVALID_ENUM);
        return;
    }
    mg_lock_acquire(&g_lock);
    *v = t && t < MAX_OBJECTS && S.textures[t].store && S.textures[t].store->compressed;
    mg_lock_release(&g_lock);
}

/* EGL images of textures (EGL_KHR_gl_texture_2D_image): the texture's pixels, which a texture made of the image shares. */
static void *g_image_display;
void *mg_gl_standin_image_display(void) { return g_image_display; }
static MG_GLAPI void *e_CreateImage(void *d, void *ctx, unsigned target, void *buffer, const int *attribs)
{
    u32 t = (u32)(mg_addr)buffer;
    sb_image *im = NULL;
    (void)ctx; (void)attribs;
    mg_lock_acquire(&g_lock);
    g_image_display = d;
    if (target == 0x30B1 && t && t < MAX_OBJECTS && S.textures[t].alive && S.textures[t].store) {
        im = (sb_image *)calloc(1, sizeof(*im));
        im->store = S.textures[t].store;
        im->store->refs++;
        im->store->images++;
        im->store->source = t;
    }
    mg_lock_release(&g_lock);
    return im;
}
static MG_GLAPI unsigned e_DestroyImage(void *d, void *image)
{
    sb_image *im = (sb_image *)image;
    (void)d;
    if (!im) return 0;
    mg_lock_acquire(&g_lock);
    im->store->images--;
    store_release(im->store);
    mg_lock_release(&g_lock);
    free(im);
    return 1;
}
static MG_GLAPI void g_EGLImageTargetTexture2DOES(u32 target, void *image)
{
    sb_image *im = (sb_image *)image;
    u32 t = t_ctx ? t_ctx->texture : 0;
    (void)target;
    /* (No image: ANGLE's validation refuses one it does not know with GL_INVALID_VALUE.) */
    if (!im || !t || t >= MAX_OBJECTS) {
        g_error(!im ? GL_INVALID_VALUE : GL_INVALID_OPERATION);
        return;
    }
    mg_lock_acquire(&g_lock);
    im->store->refs++;
    store_release(S.textures[t].store);
    S.textures[t].store = im->store;
    S.textures[t].w = im->store->w;
    S.textures[t].h = im->store->h;
    mg_lock_release(&g_lock);
    /* An image of a block-compressed texture: ANGLE over Direct3D makes the target, holding the image, and then fails to reach
       the image's render target. */
    if (im->store->compressed) g_error(GL_INVALID_OPERATION);
}

/* Framebuffer objects with a texture for their colour: drawn into by glClear and read by glReadPixels. */
static volatile i32 g_next_name = 1000;   /* the complete mode's names (below) */
static MG_GLAPI void g_GenFramebuffers(i32 n, u32 *names)
{
    i32 i;
    /* Past the table's room (a WebView's GL makes many), names that draw nothing, as the complete mode's are. */
    for (i = 0; i < n; i++)
        if (!(names[i] = new_name(2))) names[i] = (u32)mg_atomic_add(&g_next_name, 1);
}
static MG_GLAPI void g_DeleteFramebuffers(i32 n, const u32 *names)
{
    i32 i;
    mg_lock_acquire(&g_lock);
    for (i = 0; i < n; i++)
        if (names[i] && names[i] < MAX_OBJECTS) S.framebuffers[names[i]].alive = false;
    mg_lock_release(&g_lock);
}
static MG_GLAPI void g_FramebufferTexture2D(u32 target, u32 attachment, u32 textarget, u32 texture, i32 level)
{
    i32 fb = t_ctx ? (target == GL_READ_FRAMEBUFFER ? t_ctx->read_fb : t_ctx->fb) : 0;
    (void)attachment; (void)textarget; (void)level;
    if (fb > 0 && fb < MAX_OBJECTS) S.framebuffers[fb].texture = texture;
}
static MG_GLAPI u32 g_CheckFramebufferStatus(u32 target) { (void)target; return 0x8CD5; }   /* GL_FRAMEBUFFER_COMPLETE */
/* A framebuffer object's colour attachment, as glGetFramebufferAttachmentParameteriv says it: GL_TEXTURE and its name, or GL_NONE. */
static MG_GLAPI void g_GetFramebufferAttachmentParameteriv(u32 target, u32 attachment, u32 pname, i32 *v)
{
    i32 fb = t_ctx ? (target == GL_READ_FRAMEBUFFER ? t_ctx->read_fb : t_ctx->fb) : 0;
    u32 t = fb > 0 && fb < MAX_OBJECTS && attachment == 0x8CE0 ? S.framebuffers[fb].texture : 0;
    if (!v) return;
    if (pname == 0x8CD0) *v = t ? 0x1702 : 0;       /* GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE: GL_TEXTURE, GL_NONE */
    else if (pname == 0x8CD1) *v = (i32)t;          /* GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME */
    else *v = 0;
}
/* The store of the colour texture of a framebuffer object, or NULL (none, or the window's). */
static sb_store *fb_store(i32 fb)
{
    u32 t;
    if (fb <= 0 || fb >= MAX_OBJECTS || !S.framebuffers[fb].alive) return NULL;
    t = S.framebuffers[fb].texture;
    return t && t < MAX_OBJECTS && S.textures[t].alive ? S.textures[t].store : NULL;
}
static MG_GLAPI u8 g_IsTexture(u32 name) { return name && name < MAX_OBJECTS && S.textures[name].alive; }
static MG_GLAPI void g_TexParameteri(u32 target, u32 name, i32 v) { (void)target; (void)name; (void)v; }
static MG_GLAPI void g_PixelStorei(u32 name, i32 v)
{
    if (!t_ctx) return;
    if (name == GL_PACK_ALIGNMENT) t_ctx->pack_align = v;
    else if (name == GL_UNPACK_ALIGNMENT) t_ctx->unpack_align = v;
}
static MG_GLAPI void g_BindFramebuffer(u32 target, u32 fb)
{
    if (!t_ctx) return;
    if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) t_ctx->fb = (i32)fb;
    if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER) t_ctx->read_fb = (i32)fb;
    /* (A framebuffer bound: ANGLE binds its output again at the next draw.) */
    t_ctx->bound = t_surf;
    t_ctx->bound_lets = t_surf ? t_surf->lets : 0;
}
static MG_GLAPI void g_OneEnum(u32 v) { (void)v; }
static MG_GLAPI void g_TwoEnums(u32 a, u32 b) { (void)a; (void)b; }
static MG_GLAPI void g_Nothing(void) { }
static MG_GLAPI void g_LineWidth(float w) { (void)w; }
static MG_GLAPI void g_DepthMask(u8 on) { (void)on; }
static MG_GLAPI void g_Viewport(i32 x, i32 y, i32 w, i32 h)
{
    if (!t_ctx) return;
    t_ctx->viewport[0] = x;
    t_ctx->viewport[1] = y;
    t_ctx->viewport[2] = w;
    t_ctx->viewport[3] = h;
}
static MG_GLAPI void g_Scissor(i32 x, i32 y, i32 w, i32 h) { (void)x; (void)y; (void)w; (void)h; }
static MG_GLAPI void g_ColorMask(u8 r, u8 g, u8 b, u8 a) { (void)r; (void)g; (void)b; (void)a; }
static MG_GLAPI void g_ClearColor(float r, float g, float b, float a)
{
    if (!t_ctx) return;
    t_ctx->clear[0] = r;
    t_ctx->clear[1] = g;
    t_ctx->clear[2] = b;
    t_ctx->clear[3] = a;
}
static u8 byte_of(float v) { return (u8)(v <= 0 ? 0 : v >= 1 ? 255 : (int)(v * 255.0f + 0.5f)); }
static MG_GLAPI void g_Clear(u32 mask)
{
    static volatile i32 inside;
    size_t i, n;
    u8 c[4];
    sb_store *s = t_ctx ? fb_store(t_ctx->fb) : NULL;
    bool overlapped = mg_atomic_add(&inside, 1) > 1, stale = t_ctx && t_ctx != g_renderer;
    if (g_dwell_ns) mg_sleep_ns(g_dwell_ns);
    mg_atomic_add(&inside, -1);
    if (overlapped || stale) {
        mg_lock_acquire(&g_lock);
        S.stats.overlaps += overlapped;
        S.stats.stale += stale;
        mg_lock_release(&g_lock);
    }
    if (!t_ctx || (!t_surf && !s) || !(mask & GL_COLOR_BUFFER_BIT)) return;
    for (i = 0; i < 4; i++) c[i] = byte_of(t_ctx->clear[i]);
    if (s) {
        n = (size_t)s->w * (size_t)s->h;
        for (i = 0; i < n; i++) memcpy(s->px + 4 * i, c, 4);
    } else {
        if (!held(t_surf)) {
            mg_lock_acquire(&g_lock);
            S.stats.dropped++;
            mg_lock_release(&g_lock);
            return;
        }
        n = (size_t)t_surf->w * (size_t)t_surf->h;
        for (i = 0; i < n; i++) memcpy(t_surf->px + 4 * i, c, 4);
    }
    mg_lock_acquire(&g_lock);
    S.stats.clears++;
    memcpy(S.stats.clear, t_ctx->clear, sizeof(S.stats.clear));
    mg_lock_release(&g_lock);
}
static MG_GLAPI void g_VertexAttribPointer(u32 index, i32 size, u32 type, u8 normalized, i32 stride, const void *ptr)
{
    (void)normalized;
    if (!t_ctx || index >= MAX_VARS) {
        g_error(GL_INVALID_VALUE);
        return;
    }
    t_ctx->attr[index].size = size;
    t_ctx->attr[index].type = type;
    t_ctx->attr[index].stride = stride;
    t_ctx->attr[index].ptr = ptr;
    t_ctx->attr[index].buffer = t_ctx->array_buffer;
}
static MG_GLAPI void g_EnableVertexAttribArray(u32 index)
{
    if (t_ctx && index < MAX_VARS) t_ctx->attr[index].on = true;
}
static MG_GLAPI void g_DisableVertexAttribArray(u32 index)
{
    if (t_ctx && index < MAX_VARS) t_ctx->attr[index].on = false;
}

/* One triangle, its corners in clip space, filled where pixel centres are inside it. */
static void triangle(const float v[3][4], const u8 rgba[4])
{
    float px[3], py[3], area;
    i32 x0, y0, x1, y1, X, Y, i;
    for (i = 0; i < 3; i++) {
        float w = v[i][3] != 0 ? v[i][3] : 1;
        px[i] = (float)t_ctx->viewport[0] + (v[i][0] / w + 1) * 0.5f * (float)t_ctx->viewport[2];
        py[i] = (float)t_ctx->viewport[1] + (v[i][1] / w + 1) * 0.5f * (float)t_ctx->viewport[3];
    }
    area = (px[1] - px[0]) * (py[2] - py[0]) - (px[2] - px[0]) * (py[1] - py[0]);
    if (area == 0) return;
    x0 = (i32)(px[0] < px[1] ? (px[0] < px[2] ? px[0] : px[2]) : (px[1] < px[2] ? px[1] : px[2]));
    x1 = (i32)(px[0] > px[1] ? (px[0] > px[2] ? px[0] : px[2]) : (px[1] > px[2] ? px[1] : px[2])) + 1;
    y0 = (i32)(py[0] < py[1] ? (py[0] < py[2] ? py[0] : py[2]) : (py[1] < py[2] ? py[1] : py[2]));
    y1 = (i32)(py[0] > py[1] ? (py[0] > py[2] ? py[0] : py[2]) : (py[1] > py[2] ? py[1] : py[2])) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t_surf->w) x1 = t_surf->w;
    if (y1 > t_surf->h) y1 = t_surf->h;
    for (Y = y0; Y < y1; Y++)
        for (X = x0; X < x1; X++) {
            float cx = (float)X + 0.5f, cy = (float)Y + 0.5f;
            float w0 = (px[1] - cx) * (py[2] - cy) - (px[2] - cx) * (py[1] - cy);
            float w1 = (px[2] - cx) * (py[0] - cy) - (px[0] - cx) * (py[2] - cy);
            float w2 = (px[0] - cx) * (py[1] - cy) - (px[1] - cx) * (py[0] - cy);
            if (area > 0 ? (w0 >= 0 && w1 >= 0 && w2 >= 0) : (w0 <= 0 && w1 <= 0 && w2 <= 0))
                memcpy(t_surf->px + ((size_t)Y * (size_t)t_surf->w + (size_t)X) * 4, rgba, 4);
        }
}

static MG_GLAPI void g_DrawArrays(u32 mode, i32 first, i32 count)
{
    u32 p;
    int i, position = 0, colour = -1;
    const sb_attr *a;
    const u8 *base;
    i32 stride;
    u8 rgba[4] = { 255, 255, 255, 255 };
    if (!t_ctx || !t_surf) return;
    if (!held(t_surf) || t_ctx->bound != t_surf || t_ctx->bound_lets != t_surf->lets) {
        mg_lock_acquire(&g_lock);
        S.stats.dropped++;
        mg_lock_release(&g_lock);
        return;
    }
    p = t_ctx->program;
    if (p && p < MAX_OBJECTS) {
        for (i = 0; i < S.programs[p].nattrs; i++)
            if (strstr(S.programs[p].attrs[i].name, "osition")) position = S.programs[p].attrs[i].location;
        for (i = 0; i < S.programs[p].nuniforms; i++)
            if (strstr(S.programs[p].uniforms[i].name, "olor")) colour = S.programs[p].uniforms[i].location;
        if (colour >= 0)
            for (i = 0; i < 4; i++) rgba[i] = byte_of(S.programs[p].values[colour][i]);
    }
    if (position < 0 || position >= MAX_VARS) return;
    a = &t_ctx->attr[position];
    if (!a->on || a->type != GL_FLOAT || a->size < 2) {
        g_error(GL_INVALID_OPERATION);
        return;
    }
    base = a->buffer ? (a->buffer < MAX_OBJECTS && S.buffers[a->buffer].data ? S.buffers[a->buffer].data + (size_t)(mg_addr)a->ptr : NULL) : (const u8 *)a->ptr;
    if (!base) return;
    stride = a->stride ? a->stride : a->size * 4;
    for (i = 0; i + 2 < count; i += mode == GL_TRIANGLES ? 3 : 1) {
        float v[3][4];
        int k, c;
        for (k = 0; k < 3; k++) {
            int at = mode == GL_TRIANGLE_FAN && k == 0 ? first : first + i + k;
            float f[4] = { 0, 0, 0, 1 };
            memcpy(f, base + (size_t)at * (size_t)stride, (size_t)(a->size > 4 ? 4 : a->size) * 4);
            for (c = 0; c < 4; c++) v[k][c] = f[c];
        }
        if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN) break;
        triangle((const float(*)[4])v, rgba);
    }
    mg_lock_acquire(&g_lock);
    S.stats.draws++;
    mg_lock_release(&g_lock);
}

/* Reads into a pixel pack buffer when one is bound, and garbage from a framebuffer object: the core must leave neither for its own reads. */
static MG_GLAPI void g_ReadPixels(i32 x, i32 y, i32 w, i32 h, u32 format, u32 type, void *data)
{
    u8 *out = (u8 *)data;
    i32 r, c;
    sb_store *s = t_ctx ? fb_store(t_ctx->read_fb) : NULL;
    if (s && t_ctx && !t_ctx->pack_buffer && format == GL_RGBA && type == 0x1401) {
        /* A framebuffer object with a texture: its pixels. */
        for (r = 0; r < h; r++)
            for (c = 0; c < w; c++) {
                u8 *o = out + ((size_t)r * (size_t)w + (size_t)c) * 4;
                if (y + r < 0 || y + r >= s->h || x + c < 0 || x + c >= s->w) memset(o, 0, 4);
                else memcpy(o, s->px + ((size_t)(y + r) * (size_t)s->w + (size_t)(x + c)) * 4, 4);
            }
        mg_lock_acquire(&g_lock);
        S.stats.reads++;
        mg_lock_release(&g_lock);
        return;
    }
    if (!t_ctx || !t_surf) return;
    if (t_ctx->pack_buffer) {
        u32 b = t_ctx->pack_buffer;
        if (b >= MAX_OBJECTS || !S.buffers[b].data) return;
        out = S.buffers[b].data + (size_t)(mg_addr)data;
    }
    if ((format != GL_RGBA && !(format == GL_BGRA_EXT && S.bgra)) || type != 0x1401) {
        g_error(GL_INVALID_OPERATION);
        return;
    }
    if (!held(t_surf)) {
        /* (What Direct3D's dropped copy leaves in the staging texture ANGLE reads from: nothing.) */
        for (r = 0; r < h; r++) memset(out + (size_t)r * (size_t)w * 4, 0, (size_t)w * 4);
        mg_lock_acquire(&g_lock);
        S.stats.dropped++;
        mg_lock_release(&g_lock);
        return;
    }
    for (r = 0; r < h; r++)
        for (c = 0; c < w; c++) {
            u8 *o = out + ((size_t)r * (size_t)w + (size_t)c) * 4;
            const u8 *s = t_surf->px + ((size_t)(y + r) * (size_t)t_surf->w + (size_t)(x + c)) * 4;
            if (y + r < 0 || y + r >= t_surf->h || x + c < 0 || x + c >= t_surf->w) {
                memset(o, 0, 4);
            } else if (t_ctx->read_fb) {
                memset(o, 0xEE, 4);
            } else if (format == GL_BGRA_EXT) {
                o[0] = s[2];
                o[1] = s[1];
                o[2] = s[0];
                o[3] = s[3];
            } else {
                memcpy(o, s, 4);
            }
        }
    mg_lock_acquire(&g_lock);
    S.stats.reads++;
    mg_lock_release(&g_lock);
}

static MG_GLAPI u32 g_GetError(void)
{
    u32 e = t_ctx ? t_ctx->error : 0;
    if (t_ctx) t_ctx->error = 0;
    return e;
}
/* An error of the calling thread's current context, as if a call of it had failed so: GL_OUT_OF_MEMORY where Direct3D had no room. */
void mg_gl_standin_set_error(u32 error) { g_error(error); }

/* glGetGraphicsResetStatusKHR: what a test said the contexts are to say (mg_gl_standin_set_reset_status), 0 by default. */
static volatile u32 g_reset_status;
static MG_GLAPI u32 g_GetGraphicsResetStatusKHR(void) { return g_reset_status; }
void mg_gl_standin_set_reset_status(u32 status) { g_reset_status = status; }

/*
 * GL_OES_EGL_image as ANGLE names it (glEGLImageTargetTexture2DOES, above): with it and EGL's images and fence syncs the
 * WebView's Chromium takes its GPU to share textures across threads, and draws a page straight into a canvas's pixels
 * through the platform's software table (drivers/mg_java_webview.c), as on the phone.
 */
static const char *extensions(void)
{
    if (es2_pack) return "GL_EXT_read_format_bgra GL_OES_rgb8_rgba8 GL_OES_depth24 GL_OES_EGL_image GL_ANGLE_get_tex_level_parameter "
                         "GL_NV_pixel_buffer_object GL_EXT_map_buffer_range GL_OES_mapbuffer";
    return S.bgra ? "GL_EXT_read_format_bgra GL_OES_rgb8_rgba8 GL_OES_depth24 GL_OES_EGL_image GL_ANGLE_get_tex_level_parameter"
                  : "GL_OES_rgb8_rgba8 GL_OES_depth24 GL_OES_EGL_image GL_ANGLE_get_tex_level_parameter";
}

/* What GL_VENDOR and GL_RENDERER say, where a test asked for a graphics processor's (mg_gl_standin_set_strings). */
static const char *volatile g_said_vendor, *volatile g_said_renderer;
void mg_gl_standin_set_strings(const char *vendor, const char *renderer)
{
    g_said_vendor = vendor;
    g_said_renderer = renderer;
}

static MG_GLAPI const u8 *g_GetString(u32 name)
{
    if (!t_ctx) return NULL;
    switch (name) {
    case GL_VENDOR: return (const u8 *)(g_said_vendor ? g_said_vendor : "Megler");
    case GL_RENDERER: return (const u8 *)(g_said_renderer ? g_said_renderer : "stand-in for OpenGL ES");
    case GL_VERSION:
        return (const u8 *)(t_ctx->version >= 3 ? "OpenGL ES 3.0 (stand-in)" : t_ctx->version == 2 ? "OpenGL ES 2.0 (stand-in)" : "OpenGL ES-CM 1.1 (stand-in)");
    case GL_SHADING_LANGUAGE_VERSION:
        return (const u8 *)(g_complete3 && t_ctx->version >= 3 ? "OpenGL ES GLSL ES 3.00 (stand-in)" : "OpenGL ES GLSL ES 1.00 (stand-in)");
    case GL_EXTENSIONS: return (const u8 *)extensions();
    default: g_error(GL_INVALID_ENUM); return NULL;
    }
}

static MG_GLAPI void g_GetIntegerv(u32 name, i32 *v)
{
    if (!t_ctx) return;
    switch (name) {
    case GL_MAX_TEXTURE_SIZE: *v = 4096; break;
    case GL_MAX_VERTEX_ATTRIBS: *v = MAX_VARS; break;
    case GL_VIEWPORT: memcpy(v, t_ctx->viewport, sizeof(t_ctx->viewport)); break;
    case GL_FRAMEBUFFER_BINDING: *v = t_ctx->fb; break;
    case GL_READ_FRAMEBUFFER_BINDING: *v = t_ctx->read_fb; break;
    case 0x8B9A: *v = 0x1401; break; /* GL_IMPLEMENTATION_COLOR_READ_TYPE: GL_UNSIGNED_BYTE */
    case 0x8B9B: *v = S.bgra ? GL_BGRA_EXT : GL_RGBA; break; /* GL_IMPLEMENTATION_COLOR_READ_FORMAT */
    case GL_PACK_ALIGNMENT: *v = t_ctx->pack_align; break;
    case GL_UNPACK_ALIGNMENT: *v = t_ctx->unpack_align; break;
    case GL_PIXEL_PACK_BUFFER_BINDING: *v = (i32)t_ctx->pack_buffer; break;
    case GL_CURRENT_PROGRAM: *v = (i32)t_ctx->program; break;
    case GL_ARRAY_BUFFER_BINDING: *v = (i32)t_ctx->array_buffer; break;
    case GL_TEXTURE_BINDING_2D: *v = (i32)t_ctx->texture; break;
    /* (One unit, whichever is asked for: the stand-in binds a context's textures in one place.) */
    case 0x8B4D: *v = 8; break;                     /* GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS */
    case 0x84E0: *v = 0x84C0; break;                /* GL_ACTIVE_TEXTURE: GL_TEXTURE0 */
    default:
        if (!(g_complete && complete_integer(name, v))) *v = 0;
    }
}

static MG_GLAPI void g_GetFloatv(u32 name, float *v)
{
    if (t_ctx && name == 0x0C22) memcpy(v, t_ctx->clear, sizeof(t_ctx->clear));   /* GL_COLOR_CLEAR_VALUE */
    else if (v) v[0] = 0;
}

/* ---------------------------------------------------------- complete mode
 *
 * For an app that brings a GL stack of its own and builds it on the system's EGL and OpenGL ES: the WebView's Chromium,
 * whose ANGLE runs its OpenGL ES back end over libEGL.so and libGLESv2.so, loads every entry point of EGL 1.4 and OpenGL ES
 * 2.0 by name, creates its context and queries what the driver can do, all before a page is shown -- and its pages are
 * drawn in software here, so nothing of that GL draws. In this mode (mg_gl_standin_set_complete) the stand-in is a driver
 * of OpenGL ES 2.0 only with every function there: the ones above as they are, the rest doing nothing, names made by the
 * glGen* calls, an OpenGL ES 2.0 device's limits answered, framebuffers complete, shader precision highp. The EGL
 * functions that were missing are there in either mode: they are EGL 1.4's.
 */

static MG_GLAPI unsigned e_GetConfigs(void *d, void **configs, int size, int *num)
{
    (void)d;
    if (configs && size > 0) configs[0] = (void *)(mg_addr)0xC0F;
    if (num) *num = 1;
    return 1;
}
static MG_GLAPI void *e_GetCurrentSurface(int which) { (void)which; return t_surf; }
static MG_GLAPI void *e_GetCurrentDisplay(void) { return t_ctx ? (void *)(mg_addr)0xD15 : NULL; }
/* A window surface is a surface of the window's size where the window says one, 1 x 1 otherwise: nothing shows it. */
static MG_GLAPI void *e_CreateWindowSurface(void *d, void *c, void *window, const int *attribs)
{
    (void)window;
    return e_CreatePbuffer(d, c, attribs);
}
static MG_GLAPI unsigned e_SurfaceThing(void *d, void *s, int a) { (void)d; (void)s; (void)a; return 1; }
static MG_GLAPI unsigned e_SurfaceAttrib(void *d, void *s, int a, int v) { (void)d; (void)s; (void)a; (void)v; return 1; }
static MG_GLAPI unsigned e_QueryContext(void *d, void *ctx, int attrib, int *value)
{
    (void)d;
    if (!ctx || !value) return 0;
    *value = attrib == 0x3098 ? ((sb_context *)ctx)->version : attrib == 0x3028 ? 0xC0F : attrib == 0x3086 ? 0x3084 : 0;
    return 1;
}
static MG_GLAPI unsigned e_QueryAPI(void) { return 0x30A0; }   /* EGL_OPENGL_ES_API */
static MG_GLAPI unsigned e_WaitNative(int engine) { (void)engine; return 1; }

/*
 * A function that does nothing, for every name not above. On x86 one of ANGLE's convention takes its arguments off the
 * stack itself (__stdcall): there it is one for each size they can come to, by what the core's adapter for the name puts
 * there (mg_gl_adapter_arg_bytes). Elsewhere the caller takes them, and one does for every name.
 */
#if MG_GL_ADAPTERS && MG_ARCH_X86
#define INERT(n, ...) static MG_GLAPI u32 g_Inert##n(__VA_ARGS__) { return 0; }
INERT(0, void)
INERT(4, u32 a0)
INERT(8, u32 a0, u32 a1)
INERT(12, u32 a0, u32 a1, u32 a2)
INERT(16, u32 a0, u32 a1, u32 a2, u32 a3)
INERT(20, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4)
INERT(24, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5)
INERT(28, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6)
INERT(32, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7)
INERT(36, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8)
INERT(40, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8, u32 a9)
INERT(44, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8, u32 a9, u32 a10)
INERT(48, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8, u32 a9, u32 a10, u32 a11)
INERT(52, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8, u32 a9, u32 a10, u32 a11, u32 a12)
INERT(56, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8, u32 a9, u32 a10, u32 a11, u32 a12, u32 a13)
INERT(60, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8, u32 a9, u32 a10, u32 a11, u32 a12, u32 a13, u32 a14)
INERT(64, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8, u32 a9, u32 a10, u32 a11, u32 a12, u32 a13, u32 a14,
       u32 a15)
INERT(68, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5, u32 a6, u32 a7, u32 a8, u32 a9, u32 a10, u32 a11, u32 a12, u32 a13, u32 a14,
       u32 a15, u32 a16)
static void *const k_inert[] = {
    (void *)g_Inert0, (void *)g_Inert4, (void *)g_Inert8, (void *)g_Inert12, (void *)g_Inert16, (void *)g_Inert20, (void *)g_Inert24,
    (void *)g_Inert28, (void *)g_Inert32, (void *)g_Inert36, (void *)g_Inert40, (void *)g_Inert44, (void *)g_Inert48, (void *)g_Inert52,
    (void *)g_Inert56, (void *)g_Inert60, (void *)g_Inert64, (void *)g_Inert68,
};
static void *inert_for(const char *name)
{
    int bytes = mg_gl_adapter_arg_bytes(name);
    return bytes >= 0 && bytes / 4 < (int)MG_COUNT(k_inert) ? k_inert[bytes / 4] : NULL;
}
#else
static MG_GLAPI u32 g_Inert(void) { return 0; }
static void *inert_for(const char *name)
{
    (void)name;
    return (void *)g_Inert;
}
#endif
static MG_GLAPI void g_Gen(i32 n, u32 *out)
{
    i32 i;
    for (i = 0; out && i < n; i++) out[i] = (u32)mg_atomic_add(&g_next_name, 1);
}
static MG_GLAPI void g_GetBooleanv(u32 name, u8 *v) { (void)name; if (v) v[0] = 0; }
static MG_GLAPI void g_GetParamiv3(u32 a, u32 b, i32 *v) { (void)a; (void)b; if (v) v[0] = 0; }
static MG_GLAPI void g_GetParamiv4(u32 a, u32 b, u32 c, i32 *v) { (void)a; (void)b; (void)c; if (v) v[0] = 0; }
static MG_GLAPI void g_GetShaderPrecisionFormat(u32 shader, u32 precision, i32 *range, i32 *bits)
{
    (void)shader;
    /* The low, medium and high float and int precisions of a device that has highp everywhere. */
    if (range) range[0] = range[1] = precision >= 0x8DF3 ? 31 : 127;
    if (bits) *bits = precision >= 0x8DF3 ? 0 : 23;
}
static MG_GLAPI u32 g_IsSomething(u32 name) { return name != 0; }

/* The complete mode's answers to glGetIntegerv beyond the drawing stand-in's own. */
static bool complete_integer(u32 name, i32 *v)
{
    switch (name) {
    case 0x851C: case 0x84E8: *v = 4096; return true;           /* MAX_CUBE_MAP_TEXTURE_SIZE, MAX_RENDERBUFFER_SIZE */
    case 0x0D3A: v[0] = v[1] = 4096; return true;               /* MAX_VIEWPORT_DIMS */
    case 0x8872: case 0x8B4C: *v = 16; return true;             /* MAX_TEXTURE_IMAGE_UNITS, MAX_VERTEX_TEXTURE_IMAGE_UNITS */
    case 0x8B4D: *v = 32; return true;                          /* MAX_COMBINED_TEXTURE_IMAGE_UNITS */
    case 0x8DFB: *v = 256; return true;                         /* MAX_VERTEX_UNIFORM_VECTORS */
    case 0x8DFD: *v = 224; return true;                         /* MAX_FRAGMENT_UNIFORM_VECTORS */
    case 0x8DFC: *v = 15; return true;                          /* MAX_VARYING_VECTORS */
    case 0x0D50: *v = 4; return true;                           /* SUBPIXEL_BITS */
    case 0x0D52: case 0x0D53: case 0x0D54: case 0x0D55: case 0x0D57: *v = 8; return true;   /* RED..ALPHA_BITS, STENCIL_BITS */
    case 0x0D56: *v = 24; return true;                          /* DEPTH_BITS */
    case 0x8B9B: *v = GL_RGBA; return true;                     /* IMPLEMENTATION_COLOR_READ_FORMAT */
    case 0x8B9A: *v = 0x1401; return true;                      /* IMPLEMENTATION_COLOR_READ_TYPE: UNSIGNED_BYTE */
    case 0x846D: case 0x846E: v[0] = v[1] = 1; return true;     /* ALIASED_POINT_SIZE_RANGE, ALIASED_LINE_WIDTH_RANGE */
    /* COMPRESSED_TEXTURE_FORMATS, SHADER_BINARY_FORMATS, PROGRAM_BINARY_FORMATS: as many as their NUM_ said (0), nothing
       written. Jetpack Joyride asks for the first into a vector of that size, whose data is NULL. */
    case 0x86A3: case 0x8DF8: case 0x87FF: return true;
    }
    if (!g_complete3) return false;
    /* OpenGL ES 3.0's, a device's of that version (mg_gl_standin_set_complete3). */
    switch (name) {
    case 0x821B: *v = 3; return true;                           /* MAJOR_VERSION */
    case 0x821C: *v = 0; return true;                           /* MINOR_VERSION */
    case 0x8073: *v = 2048; return true;                        /* MAX_3D_TEXTURE_SIZE */
    case 0x88FF: *v = 256; return true;                         /* MAX_ARRAY_TEXTURE_LAYERS */
    case 0x8824: case 0x8CDF: case 0x8D57: *v = 4; return true; /* MAX_DRAW_BUFFERS, MAX_COLOR_ATTACHMENTS, MAX_SAMPLES */
    case 0x8A2F: *v = 24; return true;                          /* MAX_UNIFORM_BUFFER_BINDINGS */
    case 0x8A30: *v = 16384; return true;                       /* MAX_UNIFORM_BLOCK_SIZE */
    case 0x8A2B: case 0x8A2D: *v = 12; return true;             /* MAX_VERTEX_UNIFORM_BLOCKS, MAX_FRAGMENT_UNIFORM_BLOCKS */
    case 0x8A2E: *v = 24; return true;                          /* MAX_COMBINED_UNIFORM_BLOCKS */
    case 0x8A34: *v = 256; return true;                         /* UNIFORM_BUFFER_OFFSET_ALIGNMENT */
    case 0x8C8A: *v = 64; return true;                          /* MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS */
    case 0x8C8B: case 0x8C80: *v = 4; return true;              /* MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS, _COMPONENTS */
    case 0x8D6B: *v = 0x7FFFFFFF; return true;                  /* MAX_ELEMENT_INDEX */
    case 0x9122: *v = 64; return true;                          /* MAX_VERTEX_OUTPUT_COMPONENTS */
    case 0x9125: *v = 60; return true;                          /* MAX_FRAGMENT_INPUT_COMPONENTS */
    case 0x8B4A: *v = 1024; return true;                        /* MAX_VERTEX_UNIFORM_COMPONENTS */
    case 0x8B49: *v = 896; return true;                         /* MAX_FRAGMENT_UNIFORM_COMPONENTS */
    case 0x8B4B: *v = 60; return true;                          /* MAX_VARYING_COMPONENTS */
    case 0x80E8: case 0x80E9: *v = 65536; return true;          /* MAX_ELEMENTS_VERTICES, MAX_ELEMENTS_INDICES */
    case 0x8905: *v = 7; return true;                           /* MAX_PROGRAM_TEXEL_OFFSET */
    case 0x8904: *v = -8; return true;                          /* MIN_PROGRAM_TEXEL_OFFSET */
    case 0x821D: case 0x87FE: *v = 0; return true;              /* NUM_EXTENSIONS (GL_EXTENSIONS says them), NUM_PROGRAM_BINARY_FORMATS */
    default: return false;
    }
}

/* OpenGL ES 3.0's 64-bit queries, as the 32-bit ones answer them. */
static MG_GLAPI void g_GetIntegerv(u32 name, i32 *v);
static MG_GLAPI void g_GetInteger64v(u32 name, i64 *v)
{
    i32 w[4] = { 0, 0, 0, 0 };
    if (!v) return;
    g_GetIntegerv(name, w);
    *v = w[0];
}

/*
 * glMapBufferRange: memory of the length asked for, which the app fills and the stand-in forgets at glUnmapBuffer (Unity
 * streams its dynamic vertices so: a null mapping is written through). One mapping a buffer target at a time, as GL has it.
 */
static struct {
    u32 target;
    void *p;
} g_maps[16];
static mg_lock g_maps_lock = MG_LOCK_INIT;
static MG_GLAPI void *g_MapBufferRange(u32 target, mg_addr offset, mg_addr length, u32 access)
{
    void *p;
    int i;
    (void)offset;
    (void)access;
    if (!length || length > (256u << 20)) return NULL;
    p = calloc(1, (size_t)length);
    mg_lock_acquire(&g_maps_lock);
    for (i = 0; i < (int)MG_COUNT(g_maps) && g_maps[i].p; i++) { }
    if (i < (int)MG_COUNT(g_maps)) {
        g_maps[i].target = target;
        g_maps[i].p = p;
    }
    mg_lock_release(&g_maps_lock);
    return p;
}
static MG_GLAPI u8 g_UnmapBuffer(u32 target)
{
    int i;
    mg_lock_acquire(&g_maps_lock);
    for (i = 0; i < (int)MG_COUNT(g_maps); i++)
        if (g_maps[i].p && g_maps[i].target == target) {
            free(g_maps[i].p);
            g_maps[i].p = NULL;
            break;
        }
    mg_lock_release(&g_maps_lock);
    return 1;
}
/* Fences that are signalled as they are made. */
static MG_GLAPI void *g_FenceSync(u32 condition, u32 flags) { (void)condition; (void)flags; return (void *)(mg_addr)1; }
static MG_GLAPI u32 g_ClientWaitSync(void *sync, u32 flags, u64 timeout) { (void)sync; (void)flags; (void)timeout; return 0x911A; } /* ALREADY_SIGNALED */

static void *complete_fn(const char *name)
{
    static const struct { const char *name; void *fn; } k[] = {
        { "glGenRenderbuffers", (void *)g_Gen }, { "glGenVertexArrays", (void *)g_Gen },
        { "glGenVertexArraysOES", (void *)g_Gen }, { "glGenQueries", (void *)g_Gen }, { "glGenQueriesEXT", (void *)g_Gen },
        { "glGenSamplers", (void *)g_Gen }, { "glGenTransformFeedbacks", (void *)g_Gen },
        { "glGetBooleanv", (void *)g_GetBooleanv },
        { "glGetShaderPrecisionFormat", (void *)g_GetShaderPrecisionFormat },
        { "glGetRenderbufferParameteriv", (void *)g_GetParamiv3 }, { "glGetTexParameteriv", (void *)g_GetParamiv3 },
        { "glGetTexParameterfv", (void *)g_GetParamiv3 }, { "glGetBufferParameteriv", (void *)g_GetParamiv3 },
        { "glGetVertexAttribiv", (void *)g_GetParamiv3 }, { "glGetVertexAttribfv", (void *)g_GetParamiv3 },
        { "glGetFramebufferAttachmentParameteriv", (void *)g_GetParamiv4 },
        { "glIsBuffer", (void *)g_IsSomething }, { "glIsFramebuffer", (void *)g_IsSomething }, { "glIsRenderbuffer", (void *)g_IsSomething },
        { "glIsProgram", (void *)g_IsSomething }, { "glIsShader", (void *)g_IsSomething },
    };
    static const struct { const char *name; void *fn; } k3[] = {
        { "glGetInteger64v", (void *)g_GetInteger64v }, { "glMapBufferRange", (void *)g_MapBufferRange },
        { "glUnmapBuffer", (void *)g_UnmapBuffer }, { "glFenceSync", (void *)g_FenceSync }, { "glClientWaitSync", (void *)g_ClientWaitSync },
        { "glIsVertexArray", (void *)g_IsSomething }, { "glIsSampler", (void *)g_IsSomething }, { "glIsQuery", (void *)g_IsSomething },
    };
    size_t i;
    for (i = 0; i < MG_COUNT(k); i++)
        if (!strcmp(k[i].name, name)) return k[i].fn;
    for (i = 0; g_complete3 && i < MG_COUNT(k3); i++)
        if (!strcmp(k3[i].name, name)) return k3[i].fn;
    /* Everything else of OpenGL ES 2.0 and its extensions: done, and nothing comes of it. */
    return name[0] == 'g' && name[1] == 'l' ? inert_for(name) : NULL;
}

void mg_gl_standin_set_complete(bool on) { g_complete = on; }

void mg_gl_standin_set_complete3(bool on)
{
    g_complete3 = on;
    if (on) g_complete = true;
}

/* ------------------------------------------------------------- the table */

static MG_GLAPI void pack_size(u32 target, u32 pname, i32 *value)
{
    u32 b = t_ctx ? t_ctx->pack_buffer : 0;
    *value = target == GL_PIXEL_PACK_BUFFER && pname == 0x8764 && b && b < MAX_OBJECTS ? (i32)S.buffers[b].size : 0;
}

static MG_GLAPI void *pack_map(u32 target, intptr_t offset, intptr_t length, u32 access)
{
    u32 b = t_ctx ? t_ctx->pack_buffer : 0;
    if (fail_pack_map || target != GL_PIXEL_PACK_BUFFER || offset || access != 1 || !b ||
        b >= MAX_OBJECTS || (size_t)length != S.buffers[b].size) return NULL;
    mg_atomic_add(&pack_maps, 1);
    return S.buffers[b].data;
}

static MG_GLAPI u8 pack_unmap(u32 target) { return target == GL_PIXEL_PACK_BUFFER; }

void *mg_gl_standin(const char *name)
{
    if (es2_pack) {
        if (!strcmp(name, "glGetBufferParameteriv")) return (void *)pack_size;
        if (!strcmp(name, "glMapBufferRangeEXT")) return (void *)pack_map;
        if (!strcmp(name, "glUnmapBufferOES")) return (void *)pack_unmap;
    }
    static const struct { const char *name; void *fn; } k[] = {
        { "eglGetPlatformDisplayEXT", (void *)e_GetPlatformDisplay }, { "eglGetPlatformDisplay", (void *)e_GetPlatformDisplayAttrib },
        { "eglGetDisplay", (void *)e_GetDisplay }, { "eglInitialize", (void *)e_Initialize },
        { "eglTerminate", (void *)e_Terminate }, { "eglGetError", (void *)e_GetError }, { "eglQueryString", (void *)e_QueryString },
        { "eglChooseConfig", (void *)e_ChooseConfig }, { "eglGetConfigAttrib", (void *)e_GetConfigAttrib }, { "eglCreateContext", (void *)e_CreateContext },
        { "eglDestroyContext", (void *)e_DestroyContext }, { "eglCreatePbufferSurface", (void *)e_CreatePbuffer },
        { "eglDestroySurface", (void *)e_DestroySurface }, { "eglMakeCurrent", (void *)e_MakeCurrent }, { "eglGetCurrentContext", (void *)e_GetCurrentContext },
        { "eglSwapBuffers", (void *)e_SwapBuffers }, { "eglSwapInterval", (void *)e_SwapInterval },
        { "eglSetBlobCacheFuncsANDROID", (void *)e_SetBlobCacheFuncs }, { "eglQuerySurface", (void *)e_QuerySurface },
        { "eglQuerySurfacePointerANGLE", (void *)e_QuerySurfacePointer }, { "meglerKeyedMutexANGLE", (void *)e_KeyedMutex },
        { "eglBindAPI", (void *)e_BindAPI }, { "eglReleaseThread", (void *)e_True }, { "eglWaitClient", (void *)e_True },
        { "eglGetConfigs", (void *)e_GetConfigs }, { "eglGetCurrentSurface", (void *)e_GetCurrentSurface },
        { "eglGetCurrentDisplay", (void *)e_GetCurrentDisplay }, { "eglCreateWindowSurface", (void *)e_CreateWindowSurface },
        { "eglBindTexImage", (void *)e_SurfaceThing }, { "eglReleaseTexImage", (void *)e_SurfaceThing },
        { "eglSurfaceAttrib", (void *)e_SurfaceAttrib }, { "eglQueryContext", (void *)e_QueryContext }, { "eglQueryAPI", (void *)e_QueryAPI },
        { "eglWaitGL", (void *)e_True }, { "eglWaitNative", (void *)e_WaitNative },
        { "glCreateShader", (void *)g_CreateShader }, { "glShaderSource", (void *)g_ShaderSource }, { "glCompileShader", (void *)g_CompileShader },
        { "glDeleteShader", (void *)g_DeleteShader }, { "glGetShaderiv", (void *)g_GetShaderiv }, { "glGetShaderInfoLog", (void *)g_GetShaderInfoLog },
        { "glGetShaderSource", (void *)g_GetShaderSource }, { "glCreateProgram", (void *)g_CreateProgram }, { "glAttachShader", (void *)g_AttachShader },
        { "glDetachShader", (void *)g_DetachShader }, { "glDeleteProgram", (void *)g_DeleteProgram }, { "glBindAttribLocation", (void *)g_BindAttribLocation },
        { "glLinkProgram", (void *)g_LinkProgram }, { "glGetProgramiv", (void *)g_GetProgramiv }, { "glGetProgramInfoLog", (void *)g_GetProgramInfoLog },
        { "glUseProgram", (void *)g_UseProgram }, { "glValidateProgram", (void *)g_ValidateProgram }, { "glGetAttribLocation", (void *)g_GetAttribLocation },
        { "glGetUniformLocation", (void *)g_GetUniformLocation }, { "glGetActiveAttrib", (void *)g_GetActiveAttrib },
        { "glGetActiveUniform", (void *)g_GetActiveUniform }, { "glUniform1f", (void *)g_Uniform1f }, { "glUniform1i", (void *)g_Uniform1i },
        { "glUniform4f", (void *)g_Uniform4f }, { "glUniform4fv", (void *)g_Uniform4fv }, { "glUniformMatrix4fv", (void *)g_UniformMatrix4fv },
        { "glGenBuffers", (void *)g_GenBuffers }, { "glDeleteBuffers", (void *)g_DeleteBuffers }, { "glBindBuffer", (void *)g_BindBuffer },
        { "glBufferData", (void *)g_BufferData }, { "glGenTextures", (void *)g_GenTextures }, { "glDeleteTextures", (void *)g_DeleteTextures },
        { "glBindTexture", (void *)g_BindTexture }, { "glTexImage2D", (void *)g_TexImage2D }, { "glIsTexture", (void *)g_IsTexture },
        { "glTexParameteri", (void *)g_TexParameteri }, { "glPixelStorei", (void *)g_PixelStorei }, { "glBindFramebuffer", (void *)g_BindFramebuffer },
        { "glEnable", (void *)g_OneEnum }, { "glDisable", (void *)g_OneEnum }, { "glActiveTexture", (void *)g_OneEnum }, { "glCullFace", (void *)g_OneEnum },
        { "glFrontFace", (void *)g_OneEnum }, { "glDepthFunc", (void *)g_OneEnum }, { "glBlendFunc", (void *)g_TwoEnums }, { "glHint", (void *)g_TwoEnums },
        { "glFlush", (void *)g_Nothing }, { "glFinish", (void *)g_Nothing }, { "glReleaseShaderCompiler", (void *)g_Nothing },
        { "glLineWidth", (void *)g_LineWidth }, { "glDepthMask", (void *)g_DepthMask }, { "glViewport", (void *)g_Viewport },
        { "glScissor", (void *)g_Scissor }, { "glColorMask", (void *)g_ColorMask }, { "glClearColor", (void *)g_ClearColor }, { "glClear", (void *)g_Clear },
        { "glVertexAttribPointer", (void *)g_VertexAttribPointer }, { "glEnableVertexAttribArray", (void *)g_EnableVertexAttribArray },
        { "glDisableVertexAttribArray", (void *)g_DisableVertexAttribArray }, { "glDrawArrays", (void *)g_DrawArrays },
#if !MG_MOBILE_GRAPHICS
        { "eglCreateSyncKHR", (void *)e_CreateSyncKHR }, { "eglClientWaitSyncKHR", (void *)e_ClientWaitSyncKHR },
        { "eglDestroySyncKHR", (void *)e_DestroySyncKHR },
#endif
        { "glReadPixels", (void *)g_ReadPixels }, { "glGetError", (void *)g_GetError }, { "glGetString", (void *)g_GetString },
        { "glGetIntegerv", (void *)g_GetIntegerv }, { "glGetFloatv", (void *)g_GetFloatv },
        { "glTexStorage2DEXT", (void *)g_TexStorage2DEXT },
        { "glTexSubImage2D", (void *)g_TexSubImage2D }, { "eglCreateImageKHR", (void *)e_CreateImage },
        { "glCompressedTexImage2D", (void *)g_CompressedTexImage2D }, { "glCompressedTexSubImage2D", (void *)g_CompressedTexSubImage2D },
        { "glGetTexLevelParameterivANGLE", (void *)g_GetTexLevelParameteriv },
        { "eglDestroyImageKHR", (void *)e_DestroyImage }, { "glEGLImageTargetTexture2DOES", (void *)g_EGLImageTargetTexture2DOES },
        { "glGenFramebuffers", (void *)g_GenFramebuffers }, { "glFramebufferTexture2D", (void *)g_FramebufferTexture2D },
        { "glGetFramebufferAttachmentParameteriv", (void *)g_GetFramebufferAttachmentParameteriv },
        { "glDeleteFramebuffers", (void *)g_DeleteFramebuffers },
        { "glCheckFramebufferStatus", (void *)g_CheckFramebufferStatus }, { "glGetGraphicsResetStatusKHR", (void *)g_GetGraphicsResetStatusKHR },
    };
    size_t i;
    for (i = 0; i < MG_COUNT(k); i++)
        if (!strcmp(k[i].name, name)) return k[i].fn;
    return g_complete ? complete_fn(name) : NULL;
}

void mg_gl_standin_stats_get(mg_gl_standin_stats *out)
{
    mg_lock_acquire(&g_lock);
    *out = S.stats;
    mg_lock_release(&g_lock);
}

void mg_gl_standin_set_dwell(u64 ns) { g_dwell_ns = ns; }

void mg_gl_standin_refuse_surfaces(int count, int width, int height)
{
    mg_lock_acquire(&g_lock);
    g_refuse = count;
    g_refuse_w = width;
    g_refuse_h = height;
    mg_lock_release(&g_lock);
}

void mg_gl_standin_reset(bool bgra, bool es1)
{
    es2_pack = no_sharing = false;
    mg_lock_acquire(&g_lock);
    memset(&S.stats, 0, sizeof(S.stats));
    S.bgra = bgra;
    S.es1 = es1;
    g_level = g_displays = g_displays_warp = 0;
    g_last_warp = false;
    g_refuse = 0;
    S.copies_fail = S.share_groups = false;
    g_mesa_sharing = false;
#if MG_MOBILE_GRAPHICS
    mg_lock_release(&g_lock);
#else
    g_egl_fence_waits = g_egl_fence_timeout = 0;
    mg_lock_release(&g_lock);
}

void mg_gl_standin_timeout_fence_at(int wait)
{
    mg_atomic_xchg(&g_egl_fence_waits, 0);
    mg_atomic_xchg(&g_egl_fence_timeout, wait);
#endif
}

void mg_gl_standin_set_mesa_sharing(bool on) { g_mesa_sharing = on; }

void mg_gl_standin_set_angle_images(bool copies_fail, bool share_groups)
{
    mg_lock_acquire(&g_lock);
    S.copies_fail = copies_fail;
    S.share_groups = share_groups;
    mg_lock_release(&g_lock);
}

bool mg_gl_standin_keyed(void *share_handle, bool acquire)
{
    sb_surface *s = (sb_surface *)share_handle;
    bool ok;
    if (!s) return false;
    mg_lock_acquire(&g_lock);
    ok = acquire ? s->km == 0 : s->km == 2;
    if (ok) s->km = acquire ? 2 : 0;
    mg_lock_release(&g_lock);
    return ok;
}

bool mg_gl_standin_shared(void *share_handle, const u8 **rgba, int *width, int *height)
{
    const sb_surface *s = (const sb_surface *)share_handle;
    if (!s || !s->px) return false;
    *rgba = s->px;
    *width = s->w;
    *height = s->h;
    return true;
}

u32 mg_gl_standin_pixel(int x, int y)
{
    const u8 *p;
    if (!t_surf || x < 0 || y < 0 || x >= t_surf->w || y >= t_surf->h) return 0;
    p = t_surf->px + ((size_t)y * (size_t)t_surf->w + (size_t)x) * 4;
    return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}
