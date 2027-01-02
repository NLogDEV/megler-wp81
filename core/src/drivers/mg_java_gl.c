/*
 * OpenGL ES and EGL for an app's Java, and the window they are shown in (docs/ARCHITECTURE.md, "OpenGL ES from an app's
 * Java"). In this file, in order:
 *
 *   - what mg_java_gles.c's generated natives use: a function for a name, arrays, buffers and strings as memory;
 *   - the GLES natives that are no plain call (strings, buffers, String[]), by hand;
 *   - EGL: contexts and pbuffers on the core's one display, for megler.EGLNative and for the GL threads;
 *   - the window: the views' picture over the frames of the EGL window surfaces, composed here and handed to the shell;
 *   - a swap: the frame read back, composed, shown, paced;
 *   - megler.EGLNative;
 *   - window surfaces native code makes with EGL on a SurfaceView's window (mg_java_ndk.c), the same as those of Java;
 *   - the GL thread of a GLSurfaceView (megler.Native.startGL).
 */
#include "../artvm/mg_artvm.h"
#include "mg_java_gl.h"
#ifdef MG_WP81
#include "../../include/megler_wp81_graphics.h"
static mg_phone_upload phone_upload;
static mg_phone_views phone_views;
static bool phone_adaptive = true, phone_limit_gl;
void mg_wp81_limit_gl(bool enabled) { phone_limit_gl = enabled; }

/* Only GLSurfaceView has a separate renderer size callback. Preserve
 * Android view coordinates, native EGL windows, video and density. */
static void phone_render_size(i32 *width, i32 *height)
{
    i32 short_side = *width < *height ? *width : *height;
    if (!phone_limit_gl || short_side <= 480) return;
    const i32 target = 480;
    *width = (i32)(((i64)*width * target + short_side / 2) / short_side);
    *height = (i32)(((i64)*height * target + short_side / 2) / short_side);
}
void mg_wp81_set_adaptive(bool enabled) { phone_adaptive = enabled; }
void mg_wp81_set_gl_upload(mg_phone_upload upload, mg_phone_views views)
{
    phone_upload = upload;
    phone_views = views;
}
#endif
#include "mg_java_gfx.h"

#include <stdio.h>
#if defined(__ARM_NEON) || defined(_M_ARM)
#include <arm_neon.h>
#endif

#include "../bionic/mg_bionic.h"
#include "../dvm/mg_dvm_internal.h"
#include "../mg_core.h"
#include "../host/mg_host.h"
#ifdef MG_WP81
static volatile i32 phone_period = 16666667;
static volatile i32 last_swap_ms;
void mg_wp81_refresh(unsigned hz)
{
    if (hz >= 50 && hz <= 75) mg_atomic_xchg(&phone_period, (i32)((1000000000u + hz / 2) / hz));
}
unsigned mg_wp81_period_ns(void) { return (unsigned)mg_atomic_add(&phone_period, 0); }
bool mg_wp81_gl_recent(void)
{
    const u32 then = (u32)mg_atomic_add(&last_swap_ms, 0);
    return then && (u32)(mg_time_monotonic_ns() / 1000000ull) - then < 500;
}
#endif
#include "../ndk/mg_egl.h"
#include "../ndk/mg_ndk.h"
#include "../ndk/mg_gpuname.h"
#include "../run/mg_run.h"

#define N(name) static void name(mg_jcall *c)

enum {
    GL_VENDOR = 0x1F00, GL_EXTENSIONS = 0x1F03, GL_RGBA = 0x1908, GL_BGRA_EXT = 0x80E1, GL_UNSIGNED_BYTE = 0x1401,
    GL_INFO_LOG_LENGTH = 0x8B84, GL_SHADER_SOURCE_LENGTH = 0x8B88, GL_ACTIVE_UNIFORM_MAX_LENGTH = 0x8B87,
    GL_ACTIVE_ATTRIBUTE_MAX_LENGTH = 0x8B8A, GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH = 0x8C76, GL_UNIFORM_BLOCK_NAME_LENGTH = 0x8A41,
#if MG_MOBILE_GRAPHICS
    GL_STREAM_DRAW = 0x88E0, GL_BUFFER_SIZE = 0x8764, GL_BUFFER_MAP_LENGTH = 0x9120, GL_NAME_LENGTH = 0x92F9,
    GL_FRAMEBUFFER = 0x8D40, GL_FRAMEBUFFER_BINDING = 0x8CA6, GL_READ_FRAMEBUFFER = 0x8CA8, GL_READ_FRAMEBUFFER_BINDING = 0x8CAA,
    GL_PIXEL_PACK_BUFFER = 0x88EB, GL_PIXEL_PACK_BUFFER_BINDING = 0x88ED, GL_PACK_ROW_LENGTH = 0x0D02, GL_PACK_SKIP_ROWS = 0x0D03,
    GL_PACK_SKIP_PIXELS = 0x0D04, GL_PACK_ALIGNMENT = 0x0D05, GL_STREAM_READ = 0x88E1, GL_MAP_READ_BIT = 0x0001,
};

enum {
    EGL_NONE = 0x3038, EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056, EGL_CONTEXT_CLIENT_VERSION = 0x3098, EGL_RENDERABLE_TYPE = 0x3040,
    EGL_SURFACE_TYPE = 0x3033, EGL_PBUFFER_BIT = 1, EGL_OPENGL_ES2_BIT = 4, EGL_OPENGL_ES3_BIT = 0x40, EGL_RED_SIZE = 0x3024,
    EGL_GREEN_SIZE = 0x3023, EGL_BLUE_SIZE = 0x3022, EGL_ALPHA_SIZE = 0x3021, EGL_DEPTH_SIZE = 0x3025, EGL_STENCIL_SIZE = 0x3026,
    EGL_EXTENSIONS = 0x3055, EGL_SUCCESS = 0x3000, EGL_CONTEXT_LOST = 0x300E,
#else
    GL_BUFFER_SIZE = 0x8764, GL_BUFFER_MAP_LENGTH = 0x9120, GL_NAME_LENGTH = 0x92F9,
    GL_FRAMEBUFFER = 0x8D40, GL_FRAMEBUFFER_BINDING = 0x8CA6, GL_READ_FRAMEBUFFER = 0x8CA8, GL_READ_FRAMEBUFFER_BINDING = 0x8CAA,
    GL_BACK = 0x0405, GL_READ_BUFFER = 0x0C02, GL_FRAMEBUFFER_COMPLETE = 0x8CD5,
    GL_PIXEL_PACK_BUFFER = 0x88EB, GL_STREAM_READ = 0x88E1, GL_MAP_READ_BIT = 0x0001,
};

enum {
    EGL_NONE = 0x3038, EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056, EGL_CONTEXT_CLIENT_VERSION = 0x3098, EGL_RENDERABLE_TYPE = 0x3040,
    EGL_SURFACE_TYPE = 0x3033, EGL_PBUFFER_BIT = 1, EGL_OPENGL_ES2_BIT = 4, EGL_OPENGL_ES3_BIT = 0x40, EGL_RED_SIZE = 0x3024,
    EGL_GREEN_SIZE = 0x3023, EGL_BLUE_SIZE = 0x3022, EGL_ALPHA_SIZE = 0x3021, EGL_DEPTH_SIZE = 0x3025, EGL_STENCIL_SIZE = 0x3026,
    EGL_EXTENSIONS = 0x3055, EGL_SUCCESS = 0x3000, EGL_BAD_ALLOC = 0x3003, EGL_BAD_ATTRIBUTE = 0x3004, EGL_BAD_CONFIG = 0x3005,
    EGL_BAD_MATCH = 0x3009, EGL_BAD_SURFACE = 0x300D, EGL_CONTEXT_LOST = 0x300E, EGL_LOSE_CONTEXT_ON_RESET = 0x31BF,
#endif
};

/*
 * The EGL error of the calling thread's last refused call of megler.EGLNative's (EGLNative.error: MeglerEGL's eglGetError
 * then), 0 for none: a context lost with Mesa's device (ndk/mg_egl.c, "a lost device") is EGL_CONTEXT_LOST, as on Android.
 */
static MG_THREAD_LOCAL i32 t_error;
#ifdef MG_WP81
static MG_THREAD_LOCAL void *t_ring_frame;
bool mg_wp81_ring_frame(void *handle) { return handle && handle == t_ring_frame; }
#endif

/* ------------------------------------------- for mg_java_gles.c's natives */

#define NOT_THERE ((void *)(mg_addr)1)

void *mg_java_gl_fn(void **slot, const char *name)
{
    void *f = *slot;
    if (f == NOT_THERE) return NULL;
    if (f) return f;
    f = mg_egl_host(name);
    if (!f) {
        mg_note_once("java: this OpenGL ES has no %s: the app's calls of it do nothing", name);
        *slot = NOT_THERE;
        return NULL;
    }
    *slot = f;
    return f;
}

bool mg_java_gl_array(mg_jcall *c, int k, int esize, void **out)
{
    mg_jobj *a = c->args[k].l;
    i32 offset = c->args[k + 1].i;
    *out = NULL;
    /* Android's words for it. Its own checks of how much a call needs past the offset are not made: the call is given the rest of the array. */
    if (!a) return mg_dvm_throw("java/lang/IllegalArgumentException", "array == null");
    if (offset < 0) return mg_dvm_throw("java/lang/IllegalArgumentException", "offset < 0");
    if (offset > mg_dvm_array_length(a)) return mg_dvm_throw("java/lang/IllegalArgumentException", "length - offset < needed");
    *out = (u8 *)a->u.arr.data + (size_t)offset * (size_t)esize;
    return true;
}

/* java.nio.Buffer's fields, where every buffer has them (an instance field's slot is the same in every subclass). */
static struct {
    volatile i32 state;                /* 0 not looked for, 1 found, 2 not there */
    u32 address, position, limit, shift;
} BF;

static bool buffer_fields(void)
{
    if (!BF.state) {
        mg_dvm_class *b = mg_dvm_find_class("java/nio/Buffer");
        mg_dvm_field *a = b ? mg_dvm_find_field(b, "address", false) : NULL, *p = b ? mg_dvm_find_field(b, "position", false) : NULL;
        mg_dvm_field *l = b ? mg_dvm_find_field(b, "limit", false) : NULL, *s = b ? mg_dvm_find_field(b, "_elementSizeShift", false) : NULL;
        if (!b) mg_dvm_clear_pending();
        if (a && p && l && s) {
            BF.address = a->slot;
            BF.position = p->slot;
            BF.limit = l->slot;
            BF.shift = s->slot;
        }
        mg_atomic_xchg(&BF.state, a && p && l && s ? 1 : 2);
    }
    return BF.state == 1;
}

/* A buffer's memory from its position on, and the bytes from there to its limit. */
static bool buffer_at(mg_jobj *b, void **out, size_t *left)
{
    mg_jvalue *slots, hb, offset;
    i64 address;
    i32 position, limit, shift;
    *out = NULL;
    if (left) *left = 0;
    if (!b) return true;
    if (!MG_RUNTIME_OBJ(b)) return mg_dvm_throw("java/lang/IllegalArgumentException", "Must use a native order direct Buffer");
#if MG_ARCH_ARM32
    if (mg_artvm_routed()) {
        /* ART's: the fields by name (their IDs kept), the address of a direct one or of its array's elements. */
        mg_jvalue v;
        void *base;
        i64 capacity;
        v.j = 0; mg_dvm_get_field(b, "position", &v); position = v.i;
        v.j = 0; mg_dvm_get_field(b, "limit", &v); limit = v.i;
        v.j = 0; mg_dvm_get_field(b, "_elementSizeShift", &v); shift = v.i;
        if (left) *left = limit > position ? (size_t)(limit - position) << shift : 0;
        if ((base = mg_artvm_direct_buffer(b, &capacity)) != NULL) {
            *out = (u8 *)base + ((size_t)position << shift);
            return true;
        }
        if (mg_dvm_get_field(b, "hb", &hb) && hb.l && mg_dvm_get_field(b, "offset", &offset) && (base = mg_artvm_array_address(hb.l)) != NULL) {
            *out = (u8 *)base + ((size_t)(offset.i + position) << shift);
            return true;
        }
        mg_dvm_clear_pending();
        return mg_dvm_throw("java/lang/IllegalArgumentException", "Must use a native order direct Buffer");
    }
#endif
    if (!buffer_fields()) return mg_dvm_throw("java/lang/IllegalArgumentException", "Must use a native order direct Buffer");
    slots = mg_dvm_slots(b);
    address = slots[BF.address].j;
    position = slots[BF.position].i;
    limit = slots[BF.limit].i;
    shift = slots[BF.shift].i;
    if (left) *left = limit > position ? (size_t)(limit - position) << shift : 0;
    if (address) {
        *out = (void *)(mg_addr)(address + ((i64)position << shift));
        return true;
    }
    /*
     * A buffer over an array (HeapIntBuffer and its kind): the array from arrayOffset + position, as NIOAccess gives it. GL
     * may keep the pointer past the call (glVertexAttribPointer's, until a draw): the array never moves from now on (the
     * collector's compaction).
     */
    if (mg_dvm_get_field(b, "hb", &hb) && hb.l && mg_dvm_get_field(b, "offset", &offset)) {
        mg_dvm_obj_fix(hb.l);
        *out = (u8 *)hb.l->u.arr.data + ((size_t)(offset.i + position) << shift);
        return true;
    }
    return mg_dvm_throw("java/lang/IllegalArgumentException", "Must use a native order direct Buffer");
}

bool mg_java_gl_buffer(mg_jcall *c, int k, bool needed, void **out)
{
    if (needed && !c->args[k].l) return mg_dvm_throw("java/lang/IllegalArgumentException", "buffer == null");
    return buffer_at(c->args[k].l, out, NULL);
}

bool mg_java_gl_string(mg_jcall *c, int k, const char **out)
{
    *out = mg_dvm_string_utf8(c->args[k].l);
    return *out || mg_dvm_throw("java/lang/IllegalArgumentException", "string == null");
}

/* ---------------------------------------------- the GLES natives by hand */

enum {
    F_GET_STRING, F_GET_STRINGI, F_SHADER_SOURCE, F_GET_SHADERIV, F_GET_SHADER_LOG, F_GET_PROGRAMIV, F_GET_PROGRAM_LOG, F_GET_SHADER_SOURCE,
    F_ACTIVE_ATTRIB, F_ACTIVE_UNIFORM, F_TF_VARYING, F_BLOCKIV, F_BLOCK_NAME, F_PIPELINEIV, F_PIPELINE_LOG, F_RESOURCEIV, F_RESOURCE_NAME,
    F_UNIFORM_INDICES, F_TF_VARYINGS, F_SHADER_PROGRAMV, F_MAP_RANGE, F_BUFFER_I64V, F_BUFFER_POINTERV, F_DEBUG_LOG,
    F_GET_INTEGERV, F_BIND_FRAMEBUFFER, F_BIND_BUFFER, F_PIXEL_STOREI, F_READ_PIXELS, F_FINISH, F_FLUSH,
#if !MG_MOBILE_GRAPHICS
    F_READ_BUFFER, F_FRAMEBUFFER_STATUS,
#endif
    F_GEN_BUFFERS, F_DELETE_BUFFERS, F_BUFFER_DATA, F_UNMAP_BUFFER,
    F_MAP_EXT, F_UNMAP_OES, F_BUFFER_IV, F_GEN_FENCES, F_DEL_FENCES, F_SET_FENCE, F_TEST_FENCE, F_COUNT
};
static void *g_fn[F_COUNT];
#define FN(type, id, name) ((type)mg_java_gl_fn(&g_fn[id], name))

typedef const u8 *(*fn_get_string)(u32);
typedef const u8 *(*fn_get_stringi)(u32, u32);
typedef void (*fn_shader_source)(u32, i32, const char *const *, const i32 *);
typedef void (*fn_getiv)(u32, u32, i32 *);
typedef void (*fn_text)(u32, i32, i32 *, char *);
typedef void (*fn_active)(u32, u32, i32, i32 *, void *, void *, char *);
typedef void (*fn_blockiv)(u32, u32, u32, i32 *);
typedef void (*fn_block_name)(u32, u32, i32, i32 *, char *);
typedef void (*fn_resourceiv)(u32, u32, u32, i32, const u32 *, i32, i32 *, i32 *);
typedef void (*fn_resource_name)(u32, u32, u32, i32, i32 *, char *);
typedef void (*fn_uniform_indices)(u32, i32, const char *const *, void *);
typedef void (*fn_tf_varyings)(u32, i32, const char *const *, u32);
typedef u32 (*fn_shader_programv)(u32, i32, const char *const *);
typedef void *(*fn_map_range)(u32, intptr_t, intptr_t, u32);
typedef void (*fn_buffer_i64v)(u32, u32, i64 *);
typedef void (*fn_buffer_pointerv)(u32, u32, void **);
typedef u32 (*fn_debug_log)(u32, i32, void *, void *, void *, void *, void *, void *);
typedef void (*fn_get_integerv)(u32, i32 *);
typedef void (*fn_bind)(u32, u32);
typedef void (*fn_pixel_storei)(u32, i32);
typedef void (*fn_read_pixels)(i32, i32, i32, i32, u32, u32, void *);
typedef void (*fn_gen_buffers)(i32, u32 *);
typedef void (*fn_buffer_data)(u32, intptr_t, const void *, u32);
typedef u8 (*fn_unmap_buffer)(u32);

N(gl_nothing) { (void)c; }

/* As Android answers what its own glue leaves out ("not yet implemented"): the label calls, the pointer one, a debug callback into Java. */
N(gl_not_yet) { mg_dvm_throw("java/lang/UnsupportedOperationException", "not yet implemented"); }

static mg_jobj *string_or_null(const u8 *s) { return s ? mg_dvm_new_string((const char *)s) : NULL; }

/*
 * glGetString(name): null with no context current, as on Android, whose C function gives NULL then. GL_RENDERER and
 * GL_VENDOR as Android names the graphics processor, "Adreno (TM) 530" by "Qualcomm" (ndk/mg_gpuname.c), as native code is
 * told them: an app's Java is never Chromium's.
 */
N(gl_GetString)
{
    fn_get_string f = FN(fn_get_string, F_GET_STRING, "glGetString");
    const u32 name = (u32)c->args[0].i;
    c->ret.l = f ? string_or_null(mg_gpu_told(name, f(name), f)) : NULL;
}

N(gl_GetStringi)
{
    fn_get_stringi f = FN(fn_get_stringi, F_GET_STRINGI, "glGetStringi");
    c->ret.l = f ? string_or_null(f((u32)c->args[0].i, (u32)c->args[1].i)) : NULL;
}

N(gl_ShaderSource)
{
    fn_shader_source f = FN(fn_shader_source, F_SHADER_SOURCE, "glShaderSource");
    const char *text;
    if (!f || !mg_java_gl_string(c, 1, &text)) return;
    f((u32)c->args[0].i, 1, &text, NULL);
}

/* A text of an object -- a log, a shader's source -- asked for its length first; "" when it has none. */
static mg_jobj *object_text(u32 object, u32 length_name, int getter, const char *getter_name, int reader, const char *reader_name)
{
    fn_getiv get = FN(fn_getiv, getter, getter_name);
    fn_text read = FN(fn_text, reader, reader_name);
    i32 length = 0, got = 0;
    char *text;
    mg_jobj *s;
    if (!get || !read) return mg_dvm_new_string("");
    get(object, length_name, &length);
    if (length <= 0) return mg_dvm_new_string("");
    text = (char *)mg_alloc((size_t)length + 1);
    text[0] = 0;
    read(object, length, &got, text);
    text[got > 0 && got <= length ? got : 0] = 0;
    s = mg_dvm_new_string(text);
    free(text);
    return s;
}

N(gl_GetShaderInfoLog) { c->ret.l = object_text((u32)c->args[0].i, GL_INFO_LOG_LENGTH, F_GET_SHADERIV, "glGetShaderiv", F_GET_SHADER_LOG, "glGetShaderInfoLog"); }
N(gl_GetProgramInfoLog) { c->ret.l = object_text((u32)c->args[0].i, GL_INFO_LOG_LENGTH, F_GET_PROGRAMIV, "glGetProgramiv", F_GET_PROGRAM_LOG, "glGetProgramInfoLog"); }
N(gl_GetShaderSource) { c->ret.l = object_text((u32)c->args[0].i, GL_SHADER_SOURCE_LENGTH, F_GET_SHADERIV, "glGetShaderiv", F_GET_SHADER_SOURCE, "glGetShaderSource"); }
N(gl_GetProgramPipelineInfoLog)
{
    c->ret.l = object_text((u32)c->args[0].i, GL_INFO_LOG_LENGTH, F_PIPELINEIV, "glGetProgramPipelineiv", F_PIPELINE_LOG, "glGetProgramPipelineInfoLog");
}

/*
 * The forms of glGetActiveAttrib, glGetActiveUniform and glGetTransformFeedbackVarying that return the name: the program's
 * longest name asked first (`longest`), its size and type written to two arrays with offsets (`arrays`) or two buffers.
 */
static void active_name(mg_jcall *c, bool arrays, u32 longest, int id, const char *name)
{
    fn_getiv get = FN(fn_getiv, F_GET_PROGRAMIV, "glGetProgramiv");
    fn_active f = (fn_active)mg_java_gl_fn(&g_fn[id], name);
    void *size, *type;
    i32 length = 0, got = 0;
    char *text;
    if (!get || !f) return;
    if (arrays ? !(mg_java_gl_array(c, 2, 4, &size) && mg_java_gl_array(c, 4, 4, &type)) : !(mg_java_gl_buffer(c, 2, true, &size) && mg_java_gl_buffer(c, 3, true, &type))) return;
    get((u32)c->args[0].i, longest, &length);
    if (length <= 0) length = 256;
    text = (char *)mg_alloc((size_t)length + 1);
    text[0] = 0;
    f((u32)c->args[0].i, (u32)c->args[1].i, length, &got, size, type, text);
    text[got > 0 && got <= length ? got : 0] = 0;
    c->ret.l = mg_dvm_new_string(text);
    free(text);
}

N(gl_GetActiveAttrib_a) { active_name(c, true, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, F_ACTIVE_ATTRIB, "glGetActiveAttrib"); }
N(gl_GetActiveAttrib_b) { active_name(c, false, GL_ACTIVE_ATTRIBUTE_MAX_LENGTH, F_ACTIVE_ATTRIB, "glGetActiveAttrib"); }
N(gl_GetActiveUniform_a) { active_name(c, true, GL_ACTIVE_UNIFORM_MAX_LENGTH, F_ACTIVE_UNIFORM, "glGetActiveUniform"); }
N(gl_GetActiveUniform_b) { active_name(c, false, GL_ACTIVE_UNIFORM_MAX_LENGTH, F_ACTIVE_UNIFORM, "glGetActiveUniform"); }
N(gl_GetTransformFeedbackVarying_a) { active_name(c, true, GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH, F_TF_VARYING, "glGetTransformFeedbackVarying"); }
N(gl_GetTransformFeedbackVarying_b) { active_name(c, false, GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH, F_TF_VARYING, "glGetTransformFeedbackVarying"); }
/* The form whose name is a single byte, which Android's own glue refuses so. */
N(gl_GetTransformFeedbackVarying_byte) { mg_dvm_throw("java/lang/UnsupportedOperationException", "deprecated"); }

N(gl_GetActiveUniformBlockName_s)
{
    fn_blockiv get = FN(fn_blockiv, F_BLOCKIV, "glGetActiveUniformBlockiv");
    fn_block_name f = FN(fn_block_name, F_BLOCK_NAME, "glGetActiveUniformBlockName");
    i32 length = 0, got = 0;
    char *text;
    if (!get || !f) return;
    get((u32)c->args[0].i, (u32)c->args[1].i, GL_UNIFORM_BLOCK_NAME_LENGTH, &length);
    if (length <= 0) length = 256;
    text = (char *)mg_alloc((size_t)length + 1);
    text[0] = 0;
    f((u32)c->args[0].i, (u32)c->args[1].i, length, &got, text);
    text[got > 0 && got <= length ? got : 0] = 0;
    c->ret.l = mg_dvm_new_string(text);
    free(text);
}

/* glGetActiveUniformBlockName(program, index, Buffer length, Buffer name): the name buffer's room is what C calls bufSize. */
N(gl_GetActiveUniformBlockName_b)
{
    fn_block_name f = FN(fn_block_name, F_BLOCK_NAME, "glGetActiveUniformBlockName");
    void *length, *name;
    size_t room = 0;
    if (!f || !buffer_at(c->args[2].l, &length, NULL) || !buffer_at(c->args[3].l, &name, &room)) return;
    if (!name) {
        mg_dvm_throw("java/lang/IllegalArgumentException", "uniformBlockName == null");
        return;
    }
    f((u32)c->args[0].i, (u32)c->args[1].i, (i32)room, (i32 *)length, (char *)name);
}

/* A String[] as C strings, or NULL with IllegalArgumentException pending; free the result. */
static const char **strings_of(mg_jobj *a, i32 *count)
{
    const char **v;
    i32 i, n;
    *count = 0;
    if (!a) {
        mg_dvm_throw("java/lang/IllegalArgumentException", "names == null");
        return NULL;
    }
    n = mg_dvm_array_length(a);
    v = (const char **)mg_alloc(sizeof(char *) * (size_t)(n ? n : 1));
    for (i = 0; i < n; i++) {
        v[i] = mg_dvm_string_utf8(a->u.oarr.v[i]);
        if (!v[i]) {
            free((void *)v);
            mg_dvm_throw("java/lang/IllegalArgumentException", "null string in array");
            return NULL;
        }
    }
    *count = n;
    return v;
}

static void uniform_indices(mg_jcall *c, bool array)
{
    fn_uniform_indices f = FN(fn_uniform_indices, F_UNIFORM_INDICES, "glGetUniformIndices");
    const char **names;
    void *indices;
    i32 n;
    if (!f || !(array ? mg_java_gl_array(c, 2, 4, &indices) : mg_java_gl_buffer(c, 2, true, &indices))) return;
    names = strings_of(c->args[1].l, &n);
    if (!names) return;
    f((u32)c->args[0].i, n, names, indices);
    free((void *)names);
}

N(gl_GetUniformIndices_b) { uniform_indices(c, false); }
N(gl_GetUniformIndices_a) { uniform_indices(c, true); }

N(gl_TransformFeedbackVaryings)
{
    fn_tf_varyings f = FN(fn_tf_varyings, F_TF_VARYINGS, "glTransformFeedbackVaryings");
    const char **names;
    i32 n;
    if (!f || !(names = strings_of(c->args[1].l, &n))) return;
    f((u32)c->args[0].i, n, names, (u32)c->args[2].i);
    free((void *)names);
}

N(gl_CreateShaderProgramv)
{
    fn_shader_programv f = FN(fn_shader_programv, F_SHADER_PROGRAMV, "glCreateShaderProgramv");
    const char **sources;
    i32 n;
    if (!f || !(sources = strings_of(c->args[1].l, &n))) return;
    c->ret.i = (i32)f((u32)c->args[0].i, n, sources);
    free((void *)sources);
}

/* glMapBufferRange: the mapped memory as a direct ByteBuffer of the length asked, or null. */
N(gl_MapBufferRange)
{
    fn_map_range f = FN(fn_map_range, F_MAP_RANGE, "glMapBufferRange");
    void *p = f ? f((u32)c->args[0].i, (intptr_t)c->args[1].i, (intptr_t)c->args[2].i, (u32)c->args[3].i) : NULL;
    c->ret.l = p ? mg_jni_new_direct_buffer(p, c->args[2].i) : NULL;
}

N(gl_GetBufferPointerv)
{
    fn_buffer_i64v length_of = FN(fn_buffer_i64v, F_BUFFER_I64V, "glGetBufferParameteri64v");
    fn_buffer_pointerv f = FN(fn_buffer_pointerv, F_BUFFER_POINTERV, "glGetBufferPointerv");
    i64 length = 0;
    void *p = NULL;
    if (!length_of || !f) return;
    length_of((u32)c->args[0].i, GL_BUFFER_MAP_LENGTH, &length);
    f((u32)c->args[0].i, (u32)c->args[1].i, &p);
    c->ret.l = p ? mg_jni_new_direct_buffer(p, length) : NULL;
}

N(gl_GetProgramResourceName)
{
    fn_resourceiv get = FN(fn_resourceiv, F_RESOURCEIV, "glGetProgramResourceiv");
    fn_resource_name f = FN(fn_resource_name, F_RESOURCE_NAME, "glGetProgramResourceName");
    u32 prop = GL_NAME_LENGTH;
    i32 length = 0, got = 0;
    char *text;
    if (!get || !f) return;
    get((u32)c->args[0].i, (u32)c->args[1].i, (u32)c->args[2].i, 1, &prop, 1, NULL, &length);
    if (length <= 0) length = 256;
    text = (char *)mg_alloc((size_t)length + 1);
    text[0] = 0;
    f((u32)c->args[0].i, (u32)c->args[1].i, (u32)c->args[2].i, length, &got, text);
    text[got > 0 && got <= length ? got : 0] = 0;
    c->ret.l = mg_dvm_new_string(text);
    free(text);
}

/* glGetDebugMessageLog(count, sources, types, ids, severities, lengths, ByteBuffer messageLog): the log buffer's room is bufSize. */
N(gl_GetDebugMessageLog_b)
{
    fn_debug_log f = FN(fn_debug_log, F_DEBUG_LOG, "glGetDebugMessageLog");
    void *p[6];
    size_t room = 0;
    int i;
    for (i = 0; i < 6; i++)
        if (!buffer_at(c->args[1 + i].l, &p[i], i == 5 ? &room : NULL)) return;
    if (f) c->ret.i = (i32)f((u32)c->args[0].i, (i32)room, p[0], p[1], p[2], p[3], p[4], p[5]);
}

/* ------------------------------------------------------------------- EGL */

typedef void *EGLDisplay, *EGLConfig, *EGLSurface, *EGLContext;
typedef i32 EGLint;

static struct {
    mg_lock lock;
    volatile i32 state;                /* 0 not tried, 1 ready, 2 no EGL here */
    EGLDisplay display;
    EGLConfig config;
    bool es3, surfaceless;
    u32 (*initialize)(EGLDisplay, EGLint *, EGLint *);
    u32 (*choose)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
    EGLContext (*create_context)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
    u32 (*destroy_context)(EGLDisplay, EGLContext);
    EGLSurface (*create_pbuffer)(EGLDisplay, EGLConfig, const EGLint *);
    u32 (*destroy_surface)(EGLDisplay, EGLSurface);
    u32 (*make_current)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
    EGLint (*get_error)(void);
    /* A pbuffer's Direct3D texture as a DXGI shared handle, for a shell that composes the window (megler_gfx_host.gl_frame). */
    u32 (*query_pointer)(EGLDisplay, EGLSurface, EGLint, void **);
    bool share;
    /* The context current on a thread and its version: for a swap of a window surface of native code's, in whatever context it made. */
    EGLContext (*current_context)(void);
    u32 (*query_context)(EGLDisplay, EGLContext, EGLint, EGLint *);
    /* EGL_KHR_fence_sync: a window surface's frames handed to the shell once their fence has passed, nothing waited for at the swap. */
#if MG_MOBILE_GRAPHICS
    void *(*create_sync)(EGLDisplay, EGLint, const EGLint *);
    EGLint (*client_wait)(EGLDisplay, void *, EGLint, u64);
    u32 (*destroy_sync)(EGLDisplay, void *);
    bool fences;
} E = { MG_LOCK_INIT, 0, NULL, NULL, false, false, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, false, NULL, NULL, NULL, NULL, NULL, false };
#else
    mg_egl_native_fences sync;
    bool fences;
} E = { MG_LOCK_INIT, 0, NULL, NULL, false, false, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, false, NULL, NULL, { NULL, NULL, NULL }, false };
#endif

enum { EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE = 0x3200 };

/*
 * The one configuration every context and surface of the app's Java is made with: 8 bits a channel, depth and stencil,
 * for pbuffers (a window surface is a pbuffer here), OpenGL ES 3 where the display has it.
 */
static bool pick_config(bool es3, bool depth)
{
    EGLint attribs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                         EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE };
    EGLint n = 0;
    if (es3) attribs[3] = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT;
    if (!depth) attribs[13] = attribs[15] = 0;
    return E.choose(E.display, attribs, &E.config, 1, &n) && n >= 1 && E.config;
}

#ifdef MG_WP81
/* Feature level 9_3 can export BGRA where RGBA cannot. Try matching
 * single-sample configs before creating any Java context. A query entry
 * point alone does not guarantee a usable DXGI handle. */
static bool phone_share_config(bool depth)
{
    EGLint attrs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
        EGL_OPENGL_ES2_BIT | (E.es3 ? EGL_OPENGL_ES3_BIT : 0), EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_DEPTH_SIZE, depth ? 24 : 0, EGL_STENCIL_SIZE, depth ? 8 : 0, EGL_NONE };
    EGLint dims[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLConfig choices[16];
    EGLint count = 0;
    typedef u32 (*config_attr)(EGLDisplay, EGLConfig, EGLint, EGLint *);
    config_attr get = (config_attr)mg_egl_host("eglGetConfigAttrib");
    if (!E.choose(E.display, attrs, choices, 16, &count)) return false;
    for (int i = 0; i < count && i < 16; ++i) {
        EGLint samples = 0;
        if (get && get(E.display, choices[i], 0x3031 /* EGL_SAMPLES */, &samples) && samples) continue;
        EGLSurface trial = E.create_pbuffer(E.display, choices[i], dims);
        void *handle = NULL;
        bool shared = trial && E.query_pointer(E.display, trial, EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE, &handle) && handle;
        if (trial) E.destroy_surface(E.display, trial);
        if (shared) {
            E.config = choices[i];
            mg_info("java: verified DXGI texture export on EGL configuration %d", i);
            return true;
        }
        E.get_error();
    }
    return false;
}
#endif

static bool egl_ready(void)
{
    if (E.state) return E.state == 1;
    mg_lock_acquire(&E.lock);
    if (!E.state) {
        EGLDisplay (*get_display)(void *) = (EGLDisplay(*)(void *))mg_egl_host("eglGetDisplay");
        const char *(*query)(EGLDisplay, EGLint) = (const char *(*)(EGLDisplay, EGLint))mg_egl_host("eglQueryString");
        EGLint major = 0, minor = 0;
        bool ok, depth = false;
        E.initialize = (u32(*)(EGLDisplay, EGLint *, EGLint *))mg_egl_host("eglInitialize");
        E.choose = (u32(*)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))mg_egl_host("eglChooseConfig");
        E.create_context = (EGLContext(*)(EGLDisplay, EGLConfig, EGLContext, const EGLint *))mg_egl_host("eglCreateContext");
        E.destroy_context = (u32(*)(EGLDisplay, EGLContext))mg_egl_host("eglDestroyContext");
        E.create_pbuffer = (EGLSurface(*)(EGLDisplay, EGLConfig, const EGLint *))mg_egl_host("eglCreatePbufferSurface");
        E.destroy_surface = (u32(*)(EGLDisplay, EGLSurface))mg_egl_host("eglDestroySurface");
        E.make_current = (u32(*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext))mg_egl_host("eglMakeCurrent");
        E.get_error = (EGLint(*)(void))mg_egl_host("eglGetError");
        ok = get_display && E.initialize && E.choose && E.create_context && E.destroy_context && E.create_pbuffer && E.destroy_surface && E.make_current
             && E.get_error;
        E.display = ok ? get_display(NULL) : NULL;
        ok = ok && E.display && E.initialize(E.display, &major, &minor);
        if (ok) {
            E.es3 = pick_config(true, true);
            depth = E.es3 || pick_config(false, true);
            ok = depth || pick_config(false, false);
        }
        if (ok) {
            const char *ext = query ? query(E.display, EGL_EXTENSIONS) : NULL;
            E.surfaceless = ext && strstr(ext, "EGL_KHR_surfaceless_context");
            E.query_pointer = (u32(*)(EGLDisplay, EGLSurface, EGLint, void **))mg_egl_host("eglQuerySurfacePointerANGLE");
            E.share = E.query_pointer && ext && strstr(ext, "EGL_ANGLE_surface_d3d_texture_2d_share_handle");
#ifdef MG_WP81
            if (E.query_pointer && (E.share || (ext && strstr(ext, "EGL_ANGLE_query_surface_pointer")))) {
                E.share = phone_share_config(depth);
                if (!E.share) mg_info("java: no exportable EGL pbuffer, using readback");
            }
#endif
            E.current_context = (EGLContext(*)(void))mg_egl_host("eglGetCurrentContext");
            E.query_context = (u32(*)(EGLDisplay, EGLContext, EGLint, EGLint *))mg_egl_host("eglQueryContext");
#if MG_MOBILE_GRAPHICS
            if (ext && strstr(ext, "EGL_KHR_fence_sync")) {
                E.create_sync = (void *(*)(EGLDisplay, EGLint, const EGLint *))mg_egl_host("eglCreateSyncKHR");
                E.client_wait = (EGLint(*)(EGLDisplay, void *, EGLint, u64))mg_egl_host("eglClientWaitSyncKHR");
                E.destroy_sync = (u32(*)(EGLDisplay, void *))mg_egl_host("eglDestroySyncKHR");
                E.fences = E.create_sync && E.client_wait && E.destroy_sync;
            }
#else
            E.fences = mg_egl_get_native_fences(E.display, &E.sync);
#endif
            mg_info("java: EGL for the app's Java: EGL %d.%d, OpenGL ES %s, every surface 8 bits a channel%s", (int)major, (int)minor, E.es3 ? "3 and 2" : "2",
                    E.surfaceless ? ", contexts without a surface" : "");
        } else {
            mg_warn("java: there is no EGL for the app's Java here: its contexts and surfaces are refused");
        }
        mg_atomic_xchg(&E.state, ok ? 1 : 2);
    }
    mg_lock_release(&E.lock);
    return E.state == 1;
}

typedef struct gl_ctx {
    EGLContext handle;
    int version;                       /* as made: 1, 2 or 3 */
#if MG_MOBILE_GRAPHICS
#ifdef MG_WP81
    bool es2_pack, nv_fence;
#endif
    mg_egl_pack_caps pack_caps;
    i32 bgra;                          /* frames read back as B, G, R, A: 1 yes, 0 no, -1 not asked yet */
} gl_ctx;

static gl_ctx *ctx_new(int version, const gl_ctx *share)
{
    EGLint attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext h;
    gl_ctx *x;
    int v = version < 1 ? 1 : version > 3 ? 3 : version;
    if (!egl_ready()) return NULL;
    attribs[1] = v;
    h = E.create_context(E.display, E.config, share ? share->handle : NULL, attribs);
    if (!h && v == 1) {
        /* Android always has OpenGL ES 1. ANGLE makes it, with this configuration (ndk/mg_egl.c, context_config); an EGL that does not
           gives an app that asks for it (GL10; a GLSurfaceView's default) 2, whose drawing calls of 1 do nothing. */
        mg_note_once("java: this OpenGL ES has no version 1: an app's version-1 contexts (GL10, a GLSurfaceView's default) are version 2, where the fixed-function calls do nothing");
        v = 2;
        attribs[1] = 2;
        h = E.create_context(E.display, E.config, share ? share->handle : NULL, attribs);
    }
    if (!h) {
        t_error = E.get_error();
#else
    bool bgra;                         /* the last readback used byte BGRA */
    EGLint reset_attribute;             /* the strategy this Java context requested, inherited by contexts sharing it */
} gl_ctx;

static EGLContext ctx_create(int version, const gl_ctx *share, EGLint *reset_attribute)
{
    EGLint requested = share ? share->reset_attribute : mg_egl_mesa_reset_strategy_attribute(E.display);
    EGLint attribs[] = { EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE, EGL_LOSE_CONTEXT_ON_RESET, EGL_NONE };
    EGLContext h;
    EGLint error;
    if (requested) attribs[2] = requested;
    h = E.create_context(E.display, E.config, share ? share->handle : NULL, attribs);
    if (!h) {
        error = E.get_error();
        /* A new share group can retry with the default. A shared context must match its source. */
        if (requested && !share && (error == EGL_BAD_ATTRIBUTE || error == EGL_BAD_CONFIG || error == EGL_BAD_MATCH)) {
            attribs[2] = EGL_NONE;
            h = E.create_context(E.display, E.config, NULL, attribs);
            if (h) {
                requested = 0;
                mg_note_once("java: Mesa D3D12 refused reset notification for this context; using its default reset strategy");
            } else {
                error = E.get_error();
            }
        }
        if (!h) {
            t_error = error;
            return NULL;
        }
    }
    *reset_attribute = requested;
    if (requested) mg_note_once("java: Mesa D3D12 context created with graphics reset notification");
    return h;
}

static gl_ctx *ctx_new(int version, const gl_ctx *share)
{
    EGLContext h;
    EGLint reset_attribute = 0;
    gl_ctx *x;
    int v = version < 1 ? 1 : version > 3 ? 3 : version;
    if (!egl_ready()) return NULL;
    h = ctx_create(v, share, &reset_attribute);
    if (!h && v == 1) {
        /* Android always has OpenGL ES 1. ANGLE makes it, with this configuration (ndk/mg_egl.c, context_config); an EGL that does not
           gives an app that asks for it (GL10; a GLSurfaceView's default) 2, whose drawing calls of 1 do nothing. */
        mg_note_once("java: this OpenGL ES has no version 1: an app's version-1 contexts (GL10, a GLSurfaceView's default) are version 2, where the fixed-function calls do nothing");
        v = 2;
        h = ctx_create(v, share, &reset_attribute);
    }
    if (!h) {
#endif
        mg_warn("java: no OpenGL ES %d context could be made (EGL error 0x%x)", v, (unsigned)t_error);
        return NULL;
    }
    x = (gl_ctx *)mg_alloc(sizeof(*x));
    memset(x, 0, sizeof(*x));
    x->handle = h;
    x->version = v;
#if MG_MOBILE_GRAPHICS
    x->bgra = -1;
#else
    x->reset_attribute = reset_attribute;
#endif
    return x;
}

static void ctx_free(gl_ctx *x)
{
    if (!x) return;
    E.destroy_context(E.display, x->handle);
    free(x);
}

struct layer;

typedef struct gl_surf {
    EGLSurface handle;
    EGLConfig config;                  /* what it was made with */
    int width, height;
    int content_w, content_h;          /* the part the app draws in, from the bottom left (ANativeWindow_setBuffersGeometry); 0: all */
    struct layer *layer;               /* the view it is shown at; NULL for a pbuffer of the app's own */
    u8 *pixels;                        /* where a frame is read back to, rows bottom first */
    size_t pixels_size;
    u64 due;                           /* when the next swap may return */
    void *share;                       /* its texture's DXGI shared handle, asked for at its first swap; NULL: none */
    void *mutex;                       /* the texture's keyed mutex, which ANGLE's device holds but while the shell copies a frame */
#if MG_MOBILE_GRAPHICS
    bool share_asked;
    u32 swaps;
    u64 traced_at;                     /* trace-surfaces: when its frame was last looked at */
#ifdef MG_WP81
    bool pbo_disabled;
    int slots, pending;
    u32 fences[3], pbo[3];
    u64 sync_ns, handoff_ns, wake_bias;
    u64 last_return, pace_start, gap_max, sleep_ns, late_ns, map_ns, submit_ns;
    u32 pace_samples, delayed, deferred, reads, stall_reports;
#else
    u32 pbo[2];
#endif
    bool pbo_full[2];                  /*   while the frame before is taken out of the other */
#else
    bool share_asked, mutex_failed;
    u32 swaps;
    u64 traced_at;                     /* trace-surfaces: when its frame was last looked at */
    u32 pbo[2];                        /* read_back's two pixel pack buffers, of pbo_ctx's (OpenGL ES 3): one frame read into one */
    bool pbo_full[2];                  /*   while the frame before is taken out of the other */
    bool pbo_bgra;                      /* order of the bytes in both buffers */
    bool pbo_disabled;                  /* synchronous readback until the surface is resized after a PBO failure */
#endif
    int pbo_next;
    size_t pbo_size;
    void *pbo_ctx;
    /*
     * Where the shell composes and EGL shares textures without a keyed mutex (Mesa's): RING pbuffers the app draws into in
     * turn, so that a swap waits for nothing. The one just drawn gets a fence; the one before it, whose fence has passed by
     * then, goes to the shell; the app draws on into the next, which the shell let go of two frames ago. ring_n 0: none
     * (handle alone, and a swap that finishes the frame before handing it over).
     */
    int ring_n, ring_cur, ring_prev;
    bool ring_tried;
    EGLSurface ring[3];
    void *ring_share[3];
    void *ring_fence[3];
#ifdef MG_WP81
    void *producer;
    bool producer_drained;
#endif
} gl_surf;

static void layer_attach(struct layer *l);
static void layer_detach(struct layer *l);
static void layer_unused(struct layer *l);

/* A pbuffer made with the first of `configs` EGL makes one with (the one configuration of the app's Java, or native code's). */
static gl_surf *surf_new_with(int width, int height, struct layer *l, void *const *configs, int count)
{
    EGLint attribs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    gl_surf *s;
    EGLSurface h = NULL;
    int i;
    if (!egl_ready()) return NULL;
    attribs[1] = width > 0 ? width : 1;
    attribs[3] = height > 0 ? height : 1;
    for (i = 0; i < count && !h; i++) h = E.create_pbuffer(E.display, configs[i], attribs);
    if (!h) {
        mg_warn("java: no %dx%d surface could be made (EGL error 0x%x)", (int)attribs[1], (int)attribs[3], (unsigned)E.get_error());
        if (l) layer_unused(l);
        return NULL;
    }
    s = (gl_surf *)mg_alloc(sizeof(*s));
    memset(s, 0, sizeof(*s));
    s->handle = h;
    s->config = configs[i - 1];
    s->width = attribs[1];
    s->height = attribs[3];
    s->layer = l;
    if (l) layer_attach(l);
    return s;
}

static gl_surf *surf_new(int width, int height, struct layer *l) { return surf_new_with(width, height, l, &E.config, 1); }

static void ring_drop(gl_surf *s);

static void surf_free(gl_surf *s)
{
    if (!s) return;
    if (s->layer) layer_detach(s->layer);
    ring_drop(s);
    E.destroy_surface(E.display, s->handle);
    free(s->pixels);
    free(s);
}

/* A 1x1 pbuffer of the calling thread's, for a context with no surface where EGL has no contexts without one. */
static MG_THREAD_LOCAL EGLSurface t_tiny;

static bool make_current(gl_surf *s, gl_ctx *x)
{
    EGLSurface h;
    if (!egl_ready()) return !x;
    if (!x) return E.make_current(E.display, NULL, NULL, NULL) != 0;
    h = s ? s->handle : NULL;
    if (!h && !E.surfaceless) {
        if (!t_tiny) {
            EGLint attribs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
            t_tiny = E.create_pbuffer(E.display, E.config, attribs);
        }
        h = t_tiny;
    }
    return E.make_current(E.display, h, h, x->handle) != 0;
}

/* ------------------------------------------------------------ the window */

#define MAX_LAYERS 8
enum { ROW_HOLE, ROW_COVERED, ROW_MIXED };

/* A SurfaceView EGL draws on: where it is, and its last frame. */
typedef struct layer {
    mg_jobj *view;                     /* the view (a root of the collector's while it is here); NULL: a free slot */
    int surfaces;                      /* EGL surfaces made on it that are still there */
    bool active;                       /* its frames are shown (a surface was made; the view has not lost it since) */
    bool placed;                       /* where it is on the screen is known */
    bool pending;                      /* the view said where it is (place); taken with the next picture of the views */
    i32 x, y, w, h;                    /* the view's rectangle on the screen */
    i32 px, py, pw, ph;                /* the one it said */
    int flags, pflags;                 /* how its frames go with the views (MEGLER_GL_*: over them, translucent, a media overlay); as said */
    u8 *frame;                         /* its last frame as read back, fw x fh, rows bottom first; fw 0: none */
    size_t frame_size;
    i32 fw, fh;
    bool bgra;
    u8 *rows;                          /* for each row of [y, y + h): a hole there, covered by the views, or both */
    size_t rows_size;
    bool rows_valid;
    u64 placed_at;                     /* when the view last said a new place */
    int places_said;                   /* lines the log has had of its places */
    u8 views_alpha[16];                /* trace-surfaces: the views' alpha over it, a 4 x 4 grid, rows from the top */
    u64 views_at;                      /* when that was looked at; 0: never */
} layer;

/* The window's lock: the views' picture, the composed one and the layers, and every call of the shell's present from here. */
static mg_lock g_window_lock = MG_LOCK_INIT;

static struct {
    mg_java_show_fn show;
    i32 width, height;
    bool used;                         /* a window surface has been made: the views' picture is kept from then on */
    int shell;                         /* 1: shared texture, 2: uploaded layer, -1: CPU composition */
#ifdef MG_WP81
    struct {
        u64 total_ns, slow_ns;
        int frames, cooldown;
        bool forced;
    } upload;
#endif
    u8 *views, *out;                   /* the views' last picture and the window as composed: width x height, rows top first */
    bool have_views, shown_whole;
    bool views_empty;                  /* the views' picture is stop_shell's empty one: their next picture is taken whole */
    layer layers[MAX_LAYERS];
    /* One scale map shared under g_window_lock. It holds no pixel data. */
    i32 source_width, view_width;
    u16 columns[4096];
    bool roots;
    mg_java_gl_stats stats, window;    /* in all, and as they stood at the start of the log's window */
    u64 first_swap, window_started, window_longest;
    u64 views_looked;                  /* trace-surfaces: when the views' picture was last looked at */
} C;

/*
 * The flag trace-surfaces: every three seconds, each EGL window surface's frame read back just before it is handed over (its
 * centre and a 4 x 4 grid of its pixels), with where its view said it is; and the views' picture at the same grid over it --
 * its alpha, 0 where the hole lets the frame through -- as the views were last shown. What tells a black frame from a frame
 * the views hide. (The views' picture is read back for it where the shell draws it: a read-back every three seconds.)
 */
static bool trace_surfaces(void)
{
    static volatile i32 state;         /* 0 not asked yet, 1 off, 2 on */
    if (!state) mg_atomic_xchg(&state, mg_flag("trace-surfaces") ? 2 : 1);
    return state == 2;
}
#define TRACE_EVERY 3000000000ull

/* The shell's drawing, which composes the window where it can (mg_java_gl_set_shell). */
static const megler_gfx_host *g_shell;

void mg_java_gl_set_shell(const megler_gfx_host *gfx) { g_shell = gfx; }

const megler_gfx_host *mg_java_gl_shell(void) { return g_shell; }

static i32 max_i(i32 a, i32 b) { return a > b ? a : b; }
static i32 min_i(i32 a, i32 b) { return a < b ? a : b; }

/* With the lock held. A missing view plane means every pixel is zero.
 * Games without Android overlays only need the output buffer. */
static void compose_here(void)
{
    size_t n = (size_t)C.width * (size_t)C.height * 4;
    if (C.out || !n) return;
    C.out = (u8 *)mg_alloc(n);
}

/*
 * When the first window surface is made: who composes the window from now on. The shell, on its graphics processor, where
 * it can (megler_gfx_host.gl_frame and gl_place, with present) and EGL hands out the surfaces' textures (ANGLE's share
 * handles): the frames are then never read back, nor the views out of the memory. Else here, the views' picture kept and
 * the frames read back; an app without a window surface never pays for either.
 */
static void use_window(void)
{
    if (C.used || C.width <= 0 || C.height <= 0) return;
    C.used = true;
    /* (The flag gl-compose-here: the core composes, as where the shell cannot -- to tell the shell's composing from the rest on a phone.) */
    if (mg_flag("gl-compose-here")) mg_warn("java: the flag gl-compose-here: the window with OpenGL ES views is composed here, the frames read back");
    else if (g_shell && g_shell->gl_frame && g_shell->gl_place && g_shell->present && E.share) {
        C.shell = 1;
        mg_info("java: the app draws with EGL on a view: from now on its window is composed by the shell, the views over OpenGL's frames, "
                "on the graphics processor (the surfaces' textures shared, nothing read back)");
        return;
    }
#ifdef MG_WP81
    else if (phone_upload && g_shell && g_shell->gl_place && g_shell->present && !E.share) {
        /* Keep the views on the GPU even when ANGLE cannot export a
           texture. Only the completed GL layer crosses the CPU. */
        C.shell = 2;
        C.upload.forced = !phone_adaptive || mg_flag("gl-compose-upload");
        mg_info("java: the app draws with EGL on a view: from now on its window is composed by the shell (uploaded GL layers)");
        return;
    }
#endif
    C.shell = -1;
    compose_here();
    mg_info("java: the app draws with EGL on a view: from now on its window is composed here, the views over OpenGL's frames%s",
            g_shell && g_shell->gl_frame && !E.share ? " (this EGL does not share its surfaces' textures)" : "");
}

static int layer_index(const struct layer *l);

/* With the lock held: the shell is told where a layer's frames go (width 0: nowhere), when it composes the window. */
static void tell_place(struct layer *l, bool shown);

/* With the lock held: the shell could not take a frame; the window is composed here from now on, from the next picture of the views on. */
static void stop_shell(bool retained_views)
{
    int i;
    if (C.shell <= 0) return;
    C.shell = -1;
    compose_here();
    /*
     * The views' picture is here only once they draw again, and an app that only draws with OpenGL does not redraw them
     * (GTA: Vice City on Mesa, whose second surface had no shared texture: every frame after was read back and none
     * shown, a black screen). Until they do, they are taken as nothing over the frames: compose_here's picture is empty.
     * Their first picture after is taken whole, whatever part of it they say changed (views_empty).
     */
    C.have_views = true;
    C.views_empty = !retained_views;
    C.shown_whole = false;
    for (i = 0; i < MAX_LAYERS; i++)
        if (C.layers[i].view) g_shell->gl_place(g_shell->user, i, 0, 0, 0, 0, 0);
    if (!retained_views) mg_warn("java: the shell did not take an OpenGL ES frame: from now on the window is composed here, the frames read back");
}

static layer *layer_of(mg_jobj *view, bool make)
{
    int i, free_slot = -1;
    for (i = 0; i < MAX_LAYERS; i++) {
        if (C.layers[i].view == view) return &C.layers[i];
        if (!C.layers[i].view && free_slot < 0) free_slot = i;
    }
    if (!make || free_slot < 0) {
        if (make) mg_note_once("java: more than %d views draw with EGL at once: the others' frames are not shown", MAX_LAYERS);
        return NULL;
    }
    memset(&C.layers[free_slot], 0, sizeof(layer));
    C.layers[free_slot].view = view;
    return &C.layers[free_slot];
}

static int layer_index(const struct layer *l) { return (int)(l - C.layers); }

static void tell_place(struct layer *l, bool shown)
{
    if (C.shell <= 0) return;
    if (shown && l->placed) g_shell->gl_place(g_shell->user, layer_index(l), l->x, l->y, l->w, l->h, l->flags);
    else g_shell->gl_place(g_shell->user, layer_index(l), 0, 0, 0, 0, 0);
}

/* A layer whose frame is in the window: its view's, on, placed, with a frame. */
static bool layer_shown(const layer *l) { return l->view && l->active && l->placed && l->w > 0 && l->h > 0; }

/* Whether a layer over the views is shown in [x0, x1) x [y0, y1): then a part is composed whole (compose_part). */
static bool above_in(i32 x0, i32 y0, i32 x1, i32 y1)
{
    int i;
    for (i = 0; i < MAX_LAYERS; i++) {
        const layer *l = &C.layers[i];
        if (layer_shown(l) && (l->flags & MEGLER_GL_ABOVE) && l->x < x1 && l->x + l->w > x0 && l->y < y1 && l->y + l->h > y0) return true;
    }
    return false;
}

/* Whether another layer shown crosses a layer's rectangle. */
static bool crossed(const layer *l)
{
    int i;
    for (i = 0; i < MAX_LAYERS; i++) {
        const layer *o = &C.layers[i];
        if (o != l && layer_shown(o) && o->x < l->x + l->w && o->x + o->w > l->x && o->y < l->y + l->h && o->y + o->h > l->y) return true;
    }
    return false;
}

/* The window's composed picture is the views' there again: no frame under them. */
static void copy_views(i32 x0, i32 y0, i32 x1, i32 y1)
{
    size_t stride = (size_t)C.width * 4;
    i32 r;
    x0 = max_i(x0, 0);
    y0 = max_i(y0, 0);
    x1 = min_i(x1, C.width);
    y1 = min_i(y1, C.height);
    for (r = y0; r < y1 && x0 < x1; r++) {
        size_t offset = (size_t)r * stride + (size_t)x0 * 4;
        if (C.views) memcpy(C.out + offset, C.views + offset, (size_t)(x1 - x0) * 4);
        else memset(C.out + offset, 0, (size_t)(x1 - x0) * 4);
    }
}

/* Hands the composed picture to the shell, of which [x0, x1) x [y0, y1) changed. The first time, all of it. */
static void show_part(i32 x0, i32 y0, i32 x1, i32 y1)
{
    i32 part[4];
    part[0] = max_i(x0, 0);
    part[1] = max_i(y0, 0);
    part[2] = min_i(x1, C.width);
    part[3] = min_i(y1, C.height);
    if (part[2] <= part[0] || part[3] <= part[1]) return;
    if (!C.shown_whole) {
        part[0] = part[1] = 0;
        part[2] = C.width;
        part[3] = C.height;
        C.shown_whole = true;
    }
    if (C.show) C.show(C.out, C.width, C.height, C.width * 4, part);
}

/* Read only until we know a row needs blending. A transparent or fully
 * covered row must be uniform across the entire visible part of the layer. */
static u8 row_kind(const u8 *pixels, i32 count)
{
    u8 alpha = pixels[3];
    if (alpha != 0 && alpha != 255) return ROW_MIXED;
#if defined(__ARM_NEON) || defined(_M_ARM)
    const u64 expected = alpha ? UINT64_MAX : 0;
    while (count >= 8) {
        uint8x8x4_t block = vld4_u8(pixels);
        if (vget_lane_u64(vreinterpret_u64_u8(block.val[3]), 0) != expected) return ROW_MIXED;
        pixels += 32;
        count -= 8;
    }
#endif
    for (; count > 0; --count, pixels += 4)
        if (pixels[3] != alpha) return ROW_MIXED;
    return alpha ? ROW_COVERED : ROW_HOLE;
}

static void classify(layer *l, i32 top, i32 bottom)
{
    i32 x0 = max_i(l->x, 0), x1 = min_i(l->x + l->w, C.width);
    top = max_i(top, max_i(l->y, 0));
    bottom = min_i(bottom, min_i(l->y + l->h, C.height));
    for (i32 r = top; r < bottom; r++) {
        l->rows[r - l->y] = x1 <= x0 ? ROW_COVERED : !C.views ? ROW_HOLE :
            row_kind(C.views + ((size_t)r * C.width + x0) * 4, x1 - x0);
    }
}

/* Nearest-neighbour sampling is identical on every row. Index relative to
 * the layer, so clipping and moving it never change the sampling phase.
 * Oversized surfaces keep the original exact calculation. */
static const u16 *scale_columns(const layer *l)
{
    if (l->fw == l->w || l->fw > UINT16_MAX || l->w > (i32)MG_COUNT(C.columns)) return NULL;
    if (C.source_width != l->fw || C.view_width != l->w) {
        for (i32 i = 0; i < l->w; ++i) C.columns[i] = (u16)(i * l->fw / l->w);
        C.source_width = l->fw;
        C.view_width = l->w;
    }
    return C.columns;
}

static inline i32 source_x(const layer *l, const u16 *columns, i32 x)
{
    if (columns) return columns[x];
    return l->w == l->fw ? x : (i32)((i64)x * l->fw / l->w);
}

/* No view pixels to blend. Use the same opaque conversion for a layer
 * above the views and for RGBA drawn through a hole in them. */
static void opaque_row(u8 *dst, const u8 *row, i32 start, i32 count, bool bgra, const u16 *columns)
{
    if (columns) {
        for (i32 i = 0; i < count; ++i, dst += 4) {
            const u8 *pixel = row + columns[start + i] * 4;
            dst[0] = pixel[bgra ? 0 : 2];
            dst[1] = pixel[1];
            dst[2] = pixel[bgra ? 2 : 0];
            dst[3] = 255;
        }
        return;
    }
    const u8 *src = row + (size_t)start * 4;
#if defined(__ARM_NEON) || defined(_M_ARM)
    while (count >= 8) {
        uint8x8x4_t block = vld4_u8(src);
        if (!bgra) {
            uint8x8_t red = block.val[0];
            block.val[0] = block.val[2];
            block.val[2] = red;
        }
        block.val[3] = vdup_n_u8(255);
        vst4_u8(dst, block);
        src += 32;
        dst += 32;
        count -= 8;
    }
#endif
    for (; count > 0; --count, src += 4, dst += 4) {
        dst[0] = src[bgra ? 0 : 2];
        dst[1] = src[1];
        dst[2] = src[bgra ? 2 : 0];
        dst[3] = 255;
    }
}

/*
 * The views over a layer's frame, into the composed picture, in [x0, x1) x [y0, y1) of the screen. The frame is opaque, as a
 * SurfaceView's surface is unless the app asks otherwise; a frame of another size than the view is scaled to it (the
 * nearest pixel). The views' pixels are premultiplied: what they leave of what is under them is 255 - alpha.
 */
static void compose(layer *l, i32 x0, i32 y0, i32 x1, i32 y1)
{
    size_t stride = (size_t)C.width * 4, frow = (size_t)l->fw * 4;
    bool same = l->fw == l->w, bgra = l->bgra;
    i32 r, col, last_hole = -1;
    x0 = max_i(max_i(x0, l->x), 0);
    y0 = max_i(max_i(y0, l->y), 0);
    x1 = min_i(min_i(x1, l->x + l->w), C.width);
    y1 = min_i(min_i(y1, l->y + l->h), C.height);
    if (!l->frame || l->fw <= 0 || l->fh <= 0 || x0 >= x1 || y0 >= y1) return;
    const u16 *columns = scale_columns(l);
    for (r = y0; r < y1; r++) {
        i32 lr = r - l->y, fr = l->fh - 1 - (l->fh == l->h ? lr : (i32)((i64)lr * l->fh / l->h));
        const u8 *g = l->frame + (size_t)fr * frow;
        u8 *o = C.out + (size_t)r * stride;
        const u8 *v = C.views ? C.views + (size_t)r * stride : NULL;
        u8 kind = !v ? (u8)ROW_HOLE : l->rows_valid ? l->rows[lr] : (u8)ROW_MIXED;
        i32 previous_hole = last_hole;
        last_hole = kind == ROW_HOLE ? fr : -1;
        if (kind == ROW_COVERED) continue;      /* the composed picture has the views' row there already */
        if (kind == ROW_HOLE && (same || columns)) {
            u8 *dst = o + (size_t)x0 * 4;
            /* Only repeat a row drawn in this pass without any overlay. */
            if (columns && fr == previous_hole) memcpy(dst, dst - stride, (size_t)(x1 - x0) * 4);
            else if (same && bgra) memcpy(dst, g + (size_t)(x0 - l->x) * 4, (size_t)(x1 - x0) * 4);
            else opaque_row(dst, g, x0 - l->x, x1 - x0, bgra, columns);
            continue;
        }
        for (col = x0; col < x1; col++) {
            const u8 *gp = g + (size_t)source_x(l, columns, col - l->x) * 4, *vp = v ? v + (size_t)col * 4 : NULL;
            u8 *op = o + (size_t)col * 4;
            u32 a = kind == ROW_HOLE ? 0 : vp[3], left = 255 - a;
            u32 b = bgra ? gp[0] : gp[2], gg = gp[1], rr = bgra ? gp[2] : gp[0];
            if (a == 255) {
                memcpy(op, vp, 4);
                continue;
            }
            if (a == 0) {
                op[0] = (u8)b;
                op[1] = (u8)gg;
                op[2] = (u8)rr;
                op[3] = 255;
                continue;
            }
            op[0] = (u8)min_i(255, (i32)(vp[0] + (b * left + 127) / 255));
            op[1] = (u8)min_i(255, (i32)(vp[1] + (gg * left + 127) / 255));
            op[2] = (u8)min_i(255, (i32)(vp[2] + (rr * left + 127) / 255));
            op[3] = 255;
        }
    }
}

/*
 * A layer over the views (MEGLER_GL_ABOVE): its frame onto the composed picture in [x0, x1) x [y0, y1) of the screen --
 * opaque, or with MEGLER_GL_TRANSLUCENT its colours, premultiplied as Android's compositor takes a surface's, over what is
 * there -- scaled to the view as compose's are.
 */
static void compose_above(layer *l, i32 x0, i32 y0, i32 x1, i32 y1)
{
    size_t stride = (size_t)C.width * 4, frow = (size_t)l->fw * 4;
    bool same = l->fw == l->w, bgra = l->bgra, translucent = (l->flags & MEGLER_GL_TRANSLUCENT) != 0;
    i32 r, col;
    x0 = max_i(max_i(x0, l->x), 0);
    y0 = max_i(max_i(y0, l->y), 0);
    x1 = min_i(min_i(x1, l->x + l->w), C.width);
    y1 = min_i(min_i(y1, l->y + l->h), C.height);
    if (!l->frame || l->fw <= 0 || l->fh <= 0 || x0 >= x1 || y0 >= y1) return;
    const u16 *columns = scale_columns(l);
    for (r = y0; r < y1; r++) {
        i32 lr = r - l->y, fr = l->fh - 1 - (l->fh == l->h ? lr : (i32)((i64)lr * l->fh / l->h));
        const u8 *g = l->frame + (size_t)fr * frow;
        u8 *o = C.out + (size_t)r * stride;
        if (!translucent && (same || columns)) {
            opaque_row(o + (size_t)x0 * 4, g, x0 - l->x, x1 - x0, bgra, columns);
            continue;
        }
        for (col = x0; col < x1; col++) {
            const u8 *gp = g + (size_t)source_x(l, columns, col - l->x) * 4;
            u8 *op = o + (size_t)col * 4;
            u32 b = bgra ? gp[0] : gp[2], gg = gp[1], rr = bgra ? gp[2] : gp[0], a = translucent ? gp[3] : 255, left = 255 - a;
            if (a == 255) {
                op[0] = (u8)b;
                op[1] = (u8)gg;
                op[2] = (u8)rr;
                op[3] = 255;
                continue;
            }
            if (!a && !b && !gg && !rr) continue;   /* clear there: what is under it is seen */
            op[0] = (u8)min_i(255, (i32)(b + (op[0] * left + 127) / 255));
            op[1] = (u8)min_i(255, (i32)(gg + (op[1] * left + 127) / 255));
            op[2] = (u8)min_i(255, (i32)(rr + (op[2] * left + 127) / 255));
            op[3] = (u8)min_i(255, (i32)(a + (op[3] * left + 127) / 255));
        }
    }
}

/*
 * With the lock held: [x0, x1) x [y0, y1) of the window composed whole from the views' picture -- the views there, the
 * frames of the layers under them (those without MEGLER_GL_OVERLAY, then those with it) with the views over them, then
 * the frames of the layers over them in the order of their layers. Where a layer over the views is, a part is composed so
 * (its frame cannot be taken back out of the picture to put another under it).
 */
static void compose_part(i32 x0, i32 y0, i32 x1, i32 y1)
{
    int pass, i;
    copy_views(x0, y0, x1, y1);
    for (pass = 0; pass < 3; pass++)
        for (i = 0; i < MAX_LAYERS; i++) {
            layer *l = &C.layers[i];
            int which = (l->flags & MEGLER_GL_ABOVE) ? 2 : (l->flags & MEGLER_GL_OVERLAY) ? 1 : 0;
            if (which != pass || !layer_shown(l)) continue;
            if (pass == 2) {
                compose_above(l, x0, y0, x1, y1);
                continue;
            }
            if (!l->rows_valid) {
                classify(l, 0, C.height);
                l->rows_valid = true;
            }
            compose(l, x0, y0, x1, y1);
        }
}

/* With the lock held: a layer's rectangle changes to the one its view said, and its rows are to be looked at again. */
static void take_place(layer *l, i32 *x0, i32 *y0, i32 *x1, i32 *y1)
{
    bool moved = !l->placed || l->x != l->px || l->y != l->py || l->w != l->pw || l->h != l->ph || l->flags != l->pflags;
    l->pending = false;
    if (!moved) return;
    if (l->placed && C.shell < 0) {
        copy_views(l->x, l->y, l->x + l->w, l->y + l->h);
        *x0 = min_i(*x0, l->x);
        *y0 = min_i(*y0, l->y);
        *x1 = max_i(*x1, l->x + l->w);
        *y1 = max_i(*y1, l->y + l->h);
    }
    l->x = l->px;
    l->y = l->py;
    l->w = l->pw;
    l->h = l->ph;
    l->flags = l->pflags;
    l->placed = true;
    l->placed_at = mg_time_monotonic_ns();
    if (l->places_said < 6) {
        l->places_said++;
        mg_info("java: OpenGL layer %d (%s) is at %d,%d %dx%d in the window%s: its frames go there%s", layer_index(l), mg_dvm_class_name(l->view), (int)l->x,
                (int)l->y, (int)l->w, (int)l->h,
                (l->flags & MEGLER_GL_ABOVE) ? ((l->flags & MEGLER_GL_TRANSLUCENT) ? ", over the views, translucent" : ", over the views")
                : (l->flags & MEGLER_GL_OVERLAY) ? ", under the views over the other surfaces (a media overlay)" : "",
                l->places_said == 6 ? " (its next places are not said)" : "");
    }
    /* (Made where the shell composes too: should it stop, the window is composed here with them.) */
    if (l->rows_size < (size_t)l->h) {
        free(l->rows);
        l->rows_size = (size_t)l->h;
        l->rows = (u8 *)mg_alloc(l->rows_size);
    }
    l->rows_valid = false;
    if (C.shell > 0) {
        tell_place(l, l->active);
        return;
    }
    *x0 = min_i(*x0, l->x);
    *y0 = min_i(*y0, l->y);
    *x1 = max_i(*x1, l->x + l->w);
    *y1 = max_i(*y1, l->y + l->h);
}

/* A grid point of a rectangle: column i, row j of four, rows from the top. */
static i32 grid_x(i32 x, i32 w, int i) { return x + (2 * i + 1) * w / 8; }
static i32 grid_y(i32 y, i32 h, int j) { return y + (2 * j + 1) * h / 8; }

/*
 * trace-surfaces, with the lock held: the views' picture (B, G, R, A premultiplied, rows from the top) at each placed layer's
 * grid -- its alpha, kept with the layer for its frames' lines, and said in `out` now. (The next look three seconds after one
 * that found a layer placed.)
 */
static void look_at_views(const void *pixels, int width, int height, int stride, char *out, size_t size)
{
    size_t n = 0;
    int k, i, j;
    u64 now = mg_time_monotonic_ns();
    for (k = 0; k < MAX_LAYERS; k++) {
        layer *l = &C.layers[k];
        if (!l->view || !l->placed || l->w <= 0 || l->h <= 0) continue;
        C.views_looked = now;
        for (j = 0; j < 4; j++)
            for (i = 0; i < 4; i++) {
                i32 x = grid_x(l->x, l->w, i), y = grid_y(l->y, l->h, j);
                l->views_alpha[j * 4 + i] = x >= 0 && y >= 0 && x < width && y < height ? ((const u8 *)pixels)[(size_t)y * (size_t)stride + (size_t)x * 4 + 3] : 255;
            }
        l->views_at = now;
        if (n < size)
            n += (size_t)snprintf(out + n, size - n, "%sjava: trace-surfaces: the views' picture over layer %d at %d,%d %dx%d, alpha (0 the hole): ", n ? "\n" : "", k, (int)l->x, (int)l->y, (int)l->w, (int)l->h);
        for (i = 0; i < 16 && n < size; i++) n += (size_t)snprintf(out + n, size - n, "%s%02x", i == 0 ? "" : i % 4 ? " " : " / ", l->views_alpha[i]);
    }
}

static void layer_attach(layer *l)
{
    mg_lock_acquire(&g_window_lock);
    use_window();
    l->surfaces++;
    if (!l->active && l->placed) tell_place(l, true);
    l->active = true;
    mg_lock_release(&g_window_lock);
}

/* With the lock held: a layer shows nothing any more; what was under the views there is gone from the window. */
static void layer_off(layer *l)
{
    if (!l->active) return;
    l->active = false;
    l->fw = l->fh = 0;
    if (C.shell > 0) {
        tell_place(l, false);
        return;
    }
    if (C.have_views && l->placed) {
        /* (The other layers there, under the views and over them, as they are.) */
        compose_part(l->x, l->y, l->x + l->w, l->y + l->h);
        show_part(l->x, l->y, l->x + l->w, l->y + l->h);
    }
}

/* A surface on the layer's view is gone. The layer is forgotten with its last surface, unless its view still means to show one. */
static void layer_detach(layer *l)
{
    mg_lock_acquire(&g_window_lock);
    if (l->surfaces > 0) l->surfaces--;
    if (!l->surfaces) {
        layer_off(l);
        free(l->frame);
        free(l->rows);
        memset(l, 0, sizeof(*l));
    }
    mg_lock_release(&g_window_lock);
}

/* A layer made for a surface that could not be made: forgotten again, unless a surface of its view's holds it. */
static void layer_unused(layer *l)
{
    mg_lock_acquire(&g_window_lock);
    if (!l->surfaces) {
        free(l->frame);
        free(l->rows);
        memset(l, 0, sizeof(*l));
    }
    mg_lock_release(&g_window_lock);
}

void mg_java_gl_start(int width, int height, mg_java_show_fn show)
{
    int i;
    mg_lock_acquire(&g_window_lock);
    /* (Once in an app's run; a test starts it again on a window of another size.) */
    for (i = 0; i < MAX_LAYERS; i++) {
        free(C.layers[i].frame);
        free(C.layers[i].rows);
        memset(&C.layers[i], 0, sizeof(layer));
    }
    free(C.views);
    free(C.out);
    C.views = C.out = NULL;
    C.used = C.have_views = C.shown_whole = C.views_empty = false;
    C.shell = 0;
#ifdef MG_WP81
    memset(&C.upload, 0, sizeof(C.upload));
#endif
    memset(&C.stats, 0, sizeof(C.stats));
    C.window = C.stats;
    C.first_swap = C.window_started = C.window_longest = 0;
    C.width = width;
    C.height = height;
    C.show = show;
    if (!C.roots) {
        for (i = 0; i < MAX_LAYERS; i++) mg_dvm_add_root(&C.layers[i].view);
        C.roots = true;
    }
    mg_lock_release(&g_window_lock);
}

void mg_java_gl_reset(void)
{
    mg_lock_acquire(&E.lock);
    mg_atomic_xchg(&E.state, 0);
    mg_lock_release(&E.lock);
    mg_atomic_xchg(&BF.state, 0);
    memset(g_fn, 0, sizeof(g_fn));
    mg_java_gles_forget();
}

bool mg_java_gl_composing(void)
{
    bool here;
    mg_lock_acquire(&g_window_lock);
    here = C.used && C.shell < 0;
    mg_lock_release(&g_window_lock);
    return here;
}

bool mg_java_gl_views_shown(void)
{
    i32 x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int i;
    mg_lock_acquire(&g_window_lock);
    if (C.used && C.shell > 0) {
        /* Where the views said their surfaces are, as this picture of them has them: the shell is told before it shows it. */
        for (i = 0; i < MAX_LAYERS; i++)
            if (C.layers[i].view && C.layers[i].pending) take_place(&C.layers[i], &x0, &y0, &x1, &y1);
        C.have_views = true;
    }
    /* Decide under the same lock that selects the compositor. A new
       Android drawing also starts a fresh upload timing window. */
#ifdef MG_WP81
    C.upload.frames = 0;
    C.upload.total_ns = C.upload.slow_ns = 0;
#endif
    bool use_shell = !C.used || C.shell >= 0;
    mg_lock_release(&g_window_lock);
    return use_shell;
}

/*
 * With the lock held: the window is another size (megler_set_surface: the views' picture now comes at it). The views' picture and
 * the composed one are made again at that size where the window is composed here, every layer's rows are looked at again, and
 * the next picture is shown whole. The layers' places are their views' to say again, which they do as they are laid out.
 */
static void window_resized(i32 width, i32 height)
{
    int i;
    mg_info("java: the window of views and OpenGL frames is %dx%d from now on (it was %dx%d)", (int)width, (int)height, (int)C.width, (int)C.height);
    C.width = width;
    C.height = height;
    for (i = 0; i < MAX_LAYERS; i++) C.layers[i].rows_valid = false;
    C.have_views = C.shown_whole = false;
    if (C.out) {
        free(C.views);
        free(C.out);
        C.views = C.out = NULL;
        compose_here();
    }
}

/* Check all channels so even transparent RGB values round-trip exactly. */
static bool blank_pixels(const u8 *p, size_t bytes)
{
#if defined(__ARM_NEON) || defined(_M_ARM)
    while (bytes >= 32) {
        uint8x16_t bits = vorrq_u8(vld1q_u8(p), vld1q_u8(p + 16));
        if (vget_lane_u64(vreinterpret_u64_u8(vorr_u8(vget_low_u8(bits), vget_high_u8(bits))), 0)) return false;
        p += 32;
        bytes -= 32;
    }
#endif
    while (bytes--) if (*p++) return false;
    return true;
}

static void store_views(const void *pixels, int stride, i32 x0, i32 y0, i32 x1, i32 y1)
{
    if (x0 >= x1) return;
    const size_t bytes = (size_t)(x1 - x0) * 4;
    for (i32 r = y0; r < y1; ++r) {
        const u8 *from = (const u8 *)pixels + (size_t)r * stride + (size_t)x0 * 4;
        size_t offset = ((size_t)r * C.width + x0) * 4;
        /* mg_alloc zeroes earlier rows and untouched parts of a partial update. */
        if (!C.views && !blank_pixels(from, bytes))
            C.views = (u8 *)mg_alloc((size_t)C.width * C.height * 4);
        if (C.views) memcpy(C.views + offset, from, bytes);
        memcpy(C.out + offset, from, bytes);
    }
}

bool mg_java_gl_views(const void *pixels, int width, int height, int stride, const i32 part[4])
{
    i32 x0 = 0, y0 = 0, x1 = width, y1 = height, sx0, sy0, sx1, sy1;
    int i;
    char probe[600];
    probe[0] = 0;
    mg_lock_acquire(&g_window_lock);
    if (!C.used || !pixels || width <= 0 || height <= 0) {
        mg_lock_release(&g_window_lock);
        return false;
    }
    if (width != C.width || height != C.height) window_resized(width, height);
    /* The views come here while the shell composes the window only when it could not show them: it is composed here from now on. */
    if (C.shell > 0) stop_shell(false);
    if (C.have_views && !C.views_empty && part && part[2] > part[0] && part[3] > part[1]) {
        x0 = max_i(part[0], 0);
        y0 = max_i(part[1], 0);
        x1 = min_i(part[2], width);
        y1 = min_i(part[3], height);
    }
    store_views(pixels, stride, x0, y0, x1, y1);
    C.have_views = true;
    C.views_empty = false;
    sx0 = x0;
    sy0 = y0;
    sx1 = x1;
    sy1 = y1;
    /* Where the views said their surfaces are, as this picture of them has them. */
    for (i = 0; i < MAX_LAYERS; i++)
        if (C.layers[i].view && C.layers[i].pending) take_place(&C.layers[i], &sx0, &sy0, &sx1, &sy1);
    for (i = 0; i < MAX_LAYERS; i++) {
        layer *l = &C.layers[i];
        if (!layer_shown(l) || (l->flags & MEGLER_GL_ABOVE)) continue;
        if (!l->rows_valid) {
            classify(l, 0, C.height);
            l->rows_valid = true;
        } else {
            classify(l, y0, y1);
        }
    }
    /* The frames under the new views; where a layer over the views is, the part whole, the views and the frames in their order. */
    if (above_in(sx0, sy0, sx1, sy1)) {
        compose_part(sx0, sy0, sx1, sy1);
    } else {
        for (i = 0; i < MAX_LAYERS; i++)
            if (layer_shown(&C.layers[i]) && !(C.layers[i].flags & (MEGLER_GL_ABOVE | MEGLER_GL_OVERLAY))) compose(&C.layers[i], sx0, sy0, sx1, sy1);
        for (i = 0; i < MAX_LAYERS; i++)
            if (layer_shown(&C.layers[i]) && (C.layers[i].flags & (MEGLER_GL_ABOVE | MEGLER_GL_OVERLAY)) == MEGLER_GL_OVERLAY)
                compose(&C.layers[i], sx0, sy0, sx1, sy1);
    }
    if (trace_surfaces() && mg_time_monotonic_ns() - C.views_looked >= TRACE_EVERY) look_at_views(pixels, width, height, stride, probe, sizeof(probe));
    show_part(sx0, sy0, sx1, sy1);
    mg_lock_release(&g_window_lock);
    if (probe[0]) mg_info("%s", probe);
    return true;
}

bool mg_java_gl_views_probe_due(void)
{
    bool due = false;
    int i;
    if (!trace_surfaces()) return false;
    mg_lock_acquire(&g_window_lock);
    if (mg_time_monotonic_ns() - C.views_looked >= TRACE_EVERY)
        for (i = 0; i < MAX_LAYERS && !due; i++) due = C.layers[i].view && C.layers[i].placed && C.layers[i].w > 0;
    mg_lock_release(&g_window_lock);
    return due;
}

void mg_java_gl_views_probe(const void *pixels, int width, int height, int stride)
{
    char probe[600];
    probe[0] = 0;
    mg_lock_acquire(&g_window_lock);
    look_at_views(pixels, width, height, stride, probe, sizeof(probe));
    mg_lock_release(&g_window_lock);
    if (probe[0]) mg_info("%s", probe);
}

void mg_java_gl_get_stats(mg_java_gl_stats *out)
{
    mg_lock_acquire(&g_window_lock);
    *out = C.stats;
    mg_lock_release(&g_window_lock);
}

/* ------------------------------------------------------------------ swap */

/*
 * With the lock held: what the frames since `a` (NULL: since the first) have cost, every five seconds while they are shown
 * and once more when a GL thread ends. The longest is for the same interval as the averages.
 */
static void stats_line(const mg_java_gl_stats *a, u64 since, u64 now)
{
    const mg_java_gl_stats *b = &C.stats;
    u32 swaps = b->swaps - (a ? a->swaps : 0), shown = b->shown - (a ? a->shown : 0);
    double seconds = (double)(now - since) / 1e9, n = swaps ? (double)swaps : 1.0;
    u64 read = b->read_ns - (a ? a->read_ns : 0), composing = b->compose_ns - (a ? a->compose_ns : 0), shell = b->show_ns - (a ? a->show_ns : 0);
    char places[400];
    size_t at = 0;
    int i;
    if (!swaps) return;
    /* And where each layer's frames go: a view that has not drawn its hole since its surface was made has no place, and its frames are seen nowhere. */
    places[0] = 0;
    for (i = 0; i < MAX_LAYERS && at < sizeof(places); i++) {
        const layer *l = &C.layers[i];
        if (!l->view) continue;
        if (l->placed)
            at += (size_t)snprintf(places + at, sizeof(places) - at, "%slayer %d at %d,%d %dx%d%s", at ? ", " : "; ", i, (int)l->x, (int)l->y, (int)l->w, (int)l->h,
                                   (l->flags & MEGLER_GL_ABOVE) ? " over the views" : "");
        else
            at += (size_t)snprintf(places + at, sizeof(places) - at, "%slayer %d nowhere (its view has not been drawn)", at ? ", " : "; ", i);
    }
    mg_info("java: OpenGL frames %s%.1f s: %u swaps of window surfaces, %u shown (%.1f a second); a swap's own work %.2f ms on average "
            "(reading back, or finishing where the shell composes, %.2f, composing %.2f, the shell %.2f), the longest %.2f; the window %dx%d, composed %s%s",
            a ? "" : "in all, ", seconds, (unsigned)swaps, (unsigned)shown, seconds > 0 ? shown / seconds : 0.0, (double)(read + composing + shell) / n / 1e6,
            (double)read / n / 1e6, (double)composing / n / 1e6, (double)shell / n / 1e6, (double)(a ? C.window_longest : b->longest_ns) / 1e6, (int)C.width, (int)C.height,
            C.shell > 0 ? "by the shell" : "here", places);
}

/* Under g_window_lock. Count only swap work, excluding the pacing wait. */
static void record_swap(u64 start, u64 read, u64 composed, u64 end, bool shown)
{
    const u64 work = end - start;
    C.stats.swaps++;
    C.stats.read_ns += read - start;
    C.stats.compose_ns += composed - read;
    C.stats.show_ns += end - composed;
    if (shown) C.stats.shown++;
    if (work > C.stats.longest_ns) C.stats.longest_ns = work;
    if (work > C.window_longest) C.window_longest = work;
    if (!C.window_started) {
        C.first_swap = C.window_started = start;
    } else if (end - C.window_started >= 5000000000ull) {
        stats_line(&C.window, C.window_started, end);
        C.window = C.stats;
        C.window_started = end;
        C.window_longest = 0;
    }
}

/* A pixel of a frame read back (rows bottom first) as 0xRRGGBBAA. */
static u32 frame_pixel(const u8 *px, int width, int x, int y, bool bgra)
{
    const u8 *p = px + ((size_t)y * (size_t)width + (size_t)x) * 4;
    return bgra ? ((u32)p[2] << 24) | ((u32)p[1] << 16) | ((u32)p[0] << 8) | p[3] : ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

#if MG_MOBILE_GRAPHICS
typedef enum { READ_CURRENT, READ_SWAP, READ_LAST } read_request;
typedef enum { READ_FAILED, READ_READY, READ_QUEUED } read_result;
static read_result read_back(gl_surf *s, gl_ctx *x, read_request request);
#else
static bool read_back(gl_surf *s, gl_ctx *x, bool allow_async, bool force_rgba);
#endif

/*
 * trace-surfaces: a window surface's frame, read back just before it is handed over (the app's context current, the surface's
 * keyed mutex held), said with where its view is and what the views' picture had over it when last looked at.
 */
static void trace_frame(gl_surf *s, gl_ctx *x, layer *l)
{
    char grid[200], where[300];
    size_t n = 0;
    u64 now = mg_time_monotonic_ns();
    int i, j;
    bool bgra;
    u32 centre;
#if MG_MOBILE_GRAPHICS
    if (read_back(s, x, READ_CURRENT) != READ_READY) return;
#else
    if (!read_back(s, x, false, false)) return;
#endif
    bgra = x->bgra == 1;
    for (j = 0; j < 4; j++)
        for (i = 0; i < 4; i++)
            n += (size_t)snprintf(grid + n, sizeof(grid) - n, "%s%08x", i == 0 && j == 0 ? "" : i ? " " : " / ",
                                  (unsigned)frame_pixel(s->pixels, s->width, grid_x(0, s->width, i), s->height - 1 - grid_y(0, s->height, j), bgra));
    centre = frame_pixel(s->pixels, s->width, s->width / 2, s->height - 1 - s->height / 2, bgra);
    mg_lock_acquire(&g_window_lock);
    if (!l->placed) {
        snprintf(where, sizeof(where), "its view has not said where it is (not drawn since the surface was made): the frame goes nowhere");
    } else {
        n = (size_t)snprintf(where, sizeof(where), "at %d,%d %dx%d%s, said %.1f s ago, composed %s%s", (int)l->x, (int)l->y, (int)l->w, (int)l->h,
                             (l->flags & MEGLER_GL_ABOVE) ? ((l->flags & MEGLER_GL_TRANSLUCENT) ? " over the views, translucent" : " over the views") : "",
                             (double)(now - l->placed_at) / 1e9, C.shell > 0 ? "by the shell" : "here", l->active ? "" : ", NOT shown (its surface has gone)");
        if (!l->views_at) {
            snprintf(where + n, sizeof(where) - n, "; the views over it not looked at yet");
        } else {
            n += (size_t)snprintf(where + n, sizeof(where) - n, "; the views' alpha over it %.1f s ago: ", (double)(now - l->views_at) / 1e9);
            for (i = 0; i < 16 && n < sizeof(where); i++) n += (size_t)snprintf(where + n, sizeof(where) - n, "%s%02x", i == 0 ? "" : i % 4 ? " " : " / ", l->views_alpha[i]);
        }
    }
    mg_lock_release(&g_window_lock);
    mg_info("java: trace-surfaces: layer %d (%s) frame %dx%d, swap %u: centre %08x; grid (rows from the top) %s; %s", layer_index(l),
            l->view ? mg_dvm_class_name(l->view) : "-", s->width, s->height, (unsigned)s->swaps, (unsigned)centre, grid, where);
}

#if MG_MOBILE_GRAPHICS
/*
 * Read back without waiting for the GPU (OpenGL ES 3's pixel pack buffers, where EGL shares no textures, as Mesa's): this
 * frame is read into one of the surface's two buffers, which the GPU fills when it has drawn it, and s->pixels is given
 * the frame before, out of the other, which is long done. So a swap no longer stalls on glReadPixels (9.7 ms of a frame
 * of iFighter2 on an HP Elite x3), and what is shown is a frame behind. A surface's first frame, or one after its size
 * changed, is taken out of the buffer it was just read into. False, with nothing done: no such buffers here (OpenGL ES
 * 2, or a function missing), and glReadPixels reads into s->pixels as before. Called with the pack buffer unbound.
 */
static bool read_back_async(gl_surf *s, gl_ctx *x, fn_read_pixels read, fn_bind bind_buffer, size_t need)
{
    fn_gen_buffers gen = FN(fn_gen_buffers, F_GEN_BUFFERS, "glGenBuffers");
    fn_gen_buffers del = FN(fn_gen_buffers, F_DELETE_BUFFERS, "glDeleteBuffers");
    fn_buffer_data data = FN(fn_buffer_data, F_BUFFER_DATA, "glBufferData");
    fn_map_range map = FN(fn_map_range, F_MAP_RANGE, "glMapBufferRange");
    fn_unmap_buffer unmap = FN(fn_unmap_buffer, F_UNMAP_BUFFER, "glUnmapBuffer");
    int now, from;
    const void *p;
    if (x->version < 3 || E.share || !bind_buffer || !gen || !del || !data || !map || !unmap) return false;
    if (s->pbo_ctx != (void *)x || s->pbo_size != need || !s->pbo[0]) {
        /* (Buffers of another context, which the surface was drawn with before, are that context's: left to it.) */
        if (s->pbo[0] && s->pbo_ctx == (void *)x) del(2, s->pbo);
        s->pbo[0] = s->pbo[1] = 0;
        gen(2, s->pbo);
        if (!s->pbo[0] || !s->pbo[1]) return false;
        for (now = 0; now < 2; now++) {
            bind_buffer(GL_PIXEL_PACK_BUFFER, s->pbo[now]);
            data(GL_PIXEL_PACK_BUFFER, (intptr_t)need, NULL, GL_STREAM_READ);
        }
        s->pbo_full[0] = s->pbo_full[1] = false;
        s->pbo_next = 0;
        s->pbo_size = need;
        s->pbo_ctx = (void *)x;
#else
/*
 * Read back without waiting for the GPU (OpenGL ES 3's pixel pack buffers, where EGL shares no textures, as Mesa's): this
 * frame is read into one of the surface's two buffers, which the GPU fills when it has drawn it, and s->pixels is given
 * the frame before, out of the other, which is long done. So a swap no longer stalls on glReadPixels (9.7 ms of a frame
 * of iFighter2 on an HP Elite x3), and what is shown is a frame behind. A surface's first frame, or one after its size
 * changed, is taken out of the buffer it was just read into. If the PBO read cannot be used, the caller reads the current
 * frame directly into s->pixels. Called with the pack buffer unbound and returns with it unbound.
 */
static bool read_back_async(gl_surf *s, gl_ctx *x, fn_read_pixels read, fn_bind bind_buffer, size_t need)
{
    fn_gen_buffers gen = FN(fn_gen_buffers, F_GEN_BUFFERS, "glGenBuffers");
    fn_gen_buffers del = FN(fn_gen_buffers, F_DELETE_BUFFERS, "glDeleteBuffers");
    fn_buffer_data data = FN(fn_buffer_data, F_BUFFER_DATA, "glBufferData");
    fn_buffer_i64v buffer_size = FN(fn_buffer_i64v, F_BUFFER_I64V, "glGetBufferParameteri64v");
    fn_map_range map = FN(fn_map_range, F_MAP_RANGE, "glMapBufferRange");
    fn_unmap_buffer unmap = FN(fn_unmap_buffer, F_UNMAP_BUFFER, "glUnmapBuffer");
    int now, from;
    const void *p;
    if (x->version < 3 || E.share || s->pbo_disabled || need > (size_t)INTPTR_MAX ||
        !bind_buffer || !gen || !del || !data || !buffer_size || !map || !unmap) return false;
    if (s->pbo_ctx != (void *)x || s->pbo_size != need || s->pbo_bgra != x->bgra || !s->pbo[0]) {
        /* (Buffers of another context, which the surface was drawn with before, are that context's: left to it.) */
        if (s->pbo[0] && s->pbo_ctx == (void *)x) del(2, s->pbo);
        s->pbo[0] = s->pbo[1] = 0;
        gen(2, s->pbo);
        if (!s->pbo[0] || !s->pbo[1]) goto failed;
        for (now = 0; now < 2; now++) {
            i64 allocated = 0;
            bind_buffer(GL_PIXEL_PACK_BUFFER, s->pbo[now]);
            data(GL_PIXEL_PACK_BUFFER, (intptr_t)need, NULL, GL_STREAM_READ);
            buffer_size(GL_PIXEL_PACK_BUFFER, GL_BUFFER_SIZE, &allocated);
            if (allocated != (i64)need) goto failed;
        }
        s->pbo_full[0] = s->pbo_full[1] = false;
        s->pbo_next = 0;
        s->pbo_size = need;
        s->pbo_ctx = (void *)x;
        s->pbo_bgra = x->bgra;
#endif
    }
    now = s->pbo_next;
    s->pbo_next ^= 1;
    bind_buffer(GL_PIXEL_PACK_BUFFER, s->pbo[now]);
    read(0, 0, s->width, s->height, x->bgra ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    s->pbo_full[now] = true;
    from = s->pbo_full[now ^ 1] ? now ^ 1 : now;
    bind_buffer(GL_PIXEL_PACK_BUFFER, s->pbo[from]);
    p = map(GL_PIXEL_PACK_BUFFER, 0, (intptr_t)need, GL_MAP_READ_BIT);
#if MG_MOBILE_GRAPHICS
    if (p) {
        memcpy(s->pixels, p, need);
        unmap(GL_PIXEL_PACK_BUFFER);
    }
    bind_buffer(GL_PIXEL_PACK_BUFFER, 0);
    return p != NULL;
#else
    if (!p) goto failed;
    memcpy(s->pixels, p, need);
    if (!unmap(GL_PIXEL_PACK_BUFFER)) goto failed;
    bind_buffer(GL_PIXEL_PACK_BUFFER, 0);
    return true;

failed:
    bind_buffer(GL_PIXEL_PACK_BUFFER, 0);
    del(2, s->pbo);
    s->pbo[0] = s->pbo[1] = 0;
    s->pbo_full[0] = s->pbo_full[1] = false;
    s->pbo_ctx = NULL;
    s->pbo_disabled = true;
    mg_note_once("java: asynchronous frame readback failed; using synchronous reads for this surface");
    return false;
#endif
}

#if MG_MOBILE_GRAPHICS
#ifdef MG_WP81
/* Only the managed GL thread owns the context through resize and can drain
 * the last picture when a continuous renderer changes to requestRender. */
static void release_pack_buffers(gl_surf *s)
{
    fn_gen_buffers del = FN(fn_gen_buffers, F_DELETE_BUFFERS, "glDeleteBuffers");
    fn_gen_buffers drop = s->fences[0] ? FN(fn_gen_buffers, F_DEL_FENCES, "glDeleteFencesNV") : NULL;
    if (drop && s->fences[0]) drop(s->slots, s->fences);
    if (del && s->slots) del(s->slots, s->pbo);
    memset(s->pbo, 0, sizeof(s->pbo));
    memset(s->fences, 0, sizeof(s->fences));
    s->pending = s->pbo_next = s->slots = 0;
}

/* Queue the current frame before mapping the previous one. Never wait on
 * the buffer we just submitted. READ_LAST consumes without submitting. */
static read_result es2_readback(gl_surf *s, gl_ctx *x, read_request request, fn_read_pixels read, fn_bind bind, size_t size)
{
    typedef void (*fn_flush)(void);
    fn_gen_buffers gen = FN(fn_gen_buffers, F_GEN_BUFFERS, "glGenBuffers");
    fn_gen_buffers del = FN(fn_gen_buffers, F_DELETE_BUFFERS, "glDeleteBuffers");
    fn_buffer_data data = FN(fn_buffer_data, F_BUFFER_DATA, "glBufferData");
    fn_getiv get = FN(fn_getiv, F_BUFFER_IV, "glGetBufferParameteriv");
    fn_map_range map = FN(fn_map_range, F_MAP_EXT, "glMapBufferRangeEXT");
    fn_unmap_buffer unmap = FN(fn_unmap_buffer, F_UNMAP_OES, "glUnmapBufferOES");
    fn_flush flush = FN(fn_flush, F_FLUSH, "glFlush");
    typedef void (*fn_set_fence)(u32, u32);
    typedef u8 (*fn_test_fence)(u32);
    fn_set_fence set = x->nv_fence ? FN(fn_set_fence, F_SET_FENCE, "glSetFenceNV") : NULL;
    fn_test_fence test = x->nv_fence ? FN(fn_test_fence, F_TEST_FENCE, "glTestFenceNV") : NULL;
    const void *pixels;
    int next = s->pbo_next, from;
    u64 start = mg_time_monotonic_ns();
    if (!s->pbo[0]) {
        u64 limit = mg_mem_limit();
        int i;
        if (!gen || !del || !data || !get || !map || !unmap || !flush ||
            size > (10u << 20) || (limit && mg_mem_usage() + 2 * size + (64ull << 20) > limit)) goto failed;
        s->slots = size <= (4u << 20) && (!limit || mg_mem_usage() + 3 * size + (80ull << 20) < limit) ? 3 : 2;
        gen(s->slots, s->pbo);
        for (i = 0; i < s->slots; ++i) {
            if (!s->pbo[i]) goto failed;
            i32 bytes = 0;
            bind(GL_PIXEL_PACK_BUFFER, s->pbo[i]);
            /* STREAM_DRAW is a valid ES2 hint even on drivers which do
               not accept the ES3 STREAM_READ enum. */
            data(GL_PIXEL_PACK_BUFFER, (intptr_t)size, NULL, GL_STREAM_DRAW);
            get(GL_PIXEL_PACK_BUFFER, GL_BUFFER_SIZE, &bytes);
            if (bytes != (i32)size) goto failed;
        }
        if (s->slots == 3 && x->nv_fence && set && test) {
            fn_gen_buffers create = FN(fn_gen_buffers, F_GEN_FENCES, "glGenFencesNV");
            if (create && FN(fn_gen_buffers, F_DEL_FENCES, "glDeleteFencesNV"))
                create(s->slots, s->fences);
        }
        mg_info("java: asynchronous ES2 readback, %d %dx%d pack buffers, %s", s->slots, s->width, s->height,
                s->fences[0] ? "NV fences" : "fixed delay");
    }
    if (request == READ_SWAP) {
        bind(GL_PIXEL_PACK_BUFFER, s->pbo[next]);
        read(0, 0, s->width, s->height, x->bgra ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        if (s->fences[0]) set(s->fences[next], 0x84F2 /* GL_ALL_COMPLETED_NV */);
        flush();
        s->submit_ns += mg_time_monotonic_ns() - start;
        ++s->reads;
        s->pbo_next = (next + 1) % s->slots;
        ++s->pending;
        from = (next + s->slots - 1) % s->slots;
        /* Prefer one frame of latency. If the last transfer is still busy,
           use the spare slot to defer mapping. At capacity consume the
           oldest unless a newer completed picture can replace it. */
        if (s->pending == 1 || (s->slots == 3 && (!s->fences[0] || !test(s->fences[from])))) {
            if (s->pending < s->slots) {
                if (s->pending > 1) ++s->deferred;
                bind(GL_PIXEL_PACK_BUFFER, 0);
                return READ_QUEUED;
            }
            from = s->pbo_next;
            s->pending = 2;
        } else s->pending = 1;
    } else {
        /* On idle drain only the newest frame, even after two deferred reads. */
        from = (next + s->slots - 1) % s->slots;
        s->pending = 0;
    }
    start = mg_time_monotonic_ns();
    bind(GL_PIXEL_PACK_BUFFER, s->pbo[from]);
    pixels = map(GL_PIXEL_PACK_BUFFER, 0, (intptr_t)size, GL_MAP_READ_BIT);
    if (!pixels) goto failed;
    memcpy(s->pixels, pixels, size);
    if (!unmap(GL_PIXEL_PACK_BUFFER)) goto failed;
    s->map_ns += mg_time_monotonic_ns() - start;
    bind(GL_PIXEL_PACK_BUFFER, 0);
    return READ_READY;

failed:
    bind(GL_PIXEL_PACK_BUFFER, 0);
    release_pack_buffers(s);
    s->pbo_disabled = true;
    mg_note_once("java: ES2 pack buffers unavailable, using synchronous readback");
    return READ_FAILED;
}
#endif

/* Read the default framebuffer bottom-first. Leave the app's framebuffer,
 * pack buffer and pixel-store settings intact on every path. */
static read_result read_back(gl_surf *s, gl_ctx *x, read_request request)
{
    fn_get_integerv get = FN(fn_get_integerv, F_GET_INTEGERV, "glGetIntegerv");
    fn_bind bind_fb = FN(fn_bind, F_BIND_FRAMEBUFFER, "glBindFramebuffer"), bind_buffer = FN(fn_bind, F_BIND_BUFFER, "glBindBuffer");
    fn_pixel_storei store = FN(fn_pixel_storei, F_PIXEL_STOREI, "glPixelStorei");
    fn_read_pixels read = FN(fn_read_pixels, F_READ_PIXELS, "glReadPixels");
    mg_egl_readback_pack pack;
    i32 fb = 0;
    u32 fb_target = x->version >= 3 ? GL_READ_FRAMEBUFFER : GL_FRAMEBUFFER;
    read_result result = READ_FAILED;
    size_t need;
    if (!get || !store || !read || (x->version >= 2 && !bind_fb) || s->width <= 0 || s->height <= 0 ||
        (size_t)s->width > SIZE_MAX / 4 / (size_t)s->height) return READ_FAILED;
    need = (size_t)s->width * (size_t)s->height * 4;
    if (s->pixels_size < need) {
        u8 *pixels = (u8 *)realloc(s->pixels, need);
        if (!pixels) return READ_FAILED;
        s->pixels = pixels;
        s->pixels_size = need;
    }
    if (x->version >= 2) {
        get(x->version >= 3 ? GL_READ_FRAMEBUFFER_BINDING : GL_FRAMEBUFFER_BINDING, &fb);
        if (fb) bind_fb(fb_target, 0);
    }
    if (x->bgra < 0) {
        fn_get_string string = FN(fn_get_string, F_GET_STRING, "glGetString");
        const char *ext = string ? (const char *)string(GL_EXTENSIONS) : NULL;
        x->pack_caps = mg_egl_pack_capabilities(x->version >= 3, ext);
#ifdef MG_WP81
        x->nv_fence = ext && strstr(ext, "GL_NV_fence");
        x->es2_pack = x->version == 2 && mg_egl_es2_pack_buffers(ext);
        x->bgra = mg_egl_readback_bgra(x->version >= 2, ext, get);
#else
        x->bgra = ext && strstr(ext, "GL_EXT_read_format_bgra") ? 1 : 0;
#endif
    }
    if (mg_egl_readback_pack_begin(&pack, x->pack_caps, get, store, bind_buffer)) {
#ifdef MG_WP81
        if (x->es2_pack && s->pbo_ctx == x && !s->pbo_disabled && request != READ_CURRENT)
            result = es2_readback(s, x, request, read, bind_buffer, need);
#endif
        if (result == READ_FAILED) {
            if (request == READ_CURRENT || x->version < 3 || !read_back_async(s, x, read, bind_buffer, need))
                read(0, 0, s->width, s->height, x->bgra ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, s->pixels);
            result = READ_READY;
        }
        mg_egl_readback_pack_finish(&pack, store, bind_buffer);
    }
    if (fb) bind_fb(fb_target, (u32)fb);
    return result;
#else
static bool read_back_current(gl_surf *s, gl_ctx *x, bool allow_async, bool force_rgba)
{
    fn_get_integerv get = FN(fn_get_integerv, F_GET_INTEGERV, "glGetIntegerv");
    fn_bind bind_fb = FN(fn_bind, F_BIND_FRAMEBUFFER, "glBindFramebuffer"), bind_buffer = FN(fn_bind, F_BIND_BUFFER, "glBindBuffer");
    fn_pixel_storei store = FN(fn_pixel_storei, F_PIXEL_STOREI, "glPixelStorei");
    fn_read_pixels read = FN(fn_read_pixels, F_READ_PIXELS, "glReadPixels");
    typedef u32 (*fn_framebuffer_status)(u32);
    typedef void (*fn_read_buffer)(u32);
    fn_framebuffer_status status = x->version >= 2 ? FN(fn_framebuffer_status, F_FRAMEBUFFER_STATUS, "glCheckFramebufferStatus") : NULL;
    fn_read_buffer select_read = x->version >= 3 ? FN(fn_read_buffer, F_READ_BUFFER, "glReadBuffer") : NULL;
    fn_get_string string = FN(fn_get_string, F_GET_STRING, "glGetString");
    const char *extensions;
    mg_egl_readback_pack pack;
    i32 fb = 0, read_source = GL_BACK;
    bool copied;
    u32 fb_target = x->version >= 3 ? GL_READ_FRAMEBUFFER : GL_FRAMEBUFFER;
    size_t row, need;
    if (s->mutex_failed) {
        t_error = mg_egl_device_removed() ? EGL_CONTEXT_LOST : EGL_BAD_SURFACE;
        return false;
    }
    if (!get || !store || !read || s->width <= 0 || s->height <= 0 ||
        (size_t)s->width > SIZE_MAX / 4 || (x->version >= 2 && !bind_fb) ||
        (x->version >= 3 && !bind_buffer)) return false;
    row = (size_t)s->width * 4;
    if ((size_t)s->height > SIZE_MAX / row) return false;
    need = row * (size_t)s->height;
    extensions = string ? (const char *)string(GL_EXTENSIONS) : NULL;
    if (s->pixels_size < need) {
        u8 *pixels = (u8 *)calloc(1, need);
        if (!pixels) {
            t_error = EGL_BAD_ALLOC;
            return false;
        }
        free(s->pixels);
        s->pixels = pixels;
        s->pixels_size = need;
    }
    if (x->version >= 2 && bind_fb) {
        get(x->version >= 3 ? GL_READ_FRAMEBUFFER_BINDING : GL_FRAMEBUFFER_BINDING, &fb);
        if (fb) bind_fb(fb_target, 0);
        if (status && status(fb_target) != GL_FRAMEBUFFER_COMPLETE) {
            if (fb) bind_fb(fb_target, (u32)fb);
            t_error = EGL_BAD_SURFACE;
            return false;
        }
    }
    if (!mg_egl_readback_pack_begin(&pack, mg_egl_pack_capabilities(x->version >= 3, extensions), get, store, bind_buffer)) {
        if (fb) bind_fb(fb_target, (u32)fb);
        t_error = EGL_BAD_MATCH;
        return false;
    }
    if (select_read) {
        get(GL_READ_BUFFER, &read_source);
        if (read_source != GL_BACK) select_read(GL_BACK);
    }
    x->bgra = !force_rgba && mg_egl_readback_bgra(x->version >= 2, extensions, get);
    copied = allow_async && !mg_egl_lost() && read_back_async(s, x, read, bind_buffer, need);
    if (!copied && !mg_egl_lost())
        read(0, 0, s->width, s->height, x->bgra ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, s->pixels);
    mg_egl_readback_pack_finish(&pack, store, bind_buffer);
    if (select_read && read_source != GL_BACK) select_read((u32)read_source);
    if (fb) bind_fb(fb_target, (u32)fb);
    mg_egl_poll_mesa_reset();
    return !mg_egl_lost();
}

static bool read_back(gl_surf *s, gl_ctx *x, bool allow_async, bool force_rgba)
{
    mg_egl_readback_surface saved;
    i32 error = mg_egl_readback_surface_begin(E.display, s->handle, &saved);
    bool ready = false;
    if (!error) {
        ready = read_back_current(s, x, allow_async, force_rgba);
        error = mg_egl_readback_surface_end(E.display, s->handle, &saved);
    }
    if (error) {
        if (mg_egl_lost()) mg_egl_lost_take_current();
        t_error = error;
        return false;
    }
    return ready;
#endif
}

/*
 * How long a swap at `now` waits before it returns, with *due brought on to when it may: no sooner than a sixtieth of a
 * second after the one before was due, as a swap interval of 1 has it. By default late frames are owed the time, a tenth of
 * a second at the most: quick ones after them wait for nothing until it is made up. A surface's first swap waits for
 * nothing, and neither does one later than what is owed: what it is late by is forgotten there, and it is not made a
 * sixtieth later still (Asphalt Nitro's frames of 60 ms on a Lumia 950 XL: every second one of them waited a whole
 * period more, an eighth of the little it drew a second).
 */
u64 mg_java_gl_pace(u64 *due, u64 now)
{
#ifdef MG_WP81
    const u64 period = mg_wp81_period_ns();
    /* The phone presents the latest picture. Bursts after a long frame
       only displace pictures before the UI can present them. Keep the
       phase through timer jitter. Catch up at most one timer tick per
       turn so a late handoff won't trigger a short frame right after it. */
    const u64 catchup = 1000000ull;
    if (!*due || now >= *due + 2 * period) {
        *due = now;
    } else {
        *due += period;
        if (now > *due + catchup) *due = now - catchup;
    }
#else
    const u64 period = 16666667ull;
    const u64 late = 100000000ull;
    if (!*due || now > *due + late) *due = now;
    else *due += period;
#endif
    return *due > now ? *due - now : 0;
}

/*
 * A swap is paced (mg_java_gl_pace). The display's turn the swapping thread holds is let go of while it waits
 * (mg_egl_turn_pause): the display's other threads draw meanwhile.
 */
static void pace(gl_surf *s)
{
    /* (The flag gl-unpaced: no pacing, a game's frames as fast as its thread makes them -- what a frame costs the processor,
       measured as frames a second: docs/PERFORMANCE.md, "A game on ANGLE".) */
    static int unpaced = -1;
    u64 wait;
    if (unpaced < 0) unpaced = mg_flag("gl-unpaced") ? 1 : 0;
    if (unpaced) return;
    u64 now = mg_time_monotonic_ns();
    wait = mg_java_gl_pace(&s->due, now);
#ifdef MG_WP81
    mg_atomic_xchg(&last_swap_ms, (i32)(now / 1000000ull));
    /* Win32 Sleep rounds up to a millisecond. Target the nearest tick,
       accounting for the time spent releasing EGL. No busy waiting. */
    if (wait >= 500000 + s->wake_bias) {
        void *paused = mg_egl_turn_pause();
        u64 released = mg_time_monotonic_ns();
        if (s->due >= released + 500000 + s->wake_bias) {
            u64 requested = s->due - released - s->wake_bias;
            u64 ticks = (requested + 500000) / 1000000;
            mg_sleep_ns(ticks * 1000000);
            /* Track Windows timer oversleep separately from rounding.
               Bound correction to one tick even after a long preemption. */
            u64 elapsed = mg_time_monotonic_ns() - released;
            u64 extra = elapsed > ticks * 1000000 ? elapsed - ticks * 1000000 : 0;
            s->wake_bias = (7 * s->wake_bias + (extra > 1000000 ? 1000000 : extra)) / 8;
        }
        mg_egl_turn_resume(paused);
    }
    u64 end = mg_time_monotonic_ns();
    if (!s->pace_start) s->pace_start = end;
    if (s->last_return) {
        u64 gap = end - s->last_return;
        if (gap > s->gap_max) s->gap_max = gap;
        if (gap > 25000000) ++s->delayed;
    }
    s->last_return = end;
    ++s->pace_samples;
    s->sleep_ns += end - now;
    if (wait && end > s->due) s->late_ns += end - s->due;
    if (end - s->pace_start >= 5000000000ull) {
        double n = s->pace_samples * 1e6, r = s->reads ? s->reads * 1e6 : 1e6;
        mg_info("java: GL pacing: %u swaps, %u gaps over 25 ms, max %.2f ms, wait %.2f ms, overshoot %.2f ms per swap; "
                "producer sync %.2f ms, shell handoff %.2f ms, ES2 submit %.2f ms, map and copy %.2f ms per read, %u deferred",
                s->pace_samples, s->delayed, s->gap_max / 1e6, s->sleep_ns / n, s->late_ns / n,
                s->sync_ns / n, s->handoff_ns / n, s->submit_ns / r, s->map_ns / r, s->deferred);
        s->pace_start = end;
        s->sync_ns = s->handoff_ns = 0;
        s->gap_max = s->sleep_ns = s->late_ns = s->submit_ns = s->map_ns = 0;
        s->pace_samples = s->delayed = s->deferred = s->reads = 0;
    }
#else
    if (wait) {
        void *paused = mg_egl_turn_pause();
        mg_sleep_ns(wait);
        mg_egl_turn_resume(paused);
    }
#endif
}

/*
 * A swap where the shell composes the window: the frame handed to the shell by the texture's shared handle; the shell has
 * copied what it keeps when gl_frame returns, and the app draws the next frame into the same texture. Where ANGLE shares the
 * texture with a keyed mutex (ndk/mg_egl.c), ANGLE's device lets go of it for the copy -- the shell acquires it, copies,
 * releases -- and takes it back before the app draws again; the mutex orders the two devices' work on the graphics
 * processor, so the frame is only flushed (glFlush), and the shell does not wait for its copy either: this thread goes on to
 * the next frame while the graphics processor still draws this one. (Finished here with glFinish, the thread waited for the
 * whole frame every swap -- a fifth of Asphalt 9's GL thread on its loading screen -- and the processor and the graphics
 * processor took turns.) Without a mutex the frame is finished (glFinish: this thread may wait, the app's main thread and the
 * UI thread never do), and the shell waits for its copy. False: the shell cannot take frames, and the window is composed
 * here from now on.
 */
/* The ring's other pbuffers and its fences gone, the current one kept as the surface's handle. */
static void ring_drop(gl_surf *s)
{
    int i;
    if (!s || !s->ring_n) return;
    for (i = 0; i < s->ring_n; i++) {
#if defined(MG_WP81)
        if (s->producer) mg_phone_fence_free(s->ring_fence[i]);
        else if (s->ring_fence[i]) E.destroy_sync(E.display, s->ring_fence[i]);
#elif MG_MOBILE_GRAPHICS
        if (s->ring_fence[i]) E.destroy_sync(E.display, s->ring_fence[i]);
#else
        if (s->ring_fence[i]) E.sync.destroy(E.display, s->ring_fence[i]);
#endif
        if (s->ring[i] && s->ring[i] != s->handle) E.destroy_surface(E.display, s->ring[i]);
        s->ring[i] = NULL;
        s->ring_share[i] = s->ring_fence[i] = NULL;
    }
    s->ring_n = 0;
#ifdef MG_WP81
    s->producer = NULL;
    s->producer_drained = false;
#endif
    s->ring_tried = false;
}

/* The ring made, once, for a surface whose first texture is shared without a mutex: false where it cannot be (it is not tried again). */
static bool ring_make(gl_surf *s)
{
    EGLint attribs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    int i;
    if (s->ring_tried) return s->ring_n > 0;
    s->ring_tried = true;
    bool fenced = E.fences;
#ifdef MG_WP81
    /* E.fences also covers Megler's glFinish-based EGL emulation. */
    if (s->share && !s->mutex) {
        s->producer = mg_egl_phone_device(E.display);
        fenced = s->producer != NULL || E.fences;
    }
#endif
    if (!fenced || !s->share || s->mutex) {
        mg_info("java: a %dx%d window surface's frames are finished at each swap (%s)", s->width, s->height,
                !E.fences ? "no EGL_KHR_fence_sync" : !s->share ? "no shared texture" : "a keyed mutex");
        return false;
    }
#ifdef MG_WP81
    /* Under pressure keep sharing the original texture. Extra buffers
       would compete with the app and video decoder for the same limit. */
    u64 limit = mg_mem_limit();
    if (limit && mg_mem_usage() + (80ull << 20) >= limit) return false;
#endif
    attribs[1] = s->width;
    attribs[3] = s->height;
    s->ring[0] = s->handle;
    s->ring_share[0] = s->share;
    for (i = 1; i < (int)MG_COUNT(s->ring); i++) {
        void *handle = NULL;
        s->ring[i] = E.create_pbuffer(E.display, s->config, attribs);
        if (!s->ring[i] || !E.query_pointer(E.display, s->ring[i], EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE, &handle) || !handle) {
            if (s->ring[i]) E.destroy_surface(E.display, s->ring[i]);
            s->ring[i] = NULL;
            s->ring_n = i;
            ring_drop(s);
            s->ring_tried = true;
            mg_warn("java: no second shared texture for a %dx%d window surface (EGL error 0x%x): its swaps finish each frame before the shell has it",
                    (int)attribs[1], (int)attribs[3], (unsigned)E.get_error());
            return false;
        }
        s->ring_share[i] = handle;
    }
    s->ring_n = (int)MG_COUNT(s->ring);
    s->ring_cur = 0;
    s->ring_prev = -1;
#if MG_MOBILE_GRAPHICS
#ifdef MG_WP81
    mg_info("java: %dx%d GL window, %d shared textures with %s", s->width, s->height, s->ring_n,
            s->producer ? "D3D11 event queries" : "EGL fences");
#else
    mg_info("java: a %dx%d window surface's frames go to the shell in turn from %d shared textures, each once its fence has passed: no swap waits for the GPU",
            s->width, s->height, s->ring_n);
#endif
#else
    mg_info("java: a %dx%d window surface's frames go to the shell in turn from %d shared textures, each once its fence has passed",
            s->width, s->height, s->ring_n);
#endif
    return true;
}

/*
 * The part of the surface the app draws in (mg_java_gl_window_content: what ANativeWindow_setBuffersGeometry asked for, at
 * the bottom left of a surface that keeps the view's size), told to the shell before each frame (megler_gfx_host.
 * gl_content; 0, 0: the whole), which shows that part scaled to the view. gl_frame keeps saying the surface's own size:
 * the shell finds the frame in Mesa's texture by it, which has rows to spare (drivers/mesa-arm32, megler-0028).
 */
static void tell_content(gl_surf *s, layer *l)
{
    int w = s->content_w > 0 && s->content_w <= s->width ? s->content_w : 0;
    int h = s->content_h > 0 && s->content_h <= s->height ? s->content_h : 0;
    if (!g_shell->gl_content) return;
    if (!w || !h || (w == s->width && h == s->height)) w = h = 0;
    g_shell->gl_content(g_shell->user, layer_index(l), w, h);
}

#if MG_MOBILE_GRAPHICS
/*
 * A swap of a ring's surface: the frame just drawn fenced; the one before handed to the shell once its fence has passed (it
 * has, as a rule: a frame's time ago); the app's context made current on the next pbuffer. One frame later on the screen
 * than a swap that finishes, and none of the waiting.
 */
static bool ring_frame(gl_surf *s, gl_ctx *x, layer *l, bool *shown, u64 *finished)
{
    typedef void (*fn_flush)(void);
    fn_flush flush = FN(fn_flush, F_FLUSH, "glFlush");
    int cur = s->ring_cur, prev = s->ring_prev, next = (cur + 1) % s->ring_n;
    bool active = true, taken = false;
    void *paused;
#ifdef MG_WP81
    u64 sync_start = mg_time_monotonic_ns();
    if (s->producer) {
        const bool pending = prev >= 0 && !s->producer_drained;
        if ((!pending || s->ring_fence[prev]) &&
            mg_egl_phone_fence(s->producer, &s->ring_fence[cur], pending ? s->ring_fence[prev] : NULL)) {
            s->producer_drained = false;
        } else {
            // A single late event used to disable GPU sharing for the
            // entire session. Finish this context's work on both buffers
            // before handing off the previous picture. On the next swap
            // submit a fresh query without waiting on a stale one.
            fn_flush finish = FN(fn_flush, F_FINISH, "glFinish");
            if (!finish || s->producer != mg_egl_phone_device(E.display) || mg_egl_device_removed()) {
                mg_warn("java: shared frame producer unavailable, switching to readback");
                ring_drop(s);
                return false;
            }
            finish();
            if (mg_egl_device_removed()) {
                ring_drop(s);
                return false;
            }
            s->producer_drained = true;
            mg_note_once("java: shared frame query missed, finished the producer and kept GPU sharing");
        }
        *finished = mg_time_monotonic_ns();
    } else
#endif
    {
        s->ring_fence[cur] = E.create_sync(E.display, 0x30F9 /* EGL_SYNC_FENCE_KHR */, NULL);
        if (flush) flush();
#ifdef MG_WP81
        if (!s->ring_fence[cur]) {
            ring_drop(s);
            return false;
        }
#endif
        *finished = mg_time_monotonic_ns();
    }
    if (prev >= 0) {
#ifdef MG_WP81
        if (!s->producer && s->ring_fence[prev]) {
#else
        if (s->ring_fence[prev]) {
#endif
            /* (A second at the most; EGL_SYNC_FLUSH_COMMANDS_BIT_KHR.) */
#ifdef MG_WP81
            if (E.client_wait(E.display, s->ring_fence[prev], 1, 1000000000ull) != 0x30F6) {
                ring_drop(s);
                return false;
            }
#else
            E.client_wait(E.display, s->ring_fence[prev], 1, 1000000000ull);
#endif
            E.destroy_sync(E.display, s->ring_fence[prev]);
            s->ring_fence[prev] = NULL;
        }
#else
/*
 * Fence the frame just drawn. Hand the previous frame to the shell only once the producer has finished it.
 * The next pbuffer becomes current only if EGL accepts the binding.
 */
static bool ring_frame(gl_surf *s, gl_ctx *x, layer *l, bool *shown, u64 *finished)
{
    typedef void (*fn_flush)(void);
    fn_flush flush = FN(fn_flush, F_FLUSH, "glFlush");
    int cur = s->ring_cur, prev = s->ring_prev, next = (cur + 1) % s->ring_n;
    static const u32 fence_type = 0x30F9; /* EGL_SYNC_FENCE_KHR */
    static const EGLint fence_signaled = 0x30F6; /* EGL_CONDITION_SATISFIED_KHR */
    bool active = true, taken = false;
    void *paused;

    s->ring_fence[cur] = flush ? E.sync.create(E.display, fence_type, NULL) : NULL;
    if (!s->ring_fence[cur]) {
        mg_warn("java: the shared window frame could not be fenced");
        ring_drop(s);
        return false;
    }
    flush();
    *finished = mg_time_monotonic_ns();
    if (prev >= 0) {
        if (!s->ring_fence[prev] ||
            E.sync.wait(E.display, s->ring_fence[prev], 0, 1000000000ull) != fence_signaled) {
            mg_warn("java: the previous shared window frame fence did not signal");
            ring_drop(s);
            return false;
        }
        E.sync.destroy(E.display, s->ring_fence[prev]);
        s->ring_fence[prev] = NULL;
#endif
#ifdef MG_WP81
        *finished = mg_time_monotonic_ns();
        s->sync_ns += *finished - sync_start;
#endif
        mg_lock_acquire(&g_window_lock);
        active = l->active;
        mg_lock_release(&g_window_lock);
        if (active) {
            paused = mg_egl_turn_pause();
            tell_content(s, l);
#ifdef MG_WP81
            u64 handoff = mg_time_monotonic_ns();
            t_ring_frame = s->ring_share[prev];
#endif
            taken = g_shell->gl_frame(g_shell->user, layer_index(l), s->ring_share[prev], s->width, s->height);
#ifdef MG_WP81
            t_ring_frame = NULL;
            s->handoff_ns += mg_time_monotonic_ns() - handoff;
#endif
            mg_egl_turn_resume(paused);
        }
    }
    *shown = taken;
#if MG_MOBILE_GRAPHICS && !defined(MG_WP81)
    s->ring_prev = cur;
    s->ring_cur = next;
    s->handle = s->ring[next];
    s->share = s->ring_share[next];
    if (!E.make_current(E.display, s->handle, s->handle, x->handle))
        mg_note_once("java: the next of a window surface's pbuffers could not be made current (EGL error 0x%x)", (unsigned)E.get_error());
    /*
     * (The first swap shows nothing yet: still a success, the frame is on its way. So is a swap while the layer shows
     * nothing, as shell_frame has it: only a frame the shell refused ends its composing.)
     */
    return taken || prev < 0 || !active;
#else
    if (!taken && prev >= 0 && active) {
        ring_drop(s);
        return false;
    }
    /* eglMakeCurrent sees the backing surface through the app's window handle.
     * Publish the next pbuffer for that lookup and roll it back if the bind fails. */
    EGLSurface previous = s->handle;
    s->handle = s->ring[next];
    if (!E.make_current(E.display, s->handle, s->handle, x->handle)) {
        s->handle = previous;
        mg_warn("java: the next window pbuffer could not be made current (EGL error 0x%x)", (unsigned)E.get_error());
        ring_drop(s);
        return false;
    }
    s->ring_prev = cur;
    s->ring_cur = next;
    s->share = s->ring_share[next];
    return true;
#endif
}

#if !MG_MOBILE_GRAPHICS
static bool transfer_texture_mutex(void *mutex, bool take_back, bool *failed)
{
    if (*failed) return false;
    if (!mutex) return true;
    if (take_back ? mg_egl_keyed_mutex_back(mutex) : mg_egl_keyed_mutex(mutex, false)) return true;
    *failed = true;
    if (take_back) mg_note_once("java: restoring access to a shared texture failed; recreating the surface is required");
    else mg_note_once("java: releasing access to a shared texture failed; recreating the surface is required");
    return false;
}

static void query_surface_share(gl_surf *s)
{
    if (!s->share_asked) {
        void *handle = NULL;
        s->share_asked = true;
        if (E.query_pointer && E.query_pointer(E.display, s->handle, EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE, &handle) && handle) s->share = handle;
        else mg_note_once("java: EGL gave no shared handle for a surface's texture (EGL error 0x%x)", (unsigned)E.get_error());
        s->mutex = s->share ? mg_egl_surface_mutex(E.display, s->handle) : NULL;
    }
}
#endif

static bool shell_frame(gl_surf *s, layer *l, bool *shown, u64 *finished)
{
    typedef void (*fn_finish)(void);
    fn_finish finish = FN(fn_finish, F_FINISH, "glFinish"), flush = FN(fn_finish, F_FLUSH, "glFlush");
    bool active, taken;
    void *paused;
    *shown = false;
    *finished = mg_time_monotonic_ns();
#if MG_MOBILE_GRAPHICS
    if (!s->share_asked) {
        void *handle = NULL;
        s->share_asked = true;
        if (E.query_pointer && E.query_pointer(E.display, s->handle, EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE, &handle) && handle) s->share = handle;
        else mg_note_once("java: EGL gave no shared handle for a surface's texture (EGL error 0x%x)", (unsigned)E.get_error());
        s->mutex = s->share ? mg_egl_surface_mutex(E.display, s->handle) : NULL;
    }
#endif
    if (!s->share || !finish) return false;
    if (s->mutex && flush) flush();
    else finish();
    *finished = mg_time_monotonic_ns();
    mg_lock_acquire(&g_window_lock);
    active = l->active;
    mg_lock_release(&g_window_lock);
    if (!active) return true;
#if MG_MOBILE_GRAPHICS
    if (s->mutex) mg_egl_keyed_mutex(s->mutex, false);
    /* (Not in the display's turn: the shell copies on its own device, and may wait for the screen meanwhile.) */
    paused = mg_egl_turn_pause();
    tell_content(s, l);
    taken = g_shell->gl_frame(g_shell->user, layer_index(l), s->share, s->width, s->height);
    mg_egl_turn_resume(paused);
    /* (And ANGLE made to bind the surface to its device again, which Direct3D unbound with the mutex: mg_egl_keyed_mutex_back.) */
    if (s->mutex && !mg_egl_keyed_mutex_back(s->mutex))
        mg_note_once("java: a surface's keyed mutex could not be taken back from the shell: what the app draws in it now is dropped");
#else
    if (!transfer_texture_mutex(s->mutex, false, &s->mutex_failed)) return false;
    /* (Not in the display's turn: the shell copies on its own device, and may wait for the screen meanwhile.) */
    paused = mg_egl_turn_pause();
    tell_content(s, l);
    taken = g_shell->gl_frame(g_shell->user, layer_index(l), s->share, s->width, s->height);
    mg_egl_turn_resume(paused);
    /* (And ANGLE made to bind the surface to its device again, which Direct3D unbound with the mutex: mg_egl_keyed_mutex_back.) */
    if (!transfer_texture_mutex(s->mutex, true, &s->mutex_failed)) return false;
#endif
    *shown = taken;
    return taken;
}

#ifdef MG_WP81
/* Non-sharing ANGLE has already read the frame back. On a slow bus it
 * can cost more to upload it again than to blend the views locally.
 * Require two slow windows on a stable surface, clipping outliers so a
 * GC pause cannot decide the result. Shared textures never enter here. */
static void time_upload(u64 elapsed)
{
    if (C.upload.cooldown) {
        --C.upload.cooldown;
        return;
    }
    C.upload.total_ns += elapsed > 10000000 ? 10000000 : elapsed;
    ++C.upload.frames;
}

static bool try_local_composition(gl_surf *s, gl_ctx *x, layer *l)
{
    const size_t size = (size_t)C.width * C.height * 4;
    const u64 limit = mg_mem_limit();
    if (!size || size > (4u << 20) || (limit && mg_mem_usage() + (48ull << 20) >= limit)) return false;
    for (int i = 0; i < MAX_LAYERS; ++i)
        if (&C.layers[i] != l && C.layers[i].active) return false;

    /* The app may never draw its overlay again. Keep the GPU path unless
       the exact view plane is available and a trial blend is cheaper. */
    C.out = (u8 *)malloc(size);
    if (!C.out || !phone_views(C.out, C.width, C.height)) goto failed;
    if (!blank_pixels(C.out, size)) {
        C.views = (u8 *)malloc(size);
        if (!C.views) goto failed;
        memcpy(C.views, C.out, size);
    }
    {
        classify(l, 0, C.height);
        layer trial = *l;
        trial.rows_valid = true;
        trial.frame = s->pixels;
        trial.fw = s->width;
        trial.fh = s->height;
        trial.bgra = x->bgra == 1;
        const u64 start = mg_time_monotonic_ns();
        compose(&trial, 0, 0, C.width, C.height);
        const u64 blend = mg_time_monotonic_ns() - start;
        const u64 upload = (C.upload.slow_ns + C.upload.total_ns) / 60;
        /* Allow for the final copy from the CPU to the display. */
        if (blend + 1500000 < upload) {
            l->rows_valid = true;
            stop_shell(true);
            mg_info("java: adaptive GL composition: upload %.2f ms, trial blend %.2f ms, using CPU with retained views",
                    (double)upload / 1e6, (double)blend / 1e6);
            return true;
        }
    }
failed:
    free(C.views);
    free(C.out);
    C.views = C.out = NULL;
    return false;
}
#endif

static void show_readback(gl_surf *s, gl_ctx *x, layer *l, u64 t0, u64 t1)
{
    u64 t2 = 0, t3;
    bool shown = false;
    void *paused;
    /* (Composing and showing make no call of OpenGL ES: not in the display's turn.) */
    paused = mg_egl_turn_pause();
    mg_lock_acquire(&g_window_lock);
#ifdef MG_WP81
    if (l->active && C.shell == 2) {
        bool eligible = phone_views && !C.upload.forced && C.have_views && l->placed && !l->pending &&
                        !l->flags && l->w > 0 && l->h > 0 && l->rows && !C.views;
        if (eligible && C.upload.slow_ns && C.upload.frames == 30 && C.upload.total_ns >= 30ull * 4500000) {
            if (try_local_composition(s, x, l)) goto local;
            C.upload.cooldown = 600;
        }
        if (C.upload.frames == 30) {
            C.upload.slow_ns = C.upload.total_ns >= 30ull * 4500000 ? C.upload.total_ns : 0;
            C.upload.total_ns = 0;
            C.upload.frames = 0;
        }
        const u64 start = mg_time_monotonic_ns();
        if (phone_upload(layer_index(l), s->pixels, s->width, s->height, x->bgra == 1)) {
            shown = C.have_views && l->placed && l->w > 0 && l->h > 0;
            t2 = mg_time_monotonic_ns();
            if (eligible) time_upload(t2 - start);
            goto recorded;
        }
        /* Keep the current pixels for the CPU fallback on this very swap. */
        stop_shell(false);
    }
local:
#endif
    if (l->active) {
        /* The frame just read is the layer's now; the layer's last one is where the next is read to. */
        u8 *spare = l->frame;
        size_t spare_size = l->frame_size;
        l->frame = s->pixels;
        l->frame_size = s->pixels_size;
        l->fw = s->width;
        l->fh = s->height;
        l->bgra = x->bgra == 1;
        s->pixels = spare;
        s->pixels_size = spare_size;
        if (C.have_views && l->placed && l->w > 0 && l->h > 0) {
            /* A layer over the views or a media overlay, or one another layer's rectangle crosses: its rectangle composed whole, the layers in their order. */
            if ((l->flags & (MEGLER_GL_ABOVE | MEGLER_GL_OVERLAY)) || crossed(l)) {
                compose_part(l->x, l->y, l->x + l->w, l->y + l->h);
            } else {
                if (!l->rows_valid) {
                    classify(l, 0, C.height);
                    l->rows_valid = true;
                }
                compose(l, l->x, l->y, l->x + l->w, l->y + l->h);
            }
            t2 = mg_time_monotonic_ns();
            show_part(l->x, l->y, l->x + l->w, l->y + l->h);
            shown = true;
        }
    }
#ifdef MG_WP81
recorded:
#endif
    if (!shown) t2 = mg_time_monotonic_ns();
    t3 = mg_time_monotonic_ns();
    record_swap(t0, t1, t2, t3, shown);
    mg_lock_release(&g_window_lock);
    mg_egl_turn_resume(paused);
    if (shown) mg_run_count_frame();
}

/*
 * A swap: a window surface's frame handed to the shell, which composes the window (shell_frame), or read back, composed
 * under the views here and shown; and the swap paced. A pbuffer's swap does nothing, as on Android. The thread is the one
 * that drew, with the context current.
 */
static bool swap(gl_surf *s, gl_ctx *x)
{
    layer *l;
    u64 t0, t1;
    bool shown = false;
    if (!s || !x) return false;
#if !MG_MOBILE_GRAPHICS
    mg_egl_poll_mesa_reset();
#endif
    if (mg_egl_lost()) {
        /*
         * Mesa's device is lost (ndk/mg_egl.c, "a lost device"): nothing flushed, fenced or handed to the shell -- each submit
         * would be refused and keep what it used -- and the context let go of, so that the thread's calls go nowhere; the app
         * is told EGL_CONTEXT_LOST, as by Android's EGL after a reset.
         */
        mg_egl_lost_take_current();
        t_error = EGL_CONTEXT_LOST;
        mg_egl_lost_refused("eglSwapBuffers (the app's Java): EGL_CONTEXT_LOST");
        return false;
    }
#if !MG_MOBILE_GRAPHICS
    if (s->mutex_failed) {
        t_error = mg_egl_device_removed() ? EGL_CONTEXT_LOST : EGL_BAD_SURFACE;
        return false;
    }
#endif
    /* ANGLE's device removed: EGL_CONTEXT_LOST, as Android's EGL after a GPU reset (mg_egl_angle_lost). */
    if (mg_egl_angle_lost()) {
        t_error = EGL_CONTEXT_LOST;
        return false;
    }
    l = s->layer;
    if (!l) return true;
    t0 = mg_time_monotonic_ns();
#ifdef MG_WP81
    /* Separate time between calls (game, scheduling, initialization)
       from time spent in readback, composition and the pacing wait. */
    if (s->last_return && s->stall_reports < 4 && t0 > s->last_return + 100000000ull) {
        ++s->stall_reports;
        mg_info("java: GL swap %u arrived %.1f ms after the previous return", s->swaps + 1, (t0 - s->last_return) / 1e6);
    }
#endif
    s->swaps++;
    if (trace_surfaces() && t0 - s->traced_at >= TRACE_EVERY) {
        s->traced_at = t0;
        trace_frame(s, x, l);
#if MG_MOBILE_GRAPHICS
        t0 = mg_time_monotonic_ns();
    }
    if (C.shell == 1) {
        u64 finished;
        /* (The first swap asks for the shared texture, the way the ring is made: from the second on, the ring where there is one.) */
        bool done = s->ring_n || (s->share_asked && ring_make(s)) ? ring_frame(s, x, l, &shown, &finished) : shell_frame(s, l, &shown, &finished);
#else
        if (mg_egl_lost()) return false;
        t0 = mg_time_monotonic_ns();
    }
    if (C.shell == 1) {
        u64 finished;
        query_surface_share(s);
        bool done = s->ring_n || ring_make(s) ? ring_frame(s, x, l, &shown, &finished) : shell_frame(s, l, &shown, &finished);
#endif
        if (done) {
            t1 = mg_time_monotonic_ns();
            mg_lock_acquire(&g_window_lock);
            record_swap(t0, finished, finished, t1, shown);
            mg_lock_release(&g_window_lock);
            if (shown) mg_run_count_frame();
            pace(s);
            return true;
        }
#if MG_MOBILE_GRAPHICS
        mg_lock_acquire(&g_window_lock);
        stop_shell(false);
        mg_lock_release(&g_window_lock);
    }
    switch (read_back(s, x, READ_SWAP)) {
        case READ_FAILED: return false;
        case READ_QUEUED: pace(s); return true;
        case READ_READY: break;
    }
#else
        if (s->mutex_failed) {
            t_error = mg_egl_device_removed() ? EGL_CONTEXT_LOST : EGL_BAD_SURFACE;
            return false;
        }
        mg_lock_acquire(&g_window_lock);
        stop_shell(false);
        mg_lock_release(&g_window_lock);
    }
    if (!read_back(s, x, true, false)) return false;
#endif
    t1 = mg_time_monotonic_ns();
    show_readback(s, x, l, t0, t1);
    pace(s);
    return true;
}

/* ------------------------------------------------------------ megler.EGLNative */

/* The calling thread is a GL thread of a GLSurfaceView's: there EGL answers for the thread's own context (MeglerEGL). */
static MG_THREAD_LOCAL bool t_render;

static gl_ctx *ctx_arg(mg_jcall *c, int k) { return (gl_ctx *)(mg_addr)c->args[k].j; }
static gl_surf *surf_arg(mg_jcall *c, int k) { return (gl_surf *)(mg_addr)c->args[k].j; }

/* createContext(int version, long share): a context; 0 when none could be made. */
N(EN_createContext) { c->ret.j = (i64)(mg_addr)ctx_new(c->args[0].i, ctx_arg(c, 1)); }
N(EN_destroyContext) { ctx_free(ctx_arg(c, 0)); }
/* createSurface(int width, int height): a pbuffer of the app's own, which nothing shows. */
N(EN_createSurface) { c->ret.j = (i64)(mg_addr)surf_new(c->args[0].i, c->args[1].i, NULL); }

/* createWindowSurface(Object view, int width, int height): a pbuffer whose frames are shown where the view is. */
N(EN_createWindowSurface)
{
    layer *l;
    mg_lock_acquire(&g_window_lock);
    l = c->args[0].l ? layer_of(c->args[0].l, true) : NULL;
    mg_lock_release(&g_window_lock);
    c->ret.j = (i64)(mg_addr)surf_new(c->args[1].i, c->args[2].i, l);
}

N(EN_destroySurface) { surf_free(surf_arg(c, 0)); }
N(EN_makeCurrent)
{
    c->ret.z = make_current(surf_arg(c, 0), ctx_arg(c, 1));
    if (!c->ret.z && egl_ready()) t_error = E.get_error();
}
/* error(): the EGL error of the calling thread's last refused call of these (EGL_CONTEXT_LOST, EGL_BAD_ALLOC...), 0 for none; then 0. */
N(EN_error)
{
    c->ret.i = t_error == EGL_SUCCESS ? 0 : t_error;
    t_error = 0;
}

/* swap(long surface, long context, int x, int y, int width, int height): the view's rectangle as the app's thread saw it, for a view that has not said where it is yet. */
N(EN_swap)
{
    gl_surf *s = surf_arg(c, 0);
    layer *l = s ? s->layer : NULL;
    if (l && c->args[4].i > 0 && c->args[5].i > 0) {
        mg_lock_acquire(&g_window_lock);
        if (!l->placed && !l->pending) {
            i32 x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            l->px = c->args[2].i;
            l->py = c->args[3].i;
            l->pw = c->args[4].i;
            l->ph = c->args[5].i;
            take_place(l, &x0, &y0, &x1, &y1);
        }
        mg_lock_release(&g_window_lock);
    }
    c->ret.z = swap(s, ctx_arg(c, 1));
}

/*
 * resizeSurface(long surface, long context, int width, int height): a window surface made again at its view's new size, as
 * Android's buffers follow a SurfaceView's; current with the context again, on the thread that draws. Its frames' shared
 * texture, read-back buffers and pixels are of the old one: they go, and its next swap asks again. False: it stays as it was.
 */
N(EN_resizeSurface)
{
    gl_surf *s = surf_arg(c, 0);
    gl_ctx *x = ctx_arg(c, 1);
    EGLint attribs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    EGLSurface fresh;
    c->ret.z = false;
    if (!s || !x || !egl_ready() || c->args[2].i <= 0 || c->args[3].i <= 0) return;
    attribs[1] = c->args[2].i;
    attribs[3] = c->args[3].i;
    fresh = E.create_pbuffer(E.display, s->config, attribs);
    if (!fresh) {
        mg_warn("java: a window surface could not be made %dx%d (EGL error 0x%x): it stays %dx%d", (int)attribs[1], (int)attribs[3],
                (unsigned)E.get_error(), s->width, s->height);
        return;
    }
    if (!E.make_current(E.display, fresh, fresh, x->handle)) {
        E.destroy_surface(E.display, fresh);
        return;
    }
    mg_info("java: a window surface is %dx%d from now on, as its view (it was %dx%d)", (int)attribs[1], (int)attribs[3], s->width, s->height);
    if (s->mutex) mg_egl_keyed_mutex(s->mutex, false);
    ring_drop(s);
    E.destroy_surface(E.display, s->handle);
#ifdef MG_WP81
    s->due = 0;
#endif
    s->handle = fresh;
    s->width = attribs[1];
    s->height = attribs[3];
    s->share = NULL;
    s->mutex = NULL;
    s->share_asked = false;
#if !MG_MOBILE_GRAPHICS
    s->mutex_failed = false;
#endif
    if (s->pbo[0] && s->pbo_ctx == (void *)x) {
        /* (The old size's pack buffers, of this context, which is current: made again at the next read back.) */
#ifdef MG_WP81
        if (s->slots) release_pack_buffers(s);
        else
#endif
        {
            fn_gen_buffers del = FN(fn_gen_buffers, F_DELETE_BUFFERS, "glDeleteBuffers");
            if (del) del(2, s->pbo);
        }
    }
    s->pbo_ctx = NULL;
    s->pbo[0] = s->pbo[1] = 0;
#if !MG_MOBILE_GRAPHICS
    s->pbo_disabled = false;
#endif
    c->ret.z = true;
}

static bool texture_frame(gl_surf *s, int id);

/* Share a Java TextureView frame through the same path as native EGL.
 * If the shell declines, Java reads the pixels back and calls pace. */
N(EN_swapTexture)
{
    gl_surf *s = surf_arg(c, 0);
    c->ret.z = s && !s->layer && c->args[1].i > 0 && mg_java_gfx_textures() && texture_frame(s, c->args[1].i);
    if (!c->ret.z) return;
    mg_note_once("java: sharing EGL frames with TextureView on the GPU");
    pace(s);
}
/* pace(long surface): the end of a swap whose frame was read back. */
N(EN_pace) { if (surf_arg(c, 0)) pace(surf_arg(c, 0)); }

N(EN_isRenderThread) { c->ret.z = t_render; }

/* glesVersion(): 3.0 where the display has OpenGL ES 3 configurations, else 2.0 (also with no EGL at all: Android always has 2). */
N(EN_glesVersion) { c->ret.i = egl_ready() && E.es3 ? 0x30000 : 0x20000; }

/* hide(): no view's frames are shown (the original's: every SurfaceView of its with EGL on it said this when it went). */
N(EN_hide)
{
    int i;
    (void)c;
    mg_lock_acquire(&g_window_lock);
    for (i = 0; i < MAX_LAYERS; i++)
        if (C.layers[i].view) layer_off(&C.layers[i]);
    mg_lock_release(&g_window_lock);
}

/*
 * place(Object view, int x, int y, int width, int height, int flags): where the view is on the screen, said as it is drawn
 * (with its hole, under the window), and how its frames go with the views (MEGLER_GL_*, EGLNative.PLACE_*).
 */
N(EN_place)
{
    layer *l;
    mg_lock_acquire(&g_window_lock);
    l = c->args[0].l ? layer_of(c->args[0].l, false) : NULL;
    if (l) {
        l->px = c->args[1].i;
        l->py = c->args[2].i;
        l->pw = c->args[3].i;
        l->ph = c->args[4].i;
        l->pflags = c->args[5].i & (MEGLER_GL_ABOVE | MEGLER_GL_TRANSLUCENT | MEGLER_GL_OVERLAY);
        l->pending = true;
    }
    mg_lock_release(&g_window_lock);
}

/*
 * forget(Object view): the view's surface is gone (it left its window, or its window was hidden): its frames are not shown,
 * and the windows native code has of it are no longer valid (mg_java_ndk.c). Said after its surfaceDestroyed callbacks.
 */
N(EN_forget)
{
    layer *l;
    mg_lock_acquire(&g_window_lock);
    l = c->args[0].l ? layer_of(c->args[0].l, false) : NULL;
    if (l) layer_off(l);
    mg_lock_release(&g_window_lock);
    if (c->args[0].l) mg_java_ndk_view_gone(c->args[0].l);
}

/* ------------------------------------------- window surfaces of native code */

/*
 * An EGL window surface native code made on a SurfaceView's window (eglCreateWindowSurface on what ANativeWindow_fromSurface
 * gave it: mg_java_ndk.c, ndk/mg_egl.c). It is what a window surface made from Java on the view is -- a pbuffer on the view's
 * layer, swapped by swap() -- with what that one has from megler.EGLNative instead: the configuration it is made with, and the
 * context it is drawn in, which is whatever the app made current, read at each swap for what a read-back needs of it. On a
 * SurfaceTexture's window it is on no view, and each frame is read back for the texture, as MeglerEGL reads one back for it.
 */
typedef struct native_surf {
    gl_surf *s;                        /* the pbuffer now */
    EGLConfig config;
    gl_ctx ctx;                        /* of the context current at the last swap: its version and read-back format */
    EGLContext ctx_of;
    u8 *frame;                         /* on no view: the last frame read back, R, G, B, A, rows bottom first */
    size_t frame_size;
#if MG_MOBILE_GRAPHICS
    int fw, fh;
#endif
} native_surf;

void *mg_java_gl_window_surface(mg_jobj *view, int width, int height, void *const *configs, int count)
{
    native_surf *n;
    gl_surf *s;
    layer *l = NULL;
    mg_jvalue args[1];
    if (count <= 0 || !egl_ready()) {
        mg_warn("java: no window surface on a view's window: %s", count <= 0 ? "no configuration of EGL's will do for it" : "the EGL of Megler's is not to be had");
        return NULL;
    }
    if (view) {
        mg_lock_acquire(&g_window_lock);
        l = layer_of(view, true);
        mg_lock_release(&g_window_lock);
        if (!l) return NULL;
    }
    s = surf_new_with(width, height, l, configs, count);
    if (!s) return NULL;
    n = (native_surf *)mg_alloc(sizeof(*n));
    n->s = s;
    /* (The size changing later makes the next pbuffer with the configuration this one took.) */
    n->config = s->config;
    n->ctx.version = 2;
#if MG_MOBILE_GRAPHICS
    n->ctx.bgra = -1;
#endif
    if (view) {
        /* The view keeps its area clear from now on and says where it is, as for a surface made from Java on it (MeglerEGL): the frames are under it. */
        memset(args, 0, sizeof(args));
        args[0].z = 1;
        if (!mg_dvm_call_virtual(view, "meglerSetGL", "(Z)V", args, NULL)) mg_dvm_clear_pending();
    }
    return n;
}

void *mg_java_gl_window_handle(void *surface, int *width, int *height)
{
    native_surf *n = (native_surf *)surface;
    if (width) *width = n->s->width;
    if (height) *height = n->s->height;
    return n->s->handle;
}

bool mg_java_gl_share_frame(void *display, void *pbuffer, mg_java_gl_share *share, int id, int width, int height)
{
    typedef void (*fn_finish)(void);
    fn_finish finish = FN(fn_finish, F_FINISH, "glFinish"), flush = FN(fn_finish, F_FLUSH, "glFlush");
    bool taken;
    void *paused;
#if MG_MOBILE_GRAPHICS
    if (id <= 0 || !mg_java_gl_shares_frames()) return false;
#else
    if (id <= 0 || share->mutex_failed || !mg_java_gl_shares_frames()) return false;
#endif
    if (!share->asked) {
        void *handle = NULL;
        share->asked = true;
        if (E.query_pointer && E.query_pointer(display, pbuffer, EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE, &handle) && handle) share->handle = handle;
        else mg_note_once("java: EGL gave no shared handle for a surface's texture (EGL error 0x%x)", (unsigned)E.get_error());
        share->mutex = share->handle ? mg_egl_surface_mutex(display, pbuffer) : NULL;
    }
    if (!share->handle || !finish) return false;
    if (share->mutex && flush) flush();
    else finish();
#if MG_MOBILE_GRAPHICS
    if (share->mutex) mg_egl_keyed_mutex(share->mutex, false);
    /* (The shell's copy not in the display's turn, as a window surface's frame: shell_frame.) */
    paused = mg_egl_turn_pause();
    taken = g_shell->texture_frame(g_shell->user, id, share->handle, width, height);
    mg_egl_turn_resume(paused);
    if (share->mutex && !mg_egl_keyed_mutex_back(share->mutex))
        mg_note_once("java: a surface's keyed mutex could not be taken back from the shell: what the app draws in it now is dropped");
    return taken;
#else
    if (!transfer_texture_mutex(share->mutex, false, &share->mutex_failed)) return false;
    /* (The shell's copy not in the display's turn, as a window surface's frame: shell_frame.) */
    paused = mg_egl_turn_pause();
    taken = g_shell->texture_frame(g_shell->user, id, share->handle, width, height);
    mg_egl_turn_resume(paused);
    return transfer_texture_mutex(share->mutex, true, &share->mutex_failed) && taken;
#endif
}

bool mg_java_gl_shares_frames(void) { return g_shell && g_shell->texture_frame && g_shell->draw_texture && egl_ready() && E.share; }

void mg_java_gl_share_gone(int id)
{
    if (id > 0 && g_shell && g_shell->texture_frame) g_shell->texture_frame(g_shell->user, id, NULL, 0, 0);
}

/* A frame of a pbuffer on no view handed to the shell as the picture of `id` (mg_java_gl_share_frame). */
static bool texture_frame(gl_surf *s, int id)
{
    mg_java_gl_share share;
    bool taken;
    share.asked = s->share_asked;
#if MG_MOBILE_GRAPHICS
    share.handle = s->share;
    share.mutex = s->mutex;
    taken = mg_java_gl_share_frame(E.display, s->handle, &share, id, s->width, s->height);
    s->share_asked = share.asked;
#else
    share.mutex_failed = s->mutex_failed;
    share.handle = s->share;
    share.mutex = s->mutex;
    taken = mg_java_gl_share_frame(E.display, s->handle, &share, id, s->width, s->height);
    s->share_asked = share.asked;
    s->mutex_failed = share.mutex_failed;
#endif
    s->share = share.handle;
    s->mutex = share.mutex;
    return taken;
}

void mg_java_gl_window_content(void *surface, int width, int height)
{
    native_surf *n = (native_surf *)surface;
    if (!n || !n->s) return;
    n->s->content_w = width;
    n->s->content_h = height;
}

#if MG_MOBILE_GRAPHICS
void mg_java_gl_window_swap(void *surface, int width, int height) { (void)mg_java_gl_window_swap_texture(surface, width, height, 0); }

bool mg_java_gl_window_swap_texture(void *surface, int width, int height, int texture_id)
{
    native_surf *n = (native_surf *)surface;
    bool on_gpu = false;
    EGLContext current = E.current_context ? E.current_context() : NULL;
    if (current != n->ctx_of) {
        EGLint version = 2;
        n->ctx_of = current;
        if (current && E.query_context) E.query_context(E.display, current, EGL_CONTEXT_CLIENT_VERSION, &version);
        n->ctx.handle = current;
        n->ctx.version = version >= 3 ? 3 : 2;
        n->ctx.bgra = -1;
    }
    if (n->s->layer) {
        swap(n->s, &n->ctx);
    } else if (texture_id > 0 && texture_frame(n->s, texture_id)) {
        /* On no view, for a TextureView: the frame the shell's picture of the texture's id, on the graphics processor. */
        static volatile i32 said;
        if (!mg_atomic_xchg(&said, 1)) mg_info("java: a TextureView's OpenGL ES frames stay on the graphics processor (the shell keeps them, nothing read back)");
        on_gpu = true;
        pace(n->s);
    } else {
        /* On no view: the frame read back for the texture, R, G, B, A as SurfaceTexture.meglerPostRgba takes it, and the swap paced. */
        n->ctx.bgra = 0;
        if (read_back(n->s, &n->ctx, READ_CURRENT) == READ_READY) {
            u8 *spare = n->frame;
            size_t spare_size = n->frame_size;
            n->frame = n->s->pixels;
            n->frame_size = n->s->pixels_size;
            n->fw = n->s->width;
            n->fh = n->s->height;
            n->s->pixels = spare;
            n->s->pixels_size = spare_size;
        }
        pace(n->s);
    }
#else
i32 mg_java_gl_window_swap(void *surface, int width, int height, int texture_id, mg_java_gl_window_frame *frame)
{
    native_surf *n = (native_surf *)surface;
    bool swapped = false, on_gpu = false;
    EGLContext current = E.current_context ? E.current_context() : NULL;
    i32 saved_error, frame_error;
    if (frame) memset(frame, 0, sizeof(*frame));
    if (!current) return EGL_BAD_SURFACE;
    if (mg_egl_lost()) return EGL_CONTEXT_LOST;
    if (current != n->ctx_of) {
        EGLint version = 2;
        n->ctx_of = current;
        if (current && E.query_context) E.query_context(E.display, current, EGL_CONTEXT_CLIENT_VERSION, &version);
        n->ctx.handle = current;
        n->ctx.version = version >= 3 ? 3 : 2;
        /* The new context may have unrelated GL buffer names. Never reuse or delete the old context's buffers here. */
        n->s->pbo[0] = n->s->pbo[1] = 0;
        n->s->pbo_ctx = NULL;
        n->s->pbo_disabled = false;
    }
    saved_error = t_error;
    t_error = 0;
    if (n->s->layer) {
        swapped = swap(n->s, &n->ctx);
    } else if (texture_id > 0 && texture_frame(n->s, texture_id)) {
        /* On no view, for a TextureView: the frame the shell's picture of the texture's id, on the graphics processor. */
        static volatile i32 said;
        if (!mg_atomic_xchg(&said, 1)) mg_info("java: a TextureView's OpenGL ES frames stay on the graphics processor (the shell keeps them, nothing read back)");
        swapped = on_gpu = true;
    } else {
        /* On no view: the frame read back for the texture, R, G, B, A as SurfaceTexture.meglerPostRgba takes it, and the swap paced. */
        if (read_back(n->s, &n->ctx, true, true)) {
            u8 *spare = n->frame;
            size_t spare_size = n->frame_size;
            n->frame = n->s->pixels;
            n->frame_size = n->s->pixels_size;
            n->s->pixels = spare;
            n->s->pixels_size = spare_size;
            swapped = true;
        }
    }
    frame_error = t_error;
    t_error = saved_error;
    if (mg_egl_lost()) return EGL_CONTEXT_LOST;
    if (!swapped) return frame_error && frame_error != EGL_SUCCESS ? frame_error : EGL_BAD_SURFACE;
    if (frame && !n->s->layer) {
        frame->width = n->s->width;
        frame->height = n->s->height;
        frame->on_gpu = on_gpu;
        if (!on_gpu) frame->pixels = n->frame;
    }
    if (!n->s->layer) pace(n->s);
#endif
    if (width > 0 && height > 0 && (width != n->s->width || height != n->s->height)) {
        /* The window's buffers are another size now: so is the surface, from the next frame on (the caller makes this one current). */
        gl_surf *fresh = surf_new_with(width, height, n->s->layer, &n->config, 1);
        if (fresh) {
            mg_info("java: a window surface of native code's is %dx%d from now on (it was %dx%d)", width, height, n->s->width, n->s->height);
            surf_free(n->s);
            n->s = fresh;
        }
    }
#if MG_MOBILE_GRAPHICS
    return on_gpu;
}

const void *mg_java_gl_window_pixels(void *surface, int *width, int *height)
{
    native_surf *n = (native_surf *)surface;
    *width = n->fw;
    *height = n->fh;
    return n->frame && n->fw > 0 ? n->frame : NULL;
#else
    return 0;
#endif
}

void mg_java_gl_window_destroy(void *surface)
{
    native_surf *n = (native_surf *)surface;
    if (!n) return;
    surf_free(n->s);
    free(n->frame);
    free(n);
}

/* ------------------------------------------------------------ the GL thread */

/*
 * A GLSurfaceView's GL thread (megler.Native.startGL): one for each view whose renderer is started, a thread of the app's
 * (Java attached, its native code can run on it). What it does each turn the view decides (GLSurfaceView.meglerFrame, the
 * overlay's): docs/ARCHITECTURE.md, "OpenGL ES from an app's Java".
 */
#define MAX_GL_THREADS 8
enum { FRAME_DRAW = 1, FRAME_EXIT = 2, FRAME_NO_SURFACE = 4, FRAME_PAUSED = 8, FRAME_PRESERVE = 16 };

typedef struct gl_view {
    mg_jobj *view, *renderer, *gl10, *config;      /* roots of the collector's while the thread runs */
    int version, number;
    volatile i32 running;
} gl_view;

static mg_lock g_thread_lock = MG_LOCK_INIT;
static mg_cond g_thread_wake = MG_COND_INIT;

static struct {
    volatile i32 wakes;                /* counted up by every requestRender: a thread waits until it moves */
    gl_view views[MAX_GL_THREADS];
    bool roots;
    i32 numbers;
} T;

N(Native_requestRender)
{
    (void)c;
    mg_lock_acquire(&g_thread_lock);
    T.wakes++;
    mg_cond_broadcast(&g_thread_wake);
    mg_lock_release(&g_thread_lock);
}

static void gl_wait(i32 seen)
{
    mg_lock_acquire(&g_thread_lock);
    /* (A second at most: a wake lost by some other path costs no more than that.) */
    if (T.wakes == seen) mg_cond_wait_ns(&g_thread_wake, &g_thread_lock, 1000000000ull);
    mg_lock_release(&g_thread_lock);
}

/* MeglerEGL's own answers on this thread: the thread's context and surface (0 for none), so that EGL called by the renderer finds them. */
static void tell_egl(gl_view *g, gl_ctx *x, gl_surf *s)
{
    mg_jvalue args[6];
    memset(args, 0, sizeof(args));
    args[0].j = (i64)(mg_addr)x;
    args[1].j = (i64)(mg_addr)s;
    args[2].i = s ? s->width : 0;
    args[3].i = s ? s->height : 0;
    args[4].i = x ? x->version : 0;
    args[5].l = g->view;
    if (!mg_dvm_call_static("javax/microedition/khronos/egl/MeglerEGL", "meglerRenderThread", "(JJIIILandroid/view/SurfaceView;)V", args, NULL)) mg_dvm_clear_pending();
}

static void free_render_surface(gl_surf *s, gl_ctx *x)
{
#ifdef MG_WP81
    if (s->pbo_ctx == x && s->pbo[0] && !mg_egl_lost() && make_current(s, x))
        release_pack_buffers(s);
#endif
    make_current(NULL, x);
    surf_free(s);
}

static MG_HOSTCB void gl_main(void *arg)
{
    gl_view *g = (gl_view *)arg;
    char name[32];
    gl_ctx *x = NULL;
    gl_surf *s = NULL;
    layer *l = NULL;
    int w = 0, h = 0;
    bool created = false, changed = false;
#if !MG_MOBILE_GRAPHICS
    bool first_surface = true, first_draw = true;
#endif
    /* When a surface that could not be made is asked for again; 0 while there is no such failure. */
    u64 bad_until = 0;
#ifdef MG_WP81
    i32 input_w = 0, input_h = 0;
#endif
    /* The context was let go of for a surface that could not be made beside it: the one made next flushes what it held away. */
    bool lost = false;
    /* The view asked for a frame (meglerFrame said so once) and it has not been drawn yet: its surface could not be made. */
    bool owed = false;
    mg_jobj *thrown = NULL;
    mg_jvalue v, args[3];
    /* A thread of the app's: its native code may run on it (a renderer's onDrawFrame calling the app's library). */
    mg_gthread_self();
    mg_dvm_self();
    snprintf(name, sizeof(name), "GLThread %d", g->number);
    mg_dvm_thread_attach(name, NULL, false);
#if !MG_MOBILE_GRAPHICS
#if MG_ARCH_ARM64
    if (!strcmp(mg_host_name(), "win32-x64-arm64-translated"))
        mg_thread_set_priority(NULL, 1);
#endif
#endif
    t_render = true;
    memset(args, 0, sizeof(args));
    /* What the renderer is handed: the GL10 (the app's wrapper's, if it set one) and the configuration its chooser chose. */
    v.j = 0;
    if (mg_dvm_call_virtual(g->view, "meglerRendererGL", "()Ljavax/microedition/khronos/opengles/GL;", NULL, &v)) g->gl10 = v.l;
    v.j = 0;
    if (mg_dvm_pending() == NULL && mg_dvm_call_virtual(g->view, "meglerConfig", "()Ljavax/microedition/khronos/egl/EGLConfig;", NULL, &v)) g->config = v.l;
    if (mg_dvm_pending()) goto end;
    x = ctx_new(g->version, NULL);
    if (!x) {
        mg_warn("java: %s: no OpenGL ES %d context, so the renderer of %s is not started", name, g->version, mg_dvm_class_name(g->view));
        goto end;
    }
    make_current(NULL, x);
    tell_egl(g, x, NULL);
    mg_info("java: %s draws the renderer %s of %s, with OpenGL ES %d", name, mg_dvm_class_name(g->renderer), mg_dvm_class_name(g->view), x->version);
    for (;;) {
        i32 seen = T.wakes, sw, sh;
        i64 state;
        v.j = 0;
        /* The events queued for this thread run here, inside meglerFrame. */
        if (!mg_dvm_call_virtual(g->view, "meglerFrame", "()J", NULL, &v)) break;
        state = v.j;
        if (state & FRAME_EXIT) break;
        if (state & (FRAME_NO_SURFACE | FRAME_PAUSED)) {
            /* As Android's GLThread: the surface goes when the view's does and on pause, and the context too on pause unless the app asked to keep it. */
            if (s) {
                free_render_surface(s, x);
                s = NULL;
                tell_egl(g, x, NULL);
            }
            if ((state & FRAME_PAUSED) && !(state & FRAME_PRESERVE) && x) {
                make_current(NULL, NULL);
                ctx_free(x);
                x = NULL;
                created = false;
                tell_egl(g, NULL, NULL);
            }
            gl_wait(seen);
            continue;
        }
        sw = (i32)((state >> 32) & 0xFFFF);
        sh = (i32)((state >> 16) & 0xFFFF);
#ifdef MG_WP81
        const i32 source_w = sw, source_h = sh;
        phone_render_size(&sw, &sh);
#endif
        /* (A renderer that draws when asked is asked once: the frame is owed until it is drawn, on a surface made later too.) */
        if (state & FRAME_DRAW) owed = true;
        if (!x) {
            x = ctx_new(g->version, NULL);
            if (!x) {
                /* (Refused for Mesa's lost device: Android's GLThread throws what its EglHelper throws then, and the app ends.) */
                if (mg_egl_lost()) mg_dvm_throw("java/lang/RuntimeException", "createContext failed: EGL_BAD_ALLOC");
                break;
            }
            make_current(NULL, x);
            if (lost) {
                /* (Direct3D destroys what was let go of when its work is flushed: before the surface is asked for again.) */
                typedef void (*fn_flush)(void);
                fn_flush flush = FN(fn_flush, F_FLUSH, "glFlush");
                if (flush) flush();
                lost = false;
            }
            created = false;
            tell_egl(g, x, NULL);
        }
        if (!s || sw != w || sh != h) {
            /* The new surface before the old one goes: the view's layer, where it is and its last frame, stay meanwhile. */
            gl_surf *old = s;
            mg_lock_acquire(&g_window_lock);
            l = layer_of(g->view, true);
            mg_lock_release(&g_window_lock);
            /* (A surface that could not be made a moment ago is not asked for at every wake.) */
            if (!s && bad_until && mg_time_monotonic_ns() < bad_until) {
                gl_wait(seen);
                continue;
            }
            s = surf_new(sw, sh, l);
#ifdef MG_WP81
            if (s && x->version == 2 && g_shell && g_shell->present && !mg_flag("gl-sync-readback"))
                s->pbo_ctx = x;
#endif
            if (old) {
                free_render_surface(old, x);
            }
            if (!s) {
                /*
                 * Refused beside a context that holds what the renderer made: here a surface is memory of the same Direct3D
                 * device as the app's textures (on Android it is the compositor's), so there is no room for it while they
                 * are there. The context is lost, as Android's is when the graphics memory is taken from an app in the
                 * background: let go of with all it held, a new one made, the surface asked for again at once, and the
                 * renderer told to make its things again (onSurfaceCreated; libGDX loads its managed textures again).
                 * Age of History II came back from a suspension with 1.2 GB in use, 29 of Direct3D's 32 MB stretches of
                 * addresses and none free for a 30th, and its 1280x720 surface was refused (EGL_BAD_ALLOC); the context,
                 * let go of five seconds later as the thread ended, gave back 520 MB and 19 of the stretches. Once: a new
                 * context with nothing in it is not let go of for the same.
                 */
                if (created) {
                    mg_warn("java: %s has no surface to draw on beside what its context holds: the context is lost, and the renderer makes its things again in a new one", name);
                    make_current(NULL, NULL);
                    ctx_free(x);
                    x = NULL;
                    created = false;
                    lost = true;
                    w = h = 0;
                    tell_egl(g, NULL, NULL);
                    continue;
                }
                /* No surface could be made, which is not the thread's end: as Android's GLThread with a surface it cannot
                   make, it goes on running the view's events and tries again a second later. Ended, it left the app
                   waiting for a frame that could not come: Age of History II (libGDX) came back from a suspension with
                   1.2 GB in use, its surface was refused (EGL_BAD_ALLOC), and its next onPause waited four seconds for
                   the thread to answer and then asked to be killed, over and over. */
                if (!bad_until) mg_warn("java: %s has no surface to draw on; it goes on without one and asks again every second", name);
                bad_until = mg_time_monotonic_ns() + 1000000000ull;
                w = h = 0;
                tell_egl(g, x, NULL);
                gl_wait(seen);
                continue;
            }
            if (bad_until) mg_info("java: %s has a surface again", name);
            bad_until = 0;
            w = sw;
            h = sh;
            changed = true;
            make_current(s, x);
            tell_egl(g, x, s);
            /* The view keeps its area clear from now on: the frame is under it. */
            args[0].j = 0;
            args[0].z = 1;
            if (!mg_dvm_call_virtual(g->view, "meglerSetGL", "(Z)V", args, NULL)) break;
        }
        if (!created) {
#if MG_MOBILE_GRAPHICS
            args[0].l = g->gl10;
            args[1].l = g->config;
            if (!mg_dvm_call_virtual(g->renderer, "onSurfaceCreated", "(Ljavax/microedition/khronos/opengles/GL10;Ljavax/microedition/khronos/egl/EGLConfig;)V", args, NULL))
                break;
#else
            u64 started = 0;
            if (first_surface) {
                mg_info("java: %s: calling the renderer's first onSurfaceCreated (%dx%d)", name, w, h);
                started = mg_time_monotonic_ns();
            }
            args[0].l = g->gl10;
            args[1].l = g->config;
            if (!mg_dvm_call_virtual(g->renderer, "onSurfaceCreated", "(Ljavax/microedition/khronos/opengles/GL10;Ljavax/microedition/khronos/egl/EGLConfig;)V", args, NULL))
                break;
            if (first_surface) {
                mg_info("java: %s: first onSurfaceCreated returned in %.1f ms", name,
                        (mg_time_monotonic_ns() - started) / 1000000.0);
                first_surface = false;
            }
#endif
            created = true;
        }
#ifdef MG_WP81
        /* The GL callback uses buffer pixels. Android still dispatches
           touch in view coordinates, even if a fixed cap makes two
           successive layouts produce the very same buffer size. */
        if (phone_limit_gl &&
            (changed || source_w != input_w || source_h != input_h)) {
            mg_jvalue size[4] = {0};
            size[0].i = source_w;
            size[1].i = source_h;
            size[2].i = w;
            size[3].i = h;
            if (!mg_dvm_call_virtual(g->view, "meglerRenderSize", "(IIII)V", size, NULL)) break;
            input_w = source_w;
            input_h = source_h;
        }
#endif
        if (changed) {
            args[0].l = g->gl10;
            args[1].j = 0;
            args[1].i = w;
            args[2].j = 0;
            args[2].i = h;
            if (!mg_dvm_call_virtual(g->renderer, "onSurfaceChanged", "(Ljavax/microedition/khronos/opengles/GL10;II)V", args, NULL)) break;
            changed = false;
        }
        if (owed) {
#if MG_MOBILE_GRAPHICS
#ifdef MG_WP81
            u64 draw_start = s->swaps < 120 ? mg_time_monotonic_ns() : 0;
#endif
            owed = false;
            args[0].l = g->gl10;
            if (!mg_dvm_call_virtual(g->renderer, "onDrawFrame", "(Ljavax/microedition/khronos/opengles/GL10;)V", args, NULL)) break;
#ifdef MG_WP81
            if (draw_start) {
                u64 cost = mg_time_monotonic_ns() - draw_start;
                if (cost > 100000000ull)
                    mg_info("java: GL startup onDrawFrame %u took %.1f ms", s->swaps + 1, cost / 1e6);
            }
#endif
            /* (The renderer may have made another context current: the frame is this one's.) */
            if (!make_current(s, x) && !mg_egl_lost()) break;
            if (!swap(s, x) && mg_egl_lost()) {
                /*
                 * EGL_CONTEXT_LOST: Mesa's device is lost (ndk/mg_egl.c, "a lost device"). As Android's GLThread then, the
                 * surface and the context go and a new context is asked for at the next turn -- which is refused, the
                 * device being the process's only one, and the thread throws as Android's does.
                 */
                mg_warn("java: %s: its context is lost with Mesa's device; the surface and the context go, and a new context is asked for", name);
#else
            u64 started = 0;
            owed = false;
            if (first_draw) {
                mg_info("java: %s: calling the renderer's first onDrawFrame (%dx%d)", name, w, h);
                started = mg_time_monotonic_ns();
            }
            args[0].l = g->gl10;
            if (!mg_dvm_call_virtual(g->renderer, "onDrawFrame", "(Ljavax/microedition/khronos/opengles/GL10;)V", args, NULL)) break;
            if (first_draw) {
                mg_info("java: %s: first onDrawFrame returned in %.1f ms", name,
                        (mg_time_monotonic_ns() - started) / 1000000.0);
                started = mg_time_monotonic_ns();
            }
            /* (The renderer may have made another context current: the frame is this one's.) */
            make_current(s, x);
            const bool swapped = swap(s, x);
            if (first_draw) {
                const double ms = (mg_time_monotonic_ns() - started) / 1000000.0;
                if (swapped)
                    mg_info("java: %s: first OpenGL frame handed over in %.1f ms", name, ms);
                else
                    mg_warn("java: %s: first OpenGL frame rejected after %.1f ms (EGL 0x%04x)", name, ms, t_error);
                first_draw = false;
            }
            if (!swapped && (mg_egl_lost() || (s->mutex_failed && t_error == EGL_CONTEXT_LOST))) {
                /* Like Android's GLThread on EGL_CONTEXT_LOST, discard both objects before requesting a new context. */
                mg_warn("java: %s: graphics device lost; discarding the surface and context", name);
#endif
                surf_free(s);
                s = NULL;
                make_current(NULL, NULL);
                ctx_free(x);
                x = NULL;
                created = false;
                w = h = 0;
                tell_egl(g, NULL, NULL);
                continue;
#if !MG_MOBILE_GRAPHICS
            }
            if (!swapped && s->mutex_failed) {
                free_render_surface(s, x);
                s = NULL;
                owed = true;
                w = h = 0;
                bad_until = mg_time_monotonic_ns() + 1000000000ull;
                tell_egl(g, x, NULL);
                gl_wait(seen);
#endif
            }
        } else {
#ifdef MG_WP81
            if (s->pending && !mg_egl_lost() && make_current(s, x)) {
                u64 start = mg_time_monotonic_ns();
                if (read_back(s, x, READ_LAST) == READ_READY)
                    show_readback(s, x, s->layer, start, mg_time_monotonic_ns());
            }
#endif
            gl_wait(seen);
        }
    }
end:
    /* What the renderer threw ends the thread as an exception nothing catches ends any of the app's threads; first the thread's own things go. */
    thrown = mg_dvm_pending();
    if (thrown) {
        char what[300];
        mg_dvm_describe_pending(what, sizeof(what));
        mg_warn("java: %s ends: the renderer threw %s", name, what);
        mg_dvm_clear_pending();
    }
    if (s) {
        free_render_surface(s, x);
    }
    if (x) {
        make_current(NULL, NULL);
        ctx_free(x);
    }
    tell_egl(g, NULL, NULL);
    mg_lock_acquire(&g_window_lock);
    if (C.first_swap) stats_line(NULL, C.first_swap, mg_time_monotonic_ns());
    mg_lock_release(&g_window_lock);
    mg_info("java: %s ended", name);
    g->view = g->renderer = g->gl10 = g->config = NULL;
    if (thrown) mg_dvm_throw_object(thrown);
    t_render = false;
    mg_dvm_thread_detach();
    mg_atomic_xchg(&g->running, 0);
}

/* startGL(GLSurfaceView view, Renderer renderer, int esVersion): the view's renderer, on a GL thread of its own. */
N(Native_startGL)
{
    gl_view *g = NULL;
    mg_thread *t;
    int i;
    mg_lock_acquire(&g_thread_lock);
    if (!T.roots) {
        for (i = 0; i < MAX_GL_THREADS; i++) {
            mg_dvm_add_root(&T.views[i].view);
            mg_dvm_add_root(&T.views[i].renderer);
            mg_dvm_add_root(&T.views[i].gl10);
            mg_dvm_add_root(&T.views[i].config);
        }
        T.roots = true;
    }
    for (i = 0; i < MAX_GL_THREADS && !g; i++)
        if (!T.views[i].running) g = &T.views[i];
    if (g) {
        memset(g, 0, sizeof(*g));
        g->view = c->args[0].l;
        g->renderer = c->args[1].l;
        g->version = c->args[2].i;
        g->number = ++T.numbers;
        g->running = 1;
    }
    mg_lock_release(&g_thread_lock);
    if (!g) {
        mg_warn("java: more than %d GLSurfaceViews draw at once: this one's renderer is not started", MAX_GL_THREADS);
        return;
    }
    mg_lock_acquire(&g_window_lock);
    C.stats.threads++;
    mg_lock_release(&g_window_lock);
    /* Android gives a thread of the app's a megabyte; this layer's own frames are on it too. */
    t = mg_thread_start(gl_main, g, 2u << 20, "GLThread");
    if (t) {
        mg_thread_detach(t);
    } else {
        mg_warn("java: no thread could be started for a GLSurfaceView's renderer");
        g->view = g->renderer = NULL;
        mg_atomic_xchg(&g->running, 0);
    }
}

/* ---------------------------------------------------------------- EGL14
 *
 * android.opengl.EGL14 (and EGLExt's presentation time) as Android has it: a thin layer over the native EGL, whose handles
 * are its own. Each call is the very function an app's native code is bound to (ndk/mg_egl.c, through mg_egl_host), and
 * an EGLDisplay, EGLConfig, EGLContext or EGLSurface of EGL14's is that function's handle: what getNativeHandle() gives
 * native code is what native code would have made itself, and a handle native code made (eglGetCurrentContext) is one
 * EGL14 takes. A window surface is native code's window surface on ANativeWindow_fromSurface's window of the Surface
 * (mg_java_ndk.c): a SurfaceView's composed in the view's hole, a SurfaceTexture's frames handed to the texture, and a
 * swap of it presents whether Java or native code asks for it.
 *
 * Until 0.1.0.888 EGL14 was a layer over EGL10 (MeglerEGL, megler.EGLNative) whose handles were numbers of its own (0x1000,
 * 0x1008, ...): Spotify's Rive renderer (app.rive.core.RenderContextGL) made its display and context through EGL14 and handed
 * their handles to its native code (librive-android.so), whose eglMakeCurrent was refused with EGL_BAD_DISPLAY, and its
 * Wrapped story cards were never drawn. EGL10 and GLSurfaceView stay as they are (MeglerEGL).
 */

enum {
    E14_GET_ERROR, E14_GET_DISPLAY, E14_INITIALIZE, E14_TERMINATE, E14_QUERY_STRING, E14_GET_CONFIGS, E14_CHOOSE_CONFIG,
    E14_GET_CONFIG_ATTRIB, E14_CREATE_WINDOW_SURFACE, E14_CREATE_PBUFFER_SURFACE, E14_DESTROY_SURFACE, E14_QUERY_SURFACE,
    E14_BIND_API, E14_QUERY_API, E14_WAIT_CLIENT, E14_RELEASE_THREAD, E14_SURFACE_ATTRIB, E14_BIND_TEX_IMAGE,
    E14_RELEASE_TEX_IMAGE, E14_SWAP_INTERVAL, E14_CREATE_CONTEXT, E14_DESTROY_CONTEXT, E14_MAKE_CURRENT,
    E14_GET_CURRENT_CONTEXT, E14_GET_CURRENT_SURFACE, E14_GET_CURRENT_DISPLAY, E14_QUERY_CONTEXT, E14_WAIT_GL, E14_WAIT_NATIVE,
    E14_SWAP_BUFFERS, E14_PRESENTATION_TIME, E14_COUNT
};
static const char *const k_e14_names[E14_COUNT] = {
    "eglGetError", "eglGetDisplay", "eglInitialize", "eglTerminate", "eglQueryString", "eglGetConfigs", "eglChooseConfig",
    "eglGetConfigAttrib", "eglCreateWindowSurface", "eglCreatePbufferSurface", "eglDestroySurface", "eglQuerySurface",
    "eglBindAPI", "eglQueryAPI", "eglWaitClient", "eglReleaseThread", "eglSurfaceAttrib", "eglBindTexImage",
    "eglReleaseTexImage", "eglSwapInterval", "eglCreateContext", "eglDestroyContext", "eglMakeCurrent",
    "eglGetCurrentContext", "eglGetCurrentSurface", "eglGetCurrentDisplay", "eglQueryContext", "eglWaitGL", "eglWaitNative",
    "eglSwapBuffers", "eglPresentationTimeANDROID"
};
static void *g_e14[E14_COUNT];

/* The native EGL's function, or NULL where this EGL has none (said once). */
static void *e14(int id)
{
    void *f = g_e14[id];
    if (f == NOT_THERE) return NULL;
    if (f) return f;
    f = mg_egl_host(k_e14_names[id]);
    if (!f) mg_note_once("java: this EGL has no %s: EGL14's calls of it fail", k_e14_names[id]);
    g_e14[id] = f ? f : NOT_THERE;
    return f;
}

/* EGL_BAD_NATIVE_WINDOW and the like said by this layer itself, for the next eglGetError of the thread's; else the native EGL's. */
static MG_THREAD_LOCAL i32 t_e14_error;
enum { EGL_BAD_NATIVE_WINDOW = 0x300B };

static void *e14_handle(mg_jcall *c, int k) { return (void *)(mg_addr)c->args[k].j; }
static i64 e14_j(void *p) { return (i64)(mg_addr)p; }
/* An int[] argument's elements (the Java side has made it the attribute list from its offset on), or NULL for null. */
static EGLint *e14_ints(mg_jcall *c, int k) { mg_jobj *a = c->args[k].l; return a ? (EGLint *)a->u.arr.data : NULL; }
static i32 e14_length(mg_jcall *c, int k) { mg_jobj *a = c->args[k].l; return a ? mg_dvm_array_length(a) : 0; }

N(E14_getError)
{
    EGLint (*f)(void) = (EGLint(*)(void))e14(E14_GET_ERROR);
    if (t_e14_error) {
        c->ret.i = t_e14_error;
        t_e14_error = 0;
        return;
    }
    c->ret.i = f ? f() : EGL_SUCCESS;
}
/* (EGL_DEFAULT_DISPLAY: the app's display, the one native code is given.) */
N(E14_getDisplay) { EGLDisplay (*f)(void *) = (EGLDisplay(*)(void *))e14(E14_GET_DISPLAY); c->ret.j = f ? e14_j(f(NULL)) : 0; }
N(E14_initialize)
{
    u32 (*f)(EGLDisplay, EGLint *, EGLint *) = (u32(*)(EGLDisplay, EGLint *, EGLint *))e14(E14_INITIALIZE);
    EGLint major = 0, minor = 0, *out = e14_ints(c, 1);
    c->ret.z = f && f(e14_handle(c, 0), &major, &minor);
    if (c->ret.z && out && e14_length(c, 1) >= 2) {
        out[0] = major;
        out[1] = minor;
    }
}
N(E14_terminate) { u32 (*f)(EGLDisplay) = (u32(*)(EGLDisplay))e14(E14_TERMINATE); c->ret.z = f && f(e14_handle(c, 0)); }
N(E14_queryString)
{
    const char *(*f)(EGLDisplay, EGLint) = (const char *(*)(EGLDisplay, EGLint))e14(E14_QUERY_STRING);
    const char *s = f ? f(e14_handle(c, 0), c->args[1].i) : NULL;
    c->ret.l = s ? mg_dvm_new_string(s) : NULL;
}
/* getConfigs(display, long[] configs or null, int size, int[1] num) and chooseConfig(display, int[] attribs, ...): the
   configurations as the native EGL's handles. */
static void configs_out(mg_jcall *c, int k, EGLConfig *got, EGLint n)
{
    mg_jobj *a = c->args[k].l;
    i64 *out = a ? (i64 *)a->u.arr.data : NULL;
    EGLint i;
    for (i = 0; out && i < n && i < mg_dvm_array_length(a); i++) out[i] = e14_j(got[i]);
}
N(E14_getConfigs)
{
    u32 (*f)(EGLDisplay, EGLConfig *, EGLint, EGLint *) = (u32(*)(EGLDisplay, EGLConfig *, EGLint, EGLint *))e14(E14_GET_CONFIGS);
    EGLint size = c->args[1].l ? c->args[2].i : 0, n = 0, *num = e14_ints(c, 3);
    EGLConfig *got = size > 0 ? (EGLConfig *)mg_alloc(sizeof(EGLConfig) * (size_t)size) : NULL;
    c->ret.z = f && f(e14_handle(c, 0), got, size, &n);
    if (c->ret.z) configs_out(c, 1, got, n);
    if (num) num[0] = n;
    free(got);
}
N(E14_chooseConfig)
{
    u32 (*f)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *) =
        (u32(*)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))e14(E14_CHOOSE_CONFIG);
    EGLint size = c->args[2].l ? c->args[3].i : 0, n = 0, *num = e14_ints(c, 4);
    EGLConfig *got = size > 0 ? (EGLConfig *)mg_alloc(sizeof(EGLConfig) * (size_t)size) : NULL;
    c->ret.z = f && f(e14_handle(c, 0), e14_ints(c, 1), got, size, &n);
    if (c->ret.z) configs_out(c, 2, got, n);
    if (num) num[0] = n;
    free(got);
}
N(E14_getConfigAttrib)
{
    u32 (*f)(EGLDisplay, EGLConfig, EGLint, EGLint *) = (u32(*)(EGLDisplay, EGLConfig, EGLint, EGLint *))e14(E14_GET_CONFIG_ATTRIB);
    EGLint v = 0, *out = e14_ints(c, 3);
    c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1), c->args[2].i, &v);
    if (c->ret.z && out) out[0] = v;
}
/* createWindowSurface(display, config, Surface surface, int[] attribs): native code's window surface on the Surface's window. */
N(E14_createWindowSurface)
{
    EGLSurface (*f)(EGLDisplay, EGLConfig, struct mg_nwindow *, const EGLint *) =
        (EGLSurface(*)(EGLDisplay, EGLConfig, struct mg_nwindow *, const EGLint *))e14(E14_CREATE_WINDOW_SURFACE);
    struct mg_nwindow *w = c->args[2].l ? mg_java_ndk_window_from_surface(c->args[2].l) : NULL;
    EGLSurface s;
    c->ret.j = 0;
    if (!w) {
        mg_note_once("java: EGL14's eglCreateWindowSurface on a Surface with no window here (neither a SurfaceView's nor a SurfaceTexture's): "
                     "EGL_BAD_NATIVE_WINDOW");
        t_e14_error = EGL_BAD_NATIVE_WINDOW;
        return;
    }
    s = f ? f(e14_handle(c, 0), e14_handle(c, 1), w, e14_ints(c, 3)) : NULL;
    /* (The EGL surface holds a reference of its own to the window.) */
    mg_nwindow_release(w);
    c->ret.j = e14_j(s);
}
N(E14_createPbufferSurface)
{
    EGLSurface (*f)(EGLDisplay, EGLConfig, const EGLint *) = (EGLSurface(*)(EGLDisplay, EGLConfig, const EGLint *))e14(E14_CREATE_PBUFFER_SURFACE);
    c->ret.j = f ? e14_j(f(e14_handle(c, 0), e14_handle(c, 1), e14_ints(c, 2))) : 0;
}
N(E14_destroySurface) { u32 (*f)(EGLDisplay, EGLSurface) = (u32(*)(EGLDisplay, EGLSurface))e14(E14_DESTROY_SURFACE); c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1)); }
N(E14_querySurface)
{
    u32 (*f)(EGLDisplay, EGLSurface, EGLint, EGLint *) = (u32(*)(EGLDisplay, EGLSurface, EGLint, EGLint *))e14(E14_QUERY_SURFACE);
    EGLint v = 0, *out = e14_ints(c, 3);
    c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1), c->args[2].i, &v);
    if (c->ret.z && out) out[0] = v;
}
N(E14_bindAPI) { u32 (*f)(u32) = (u32(*)(u32))e14(E14_BIND_API); c->ret.z = f && f((u32)c->args[0].i); }
N(E14_queryAPI) { u32 (*f)(void) = (u32(*)(void))e14(E14_QUERY_API); c->ret.i = f ? (i32)f() : 0x30A0 /* EGL_OPENGL_ES_API */; }
N(E14_waitClient) { u32 (*f)(void) = (u32(*)(void))e14(E14_WAIT_CLIENT); c->ret.z = !f || f(); }
N(E14_releaseThread) { u32 (*f)(void) = (u32(*)(void))e14(E14_RELEASE_THREAD); c->ret.z = !f || f(); }
N(E14_surfaceAttrib)
{
    u32 (*f)(EGLDisplay, EGLSurface, EGLint, EGLint) = (u32(*)(EGLDisplay, EGLSurface, EGLint, EGLint))e14(E14_SURFACE_ATTRIB);
    c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1), c->args[2].i, c->args[3].i);
}
N(E14_bindTexImage) { u32 (*f)(EGLDisplay, EGLSurface, EGLint) = (u32(*)(EGLDisplay, EGLSurface, EGLint))e14(E14_BIND_TEX_IMAGE); c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1), c->args[2].i); }
N(E14_releaseTexImage) { u32 (*f)(EGLDisplay, EGLSurface, EGLint) = (u32(*)(EGLDisplay, EGLSurface, EGLint))e14(E14_RELEASE_TEX_IMAGE); c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1), c->args[2].i); }
N(E14_swapInterval) { u32 (*f)(EGLDisplay, EGLint) = (u32(*)(EGLDisplay, EGLint))e14(E14_SWAP_INTERVAL); c->ret.z = !f || f(e14_handle(c, 0), c->args[1].i); }
N(E14_createContext)
{
    EGLContext (*f)(EGLDisplay, EGLConfig, EGLContext, const EGLint *) = (EGLContext(*)(EGLDisplay, EGLConfig, EGLContext, const EGLint *))e14(E14_CREATE_CONTEXT);
    c->ret.j = f ? e14_j(f(e14_handle(c, 0), e14_handle(c, 1), e14_handle(c, 2), e14_ints(c, 3))) : 0;
}
N(E14_destroyContext) { u32 (*f)(EGLDisplay, EGLContext) = (u32(*)(EGLDisplay, EGLContext))e14(E14_DESTROY_CONTEXT); c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1)); }
N(E14_makeCurrent)
{
    u32 (*f)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = (u32(*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext))e14(E14_MAKE_CURRENT);
    c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1), e14_handle(c, 2), e14_handle(c, 3));
}
N(E14_getCurrentContext) { EGLContext (*f)(void) = (EGLContext(*)(void))e14(E14_GET_CURRENT_CONTEXT); c->ret.j = f ? e14_j(f()) : 0; }
N(E14_getCurrentSurface) { EGLSurface (*f)(EGLint) = (EGLSurface(*)(EGLint))e14(E14_GET_CURRENT_SURFACE); c->ret.j = f ? e14_j(f(c->args[0].i)) : 0; }
N(E14_getCurrentDisplay) { EGLDisplay (*f)(void) = (EGLDisplay(*)(void))e14(E14_GET_CURRENT_DISPLAY); c->ret.j = f ? e14_j(f()) : 0; }
N(E14_queryContext)
{
    u32 (*f)(EGLDisplay, EGLContext, EGLint, EGLint *) = (u32(*)(EGLDisplay, EGLContext, EGLint, EGLint *))e14(E14_QUERY_CONTEXT);
    EGLint v = 0, *out = e14_ints(c, 3);
    c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1), c->args[2].i, &v);
    if (c->ret.z && out) out[0] = v;
}
N(E14_waitGL) { u32 (*f)(void) = (u32(*)(void))e14(E14_WAIT_GL); c->ret.z = !f || f(); }
N(E14_waitNative) { u32 (*f)(EGLint) = (u32(*)(EGLint))e14(E14_WAIT_NATIVE); c->ret.z = !f || f(c->args[0].i); }
N(E14_swapBuffers) { u32 (*f)(EGLDisplay, EGLSurface) = (u32(*)(EGLDisplay, EGLSurface))e14(E14_SWAP_BUFFERS); c->ret.z = f && f(e14_handle(c, 0), e14_handle(c, 1)); }
/* EGLExt.eglPresentationTimeANDROID: where this EGL has none, the frame is shown when it is swapped, and the call is taken. */
N(E14_presentationTime)
{
    u32 (*f)(EGLDisplay, EGLSurface, i64) = (u32(*)(EGLDisplay, EGLSurface, i64))e14(E14_PRESENTATION_TIME);
    c->ret.z = !f || f(e14_handle(c, 0), e14_handle(c, 1), c->args[2].j);
}

/* ---------------------------------------------------------------- tables */

#define G(cls, name, sig, fn) { "android/opengl/" cls, name, sig, fn }

static const mg_jhle k_natives[] = {
    { "megler/Native", "startGL", NULL, Native_startGL },
    { "megler/Native", "requestRender", NULL, Native_requestRender },
    { "megler/EGLNative", "createContext", "(IJ)J", EN_createContext },
    { "megler/EGLNative", "destroyContext", "(J)V", EN_destroyContext },
    { "megler/EGLNative", "createSurface", "(II)J", EN_createSurface },
    { "megler/EGLNative", "createWindowSurface", "(Ljava/lang/Object;II)J", EN_createWindowSurface },
    { "megler/EGLNative", "destroySurface", "(J)V", EN_destroySurface },
    { "megler/EGLNative", "makeCurrent", "(JJ)Z", EN_makeCurrent },
    { "megler/EGLNative", "error", "()I", EN_error },
    { "megler/EGLNative", "swap", "(JJIIII)Z", EN_swap },
    { "megler/EGLNative", "swapTexture", "(JI)Z", EN_swapTexture },
    { "megler/EGLNative", "pace", "(J)V", EN_pace },
    { "megler/EGLNative", "resizeSurface", "(JJII)Z", EN_resizeSurface },
    { "megler/EGLNative", "isRenderThread", "()Z", EN_isRenderThread },
    { "megler/EGLNative", "hide", "()V", EN_hide },
    { "megler/EGLNative", "place", "(Ljava/lang/Object;IIIII)V", EN_place },
    { "megler/EGLNative", "forget", "(Ljava/lang/Object;)V", EN_forget },
    { "megler/EGLNative", "glesVersion", "()I", EN_glesVersion },
    /* android.opengl.EGL14 over the native EGL (above, "EGL14"). */
    G("EGL14", "nGetError", "()I", E14_getError),
    G("EGL14", "nGetDisplay", "()J", E14_getDisplay),
    G("EGL14", "nInitialize", "(J[I)Z", E14_initialize),
    G("EGL14", "nTerminate", "(J)Z", E14_terminate),
    G("EGL14", "nQueryString", "(JI)Ljava/lang/String;", E14_queryString),
    G("EGL14", "nGetConfigs", "(J[JI[I)Z", E14_getConfigs),
    G("EGL14", "nChooseConfig", "(J[I[JI[I)Z", E14_chooseConfig),
    G("EGL14", "nGetConfigAttrib", "(JJI[I)Z", E14_getConfigAttrib),
    G("EGL14", "nCreateWindowSurface", "(JJLjava/lang/Object;[I)J", E14_createWindowSurface),
    G("EGL14", "nCreatePbufferSurface", "(JJ[I)J", E14_createPbufferSurface),
    G("EGL14", "nDestroySurface", "(JJ)Z", E14_destroySurface),
    G("EGL14", "nQuerySurface", "(JJI[I)Z", E14_querySurface),
    G("EGL14", "nBindAPI", "(I)Z", E14_bindAPI),
    G("EGL14", "nQueryAPI", "()I", E14_queryAPI),
    G("EGL14", "nWaitClient", "()Z", E14_waitClient),
    G("EGL14", "nReleaseThread", "()Z", E14_releaseThread),
    G("EGL14", "nSurfaceAttrib", "(JJII)Z", E14_surfaceAttrib),
    G("EGL14", "nBindTexImage", "(JJI)Z", E14_bindTexImage),
    G("EGL14", "nReleaseTexImage", "(JJI)Z", E14_releaseTexImage),
    G("EGL14", "nSwapInterval", "(JI)Z", E14_swapInterval),
    G("EGL14", "nCreateContext", "(JJJ[I)J", E14_createContext),
    G("EGL14", "nDestroyContext", "(JJ)Z", E14_destroyContext),
    G("EGL14", "nMakeCurrent", "(JJJJ)Z", E14_makeCurrent),
    G("EGL14", "nGetCurrentContext", "()J", E14_getCurrentContext),
    G("EGL14", "nGetCurrentSurface", "(I)J", E14_getCurrentSurface),
    G("EGL14", "nGetCurrentDisplay", "()J", E14_getCurrentDisplay),
    G("EGL14", "nQueryContext", "(JJI[I)Z", E14_queryContext),
    G("EGL14", "nWaitGL", "()Z", E14_waitGL),
    G("EGL14", "nWaitNative", "(I)Z", E14_waitNative),
    G("EGL14", "nSwapBuffers", "(JJ)Z", E14_swapBuffers),
    G("EGL14", "nPresentationTime", "(JJJ)Z", E14_presentationTime),
    /* The GLES natives that are no plain call. */
    G("GLES10", "_nativeClassInit", "()V", gl_nothing),
    G("GLES10Ext", "_nativeClassInit", "()V", gl_nothing),
    G("GLES11", "_nativeClassInit", "()V", gl_nothing),
    G("GLES11Ext", "_nativeClassInit", "()V", gl_nothing),
    G("GLES30", "_nativeClassInit", "()V", gl_nothing),
    G("GLES31", "_nativeClassInit", "()V", gl_nothing),
    G("GLES32", "_nativeClassInit", "()V", gl_nothing),
    G("GLES10", "glGetString", "(I)Ljava/lang/String;", gl_GetString),
    G("GLES20", "glGetString", "(I)Ljava/lang/String;", gl_GetString),
    G("GLES20", "glShaderSource", "(ILjava/lang/String;)V", gl_ShaderSource),
    G("GLES20", "glGetProgramInfoLog", "(I)Ljava/lang/String;", gl_GetProgramInfoLog),
    G("GLES20", "glGetShaderInfoLog", "(I)Ljava/lang/String;", gl_GetShaderInfoLog),
    G("GLES20", "glGetShaderSource", "(I)Ljava/lang/String;", gl_GetShaderSource),
    G("GLES20", "glGetActiveAttrib", "(II[II[II)Ljava/lang/String;", gl_GetActiveAttrib_a),
    G("GLES20", "glGetActiveAttrib", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", gl_GetActiveAttrib_b),
    G("GLES20", "glGetActiveUniform", "(II[II[II)Ljava/lang/String;", gl_GetActiveUniform_a),
    G("GLES20", "glGetActiveUniform", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", gl_GetActiveUniform_b),
    G("GLES30", "glGetActiveUniformBlockName", "(II)Ljava/lang/String;", gl_GetActiveUniformBlockName_s),
    G("GLES30", "glGetActiveUniformBlockName", "(IILjava/nio/Buffer;Ljava/nio/Buffer;)V", gl_GetActiveUniformBlockName_b),
    G("GLES30", "glGetBufferPointerv", "(II)Ljava/nio/Buffer;", gl_GetBufferPointerv),
    G("GLES30", "glGetStringi", "(II)Ljava/lang/String;", gl_GetStringi),
    G("GLES30", "glGetTransformFeedbackVarying", "(IILjava/nio/IntBuffer;Ljava/nio/IntBuffer;)Ljava/lang/String;", gl_GetTransformFeedbackVarying_b),
    G("GLES30", "glGetTransformFeedbackVarying", "(II[II[II)Ljava/lang/String;", gl_GetTransformFeedbackVarying_a),
    G("GLES30", "glGetTransformFeedbackVarying", "(IIILjava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;B)V", gl_GetTransformFeedbackVarying_byte),
    G("GLES30", "glGetUniformIndices", "(I[Ljava/lang/String;Ljava/nio/IntBuffer;)V", gl_GetUniformIndices_b),
    G("GLES30", "glGetUniformIndices", "(I[Ljava/lang/String;[II)V", gl_GetUniformIndices_a),
    G("GLES30", "glMapBufferRange", "(IIII)Ljava/nio/Buffer;", gl_MapBufferRange),
    G("GLES30", "glTransformFeedbackVaryings", "(I[Ljava/lang/String;I)V", gl_TransformFeedbackVaryings),
    G("GLES31", "glCreateShaderProgramv", "(I[Ljava/lang/String;)I", gl_CreateShaderProgramv),
    G("GLES31", "glGetProgramPipelineInfoLog", "(I)Ljava/lang/String;", gl_GetProgramPipelineInfoLog),
    G("GLES31", "glGetProgramResourceName", "(III)Ljava/lang/String;", gl_GetProgramResourceName),
    G("GLES32", "glDebugMessageCallback", "(Landroid/opengl/GLES32$DebugProc;)V", gl_not_yet),
    G("GLES32", "glGetDebugMessageLog", "(ILjava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/ByteBuffer;)I",
      gl_GetDebugMessageLog_b),
    G("GLES32", "glGetDebugMessageLog", "(ILjava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;Ljava/nio/IntBuffer;)[Ljava/lang/String;", gl_not_yet),
    G("GLES32", "glGetDebugMessageLog", "(I[II[II[II[II)[Ljava/lang/String;", gl_not_yet),
    G("GLES32", "glGetObjectLabel", "(II)Ljava/lang/String;", gl_not_yet),
    G("GLES32", "glGetObjectPtrLabel", "(J)Ljava/lang/String;", gl_not_yet),
    G("GLES32", "glGetPointerv", "(I)J", gl_not_yet),
    G("GLES32", "glObjectPtrLabel", "(JLjava/lang/String;)V", gl_not_yet),
    { NULL, NULL, NULL, NULL },
};

const mg_jhle *mg_java_gl_natives(void) { return k_natives; }
