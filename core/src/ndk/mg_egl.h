/*
 * EGL and OpenGL ES for guest code, over ANGLE.
 *
 * Android's EGL and GLES are C APIs like any other and ANGLE implements them
 * over Direct3D 11, so most calls go straight through: a guest import of
 * glDrawArrays is bound to ANGLE's glDrawArrays. What this layer adds:
 *
 *   - the display is made as an ANGLE/Direct3D 11 display, whatever the guest
 *     asked for, falling back to what a feature-level-9_3 phone needs;
 *   - the guest's window is an ANativeWindow, and its window surface is a
 *     pbuffer over a texture the shell provides. eglSwapBuffers hands the
 *     finished frame to the shell, which owns the swap chain (megler.h). On a
 *     SurfaceView's window (ANativeWindow_fromSurface in a Java app) the
 *     surface is the window's own, composed under the app's views
 *     (drivers/mg_java_ndk.c, mg_java_gl.c), and the app's EGLSurface stands
 *     for whichever pbuffer the window has at the time;
 *   - on 32-bit ARM every GLES function that takes a float gets an adapter: the
 *     guest passes floats in integer registers, ANGLE expects them in VFP
 *     registers;
 *   - on x86_64 and x86 (desktop Windows) every function of EGL's and GLES's
 *     does: ANGLE's are of Windows' calling convention, the guest's and the
 *     core's of Android's (mg_gl_adapters.c).
 */
#ifndef MG_EGL_H
#define MG_EGL_H

#include "../mg_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Whether ANGLE's functions are given as adapters between two calling conventions (mg_gl_adapters.c, made by
 * tools/gl-adapters.py from the NDK's headers and ANGLE's): desktop Windows on x86_64 and x86, where ANGLE's are Windows'
 * (MG_GLAPI) and what calls them, guest code and the core alike, is of Android's ABI.
 */
#if defined(MG_CORE_ELF) && (MG_ARCH_X86_64 || MG_ARCH_X86)
#define MG_GL_ADAPTERS 1
#else
#define MG_GL_ADAPTERS 0
#endif
/*
 * The adapter for ANGLE's function `host` of that name, which it calls from then on; NULL for no function, and for a name
 * neither the NDK's headers nor ANGLE's declare (there is no adapter for it).
 */
void *mg_gl_adapter(const char *name, void *host);
/* How many bytes that function's arguments take on x86's stack, -1 for a name with no adapter (the tests' stand-in for ANGLE). */
int mg_gl_adapter_arg_bytes(const char *name);

/* The address to bind a guest import of an EGL or GLES function to (an adapter, or ANGLE's own), or NULL. Loads ANGLE on first use. */
void *mg_egl_resolve(const char *name);
/* Whether a name is one this module answers for, without loading anything (for reports). */
bool mg_egl_is_gl_name(const char *name);
/*
 * The same EGL and OpenGL ES for the core's own callers (an app's Java, drivers/mg_java_gl.c): what a guest is bound to,
 * except that on 32-bit ARM a GLES function with floats among its parameters is ANGLE's own, not its adapter. A caller
 * compiled for that host passes floats where the host's convention puts them, which is what ANGLE takes; the adapters are
 * for guest code, which passes them in integer registers. On x86_64 and x86 the core's convention is the guest's, and it
 * gets the adapters guests get (mg_gl_adapters.c). The texture policy (mg_gltex.c) is the same for both. No tracing thunk
 * ("trace-gl"): those are for guest calls. NULL when there is no such function.
 */
void *mg_egl_host(const char *name);
#if !MG_MOBILE_GRAPHICS
typedef struct mg_egl_native_fences {
    void *(*create)(void *display, u32 type, const i32 *attribs);
    i32 (*wait)(void *display, void *sync, i32 flags, u64 timeout);
    u32 (*destroy)(void *display, void *sync);
} mg_egl_native_fences;
/* Internal handoff between rendering contexts must use driver fences. */
bool mg_egl_get_native_fences(void *display, mg_egl_native_fences *fences);
#endif

/*
 * Where EGL and GLES come from. By default ANGLE's two DLLs in the package;
 * tests give a function that returns their own stand-ins. NULL from it means
 * "no such function".
 */
void mg_egl_set_provider(void *(*resolve)(const char *name));
/*
 * For the tests: a display made as the app's is made (mg_egl.c, make_display: its attempts, WARP's on a graphics processor
 * below 9_3 among them), apart from the app's own and anew at each call; which attempt made it, in `how`. False when none.
 */
bool mg_egl_display_try(char *how, size_t size);
/*
 * Which OpenGL ES the process is to draw with (megler_run_config.gles): "mesa", Mesa's freedreno where it can be had -- its
 * DLLs in the package, an Adreno, its display initialized -- else, and for anything else, ANGLE; the log says in one line why
 * Mesa was not taken. Before the first use of EGL; a later choice that differs is said and ignored.
 */
void mg_egl_choose(const char *gles);
/* Whether a graphics processor named so by Windows (DXGI's description) and of that PCI vendor id is an Adreno, which Mesa's freedreno drives. */
bool mg_egl_gpu_is_adreno(const char *name, u32 vendor);
/* Whether the process's OpenGL ES is Mesa's freedreno rather than ANGLE: a NativeActivity's frames are read back, not shared. */
bool mg_egl_is_mesa(void);
/*
 * Mesa's shader cache in `dir` (the data folder's mesa-cache) kept under `limit` bytes: its files, and its folders' one
 * level down, all removed where they add up to more. LV's kind of cache (Mesa patch 0037) never evicts an entry.
 */
void mg_egl_mesa_cache_bound(const char *dir, u64 limit);
/*
 * What the D3DKMT core's bring-up journal of a GPU it was never verified on (fdkmt-steps.txt, `n` bytes of `text`) says of
 * the start that wrote it: 0 it ended well ("ok: ..." or "closed: ..."), 1 it never ended -- the app or the whole phone
 * stopped while the GPU was being brought up -- or 2 it failed ("failed: ..."), which mesa_load then refuses Mesa for. Its
 * last line's words in `last`, its lines in *lines (either may be NULL).
 */
int mg_egl_mesa_journal_verdict(const char *text, size_t n, char *last, size_t size, unsigned *lines);
/* megler_gles: "mesa" or "angle", which the process draws with; NULL before EGL is first used. */
const char *mg_egl_gles(void);

/*
 * A pbuffer's DXGI keyed mutex, which ANGLE shares its pbuffers' textures with (NULL when it has none), and that mutex acquired
 * or released by ANGLE's device. Every pbuffer made through this layer is acquired when it is made (Direct3D drops what a
 * device does with such a texture without it); mg_java_gl.c lets go of one while the shell copies a frame out of it.
 */
void *mg_egl_surface_mutex(void *display, void *surface);
bool mg_egl_keyed_mutex(void *mutex, bool acquire);
#if MG_MOBILE_GRAPHICS
/*
 * The mutex of the pbuffer the calling thread draws into taken back after the shell's copy, the thread's context current
 * on it: acquired, and ANGLE made to bind the context's framebuffer to its device again (Direct3D unbound the texture when
 * the mutex was let go of). False: the mutex was not had.
 */
#else
/*
 * The mutex of the pbuffer the calling thread draws into taken back after the shell's copy, the thread's context current
 * on it: acquired, and ANGLE made to bind the context's framebuffer to its device again (Direct3D unbound the texture when
 * the mutex was let go of). False: acquiring the mutex or restoring the binding failed.
 */
#endif
bool mg_egl_keyed_mutex_back(void *mutex);

/*
 * Around a wait inside a call of EGL's that makes no call of EGL or OpenGL ES itself -- a swap's pacing, the shell taking
 * its frame -- the display's turn the calling thread holds (mg_egl.c, "turns") is let go of, so that the display's other
 * threads draw meanwhile; resumed, it is taken again, the thread's context made current again when another thread's was
 * since. What pause returns is resume's; NULL (nothing let go of) where no turn is held.
 */
void *mg_egl_turn_pause(void);
void mg_egl_turn_resume(void *paused);

/*
 * The display eglGetDisplay gives code in the library of that name: the app's, the WebView's Chromium (libwebviewchromium.so)
 * included -- its threads' and the app's contexts take turns -- but with the flag webview-own-display (or
 * mg_egl_webview_own_display(true), for a test), when Chromium's gets a display of its own, with a Direct3D device of its
 * own. And that display itself, made on first use; NULL when ANGLE cannot make one apart from the app's.
 */
void *mg_egl_display_for_library(const char *name);
void *mg_egl_webview_display(void);
void mg_egl_webview_own_display(bool on);

/*
 * A lost device under the app's OpenGL ES (mg_egl.c, "a lost device"): Mesa's freedreno has one D3DKMT device a process, and
 * once the kernel has reset it (the GPU hung, a fault) every submit into it is refused and keeps what it used for good.
 *   mg_egl_mesa_said    a line Mesa wrote on its standard error (mg_host_stderr_watch): the D3DKMT core's "device lost"
 *                       line, a submit it says the kernel refused with the device gone, or Mesa's own refused submits, told
 *                       here as they come; the device is found lost by them, said once in the log, and the app is ended a
 *                       while later (mg_egl_lost_grace_ns) unless it has ended itself.
 *   mg_egl_lost         the status that told of it (an NTSTATUS, or 1), 0 while nothing is lost.
 *   mg_egl_lost_take_current  the calling thread's context let go of for it: its calls go nowhere from then on, so nothing
 *                       more is submitted. False where it had none.
 *   mg_egl_lost_refused a call of the app's refused for it (`what`, for the log): counted, said now and then.
 * mg_egl_set_provider forgets a loss (the tests).
 */
void mg_egl_mesa_said(const char *line);
/* What Mesa's core calls for a reserve of addresses when an allocation of its found no room (mg_egl.c; fd_kmt.c). */
int mg_egl_mesa_reserve_for(unsigned long long bytes);
u32 mg_egl_lost(void);
#if !MG_MOBILE_GRAPHICS
/* EGL attribute for requesting reset notification from the selected Mesa D3D12 implementation, or 0. */
i32 mg_egl_mesa_reset_strategy_attribute(void *display);

/* Temporarily use the current draw surface for reading. Returns 0 or an EGL error. */
typedef struct mg_egl_readback_surface {
    void *ctx, *read;
} mg_egl_readback_surface;
i32 mg_egl_readback_surface_begin(void *display, void *draw, mg_egl_readback_surface *saved);
i32 mg_egl_readback_surface_end(void *display, void *draw, const mg_egl_readback_surface *saved);

/* Check for a reset reported by the current Mesa D3D12 context, when it supports reset notification. */
void mg_egl_poll_mesa_reset(void);
#endif

bool mg_egl_es2_pack_buffers(const char *extensions);
/* With the read framebuffer selected, whether its implementation-defined format is byte BGRA. */
bool mg_egl_readback_bgra(bool es2, const char *extensions, void (*get)(u32, i32 *));

/* Capabilities are fixed per context. Pixel store state can change every frame. */
typedef struct mg_egl_pack_caps {
    bool subimage, buffers, invert_mesa, reverse_angle;
} mg_egl_pack_caps;
mg_egl_pack_caps mg_egl_pack_capabilities(bool es3, const char *extensions);

typedef struct mg_egl_readback_pack {
    i32 alignment, row_length, skip_rows, skip_pixels, buffer;
    i32 invert_mesa, reverse_angle;
} mg_egl_readback_pack;
/* Save the app's pixel pack state and select contiguous, bottom-first CPU output.
 * Call finish after reading. A failed begin leaves the state as it was. */
bool mg_egl_readback_pack_begin(mg_egl_readback_pack *saved, mg_egl_pack_caps caps,
                                void (*get)(u32, i32 *), void (*store)(u32, i32), void (*bind)(u32, u32));
void mg_egl_readback_pack_finish(const mg_egl_readback_pack *saved, void (*store)(u32, i32), void (*bind)(u32, u32));
bool mg_egl_lost_take_current(void);
void mg_egl_lost_refused(const char *what);
extern u64 mg_egl_lost_grace_ns;

/* What ANGLE gives on this device -- display, Direct3D feature level, GL version and limits -- a line at a time. */
/* Why ANGLE's Direct3D device is gone (an HRESULT), or 0 while it is there or there is none. */
u32 mg_egl_device_removed(void);
#ifdef MG_WP81
/* Producer queries must use the same display serialization as GL calls. */
void *mg_egl_phone_device(void *display);
bool mg_egl_phone_fence(void *producer, void **current, void *previous);
#endif
/* ANGLE's device removed, as an app's swap tells it: EGL_CONTEXT_LOST (said once); false on Mesa, which mg_egl_lost tells. */
bool mg_egl_angle_lost(void);
/* Tests: ANGLE's device taken as removed for `reason` (0: as the device says). */
void mg_egl_set_device_removed(u32 reason);
/* The graphics memory ANGLE's device (the app's display) has used, and its budget, in MB; false while there is no device. */
bool mg_egl_gpu_memory(u32 *used_mb, u32 *budget_mb);
/* What the app's OpenGL objects take, as ANGLE estimates it (EGL_ANGLE_memory_usage_report): its buffers, textures and
   renderbuffers, of every share group of the app's contexts, in MB; false where ANGLE cannot say or there is no context. */
bool mg_egl_objects_memory(u32 *mb);
void mg_egl_probe(void (*line)(const char *fmt, ...));
/* The name a call of OpenGL ES 3.2's `name` goes to ANGLE under: its extension's (glDrawElementsBaseVertexEXT), which ANGLE
 * takes in a context of 3.0 or 3.1, where it refuses 3.2's own; `name` itself otherwise, and on Mesa. */
const char *mg_egl_as_angle_has_it(const char *name);
/* The flags dump-shaders, trace-draws and trace-textures (its lines of sampler and texture parameters) read again at the next
 * function resolved that they wrap (the tests, which set them and take them away). */
void mg_egl_dump_shaders_again(void);
/* A vertex shader's textureLod calls as nearest texel fetches (the flag vtf-fetch); NULL where there is none. The caller frees. */
char *mg_egl_vtf_fetch(const char *src);
/*
 * With an OpenGL ES 3 context current: 16-bit textures (RGBA4444, RGB565, RGBA5551) and a shadow map's depth array
 * (sampler2DArrayShadow) drawn and read back, a line for each to `say`, "right" or "WRONG"; the number wrong, -1 where
 * nothing could be drawn. The probe runs it (gles-sample-*, gles-shadow-array-*).
 */
int mg_egl_draw_checks(void (*say)(void *user, const char *line), void *user);
/*
 * ANGLE's blob cache on the app's display (EGL_ANDROID_blob_cache, the data folder's angle-cache: its linked programs and,
 * with cacheCompiledShader, its translated shaders) so far in this process: entries handed back to ANGLE, asked for and
 * not there, kept. For the tests (core/tests/mg_angle_windows.c, gl3_shader_cache).
 */
void mg_egl_blob_counts(int *found, int *missed, int *kept);
/*
 * With an OpenGL ES 3 context current: the pieces of Subway Surfers' reflective shader that hung the HP Elite x3's Adreno under
 * ANGLE (a samplerCube read with a long reflection, the bent world, the cube's formats as ANGLE is given them), drawn one at a
 * time, a line before each and after it; the number drawn, -1 where the device was lost (the line before says which). The
 * probe runs it under the flag probe-cube (gles-cube-*); probe-cube-skip-<name> leaves one out.
 */
int mg_egl_cube_checks(void (*say)(void *user, const char *line), void *user);

/*
 * A picture for an "external" texture of the app's (a SurfaceTexture's): on
 * the app's drawing thread, with its context current. The picture goes into
 * an ordinary texture of this layer's, and the app's texture is made an EGL
 * image of that one (the first time, and whenever the size changes). `helper`,
 * `image` and the sizes are the caller's to keep between calls, zero at first.
 * What the app had bound is as it was afterwards.
 */
bool mg_egl_external_upload(u32 external, u32 *helper, void **image, int *helper_w, int *helper_h, const u8 *rgba, int w, int h);
/*
 * The same, and flushed: for a texture another context of the share group draws from (WebRTC's renderer draws what its
 * SurfaceTextureHelper's thread latched). And what a caller keeps for it let go: the texture deleted and the image destroyed,
 * with the context they were made in current, as Android's SurfaceTexture.detachFromGLContext asks it to be.
 */
bool mg_egl_external_upload_flushed(u32 external, u32 *helper, void **image, int *helper_w, int *helper_h, const u8 *rgba, int w, int h);
void mg_egl_external_forget(u32 *helper, void **image);

/*
 * Hardware buffers' textures (ndk/mg_ahb.c): an EGL image of a buffer's texture, made with the buffer's pixels the first
 * time (NULL when none can be); the texture read back into the buffer's pixels; the pixels uploaded to it; the texture
 * deleted. Each on a thread of this layer's that keeps a context of its own current.
 */
struct mg_ahb;
void *mg_egl_ahb_image(struct mg_ahb *b, void *display);
bool mg_egl_ahb_read(struct mg_ahb *b);
bool mg_egl_ahb_upload(struct mg_ahb *b);
void mg_egl_ahb_forget(struct mg_ahb *b);
/* For the tests: the EGL images of buffers the app has made and not destroyed, each holding its buffer (mg_ahb_hold). */
int mg_egl_buffer_images(void);

/*
 * Surface control's layers (ndk/mg_ndk.c), the lowest first, drawn on the graphics processor into a pbuffer of width x height
 * of the layer's own on the app's display -- its texture shared with a keyed mutex, as a window surface's is -- cleared to
 * opaque black first, each buffer's texture drawn opaque into its place, rows top first in the buffers and the places, the
 * pbuffer's rows bottom first as OpenGL has them. In the hardware buffers' thread's context (above), which has the pbuffer
 * current while `hand` is called with the display and the pbuffer (fresh: made anew for this frame, its shared handle not
 * asked for yet), to hand the frame on as a window surface's is handed (mg_java_gl_share_frame); what hand says is said.
 * False, and nothing drawn, where a buffer has no texture on the app's display (one never made an EGL image of, or the
 * WebView's), on Mesa, or where no such pbuffer can be made. `target` is the caller's, zero at first, and kept between
 * frames: the pbuffer, made again at another size; mg_egl_ahb_compose_end lets go of it.
 */
struct mg_nwindow_layer;
typedef struct mg_egl_compose_target {
    void *pbuffer;
    int width, height;
} mg_egl_compose_target;
bool mg_egl_ahb_compose(mg_egl_compose_target *target, int width, int height, const struct mg_nwindow_layer *layers, int n,
                        bool (*hand)(void *display, void *pbuffer, bool fresh, void *user), void *user);
void mg_egl_ahb_compose_end(mg_egl_compose_target *target);

/*
 * The textures EGL images are made of, kept for an image when the app deletes one while it lives, as Android's drivers keep
 * them, where ANGLE would copy it for the image -- which a block-compressed one cannot be, nor any where Direct3D has no
 * room for the copy (mg_egl.c, "images of textures ANGLE cannot copy"). mg_egl_sources_kept: whether there is any.
 * mg_egl_sources_deleting, for mg_gltex.c's glDeleteTextures, with the app's context current: of the `n` names, those that
 * are such an image's texture are kept until it is destroyed, and the others go into `out` -- how many, which are deleted
 * now. mg_egl_sources_count, for the tests: the images kept, and in `later` the textures whose images are gone that wait for
 * a context of their own to be deleted in. mg_egl_contexts_held, for the tests: the contexts the app has destroyed that
 * are kept until the images of their textures are.
 */
bool mg_egl_sources_kept(void);
i32 mg_egl_sources_deleting(i32 n, const u32 *names, u32 *out);
int mg_egl_sources_count(int *later);
int mg_egl_contexts_held(void);
/* mg_gltex.c: whether it gives ANGLE a texture's levels block-compressed (kept as DXT5 or BC1, or ETC sent so), by its name. */
bool mg_gltex_block_compressed(u32 name);
/* Materialize deferred 2D storage before an EGL image reads it, only in the current texture share group. */
bool mg_gltex_prepare_image(u32 group, u32 name);

/* mg_gltex.c: the wrapper a texture-making function goes through (or `host` itself for any other), and what has been asked for so far. */
void *mg_gltex_wrap(const char *name, void *host);
void mg_gltex_report(char *out, size_t size);
/* The app's last allocations of graphics memory (textures, renderbuffers, buffers of 1 MB or more), the newest first: said with a GL_OUT_OF_MEMORY. */
void mg_gltex_recent(char *out, size_t size);
/* What the app's textures held now come to as ANGLE keeps them (the levels made, less the textures deleted). */
u64 mg_gltex_held_bytes(void);
/* mg_gltex.c: context `ctx` (NULL: none) is current on the calling thread now, its textures share group `group` (mg_egl.c's
   live contexts; 0 where it is not followed): the texture policy's tables by name are that group's. */
void mg_gltex_made_current(void *ctx, u32 group);
/* mg_gltex.c: the last context of share group `group` is gone: its tables are free for another group. */
void mg_gltex_group_gone(u32 group);
/* Where mg_gltex.c finds the OpenGL functions it calls for itself (ANGLE's own, by name); whether it has found them (none yet, or reset since). */
void mg_gltex_set_host(void *(*resolve)(const char *name));
bool mg_gltex_hosted(void);
/* Another OpenGL from now on (mg_egl_set_provider): its functions found at the next name resolved, what it has asked again. */
void mg_gltex_forget_host(void);
/* RGBA8 pixels (rows `stride` bytes apart) to DXT5 blocks; a width or height that is not a multiple of four is padded with its edge. */
/* For the tests: the process taken to be short of addresses (1) or not (0) whatever the host says; -1, as the host says. */
void mg_gltex_short_of_addresses(int forced);
/* The flag trace-textures read again at the next texture made (the tests, which set it and take it away). */
void mg_gltex_trace_flag_again(void);
size_t mg_gltex_dxt5_size(u32 w, u32 h);
/* One slice of ASTC (internal 0x93B0-0x93DD) or ETC1 (0x8D64) packed as DXT5, or BC1, a strip at a time (no RGBA8 of the
 * whole level); *opaque whether every pixel was. False where there was no memory for a strip. */
bool mg_gltex_dec_packed(u32 internal, const u8 *in, u32 w, u32 h, u8 *out, bool bc1, bool *opaque);
void mg_gltex_dxt5(const u8 *rgba, u32 w, u32 h, size_t stride, u8 *out);
/* An RGBA8 ETC2 EAC block (sixteen bytes) decoded into sixteen pixels, rows of four, top first; and `blocks` of them packed again as as many DXT5 blocks. */
void mg_gltex_etc2_eac_decode(const u8 block[16], u8 px[16][4]);
void mg_gltex_etc2_eac_to_dxt5(const u8 *in, size_t blocks, u8 *out);
/* RGBA8 pixels to BC1 blocks (opaque, four colours), as mg_gltex_dxt5 does DXT5. */
void mg_gltex_bc1(const u8 *rgba, u32 w, u32 h, size_t stride, u8 *out);
/*
 * For the tests: a slice of ASTC or ETC1 blocks decoded and packed as BC1 or DXT5 a band of rows at a time, as every upload
 * that goes to ANGLE block-compressed is (mg_gltex_dec_packed); false where there was no room for a band.
 */
bool mg_gltex_banded_test(u32 internal, bool bc1, const u8 *in, u32 w, u32 h, u8 *out);
/* One block of an ETC format (ETC1, ETC2 RGB8, its punch-through kind, RGBA8 EAC, and their sRGB twins) decoded; false for another format. */
bool mg_gltex_etc_decode(u32 format, const u8 *block, u8 px[16][4]);
/*
 * A level of an ETC format, w x h, at half its size (max(1, w/2) x max(1, h/2)): decoded, each 2x2 pixels averaged, packed
 * again as DXT5 (the formats with alpha) or BC1; the bytes written (mg_gltex_etc_halved_size), 0 when it cannot be done.
 */
size_t mg_gltex_etc_halved_size(u32 format, u32 w, u32 h);
size_t mg_gltex_etc_halve(u32 format, const u8 *in, u32 w, u32 h, u8 *out);
/* ETC to this OpenGL as the app gave it, at its own size (1), not (0), or as the process's OpenGL is: Mesa's samples it itself (-1; tests). */
void mg_gltex_set_etc_native(int on);
/* Back to nothing known (tests): the functions it calls, the formats this OpenGL has, what was counted, the textures held, this thread's bindings. */
void mg_gltex_reset(void);
/*
 * The extensions an app is told: `host`'s, and GL_KHR_texture_compression_astc_ldr where ASTC is decoded here (mg_gltex.c:
 * this OpenGL has none, and the flag no-astc is not set). A string kept for good; `host` itself where nothing is added.
 */
const u8 *mg_gltex_extensions(const u8 *host);

/*
 * mg_astc.c: ASTC's LDR profile. One block (sixteen bytes) of a bw x bh footprint decoded into RGBA8, rows of bw pixels, top
 * first (`srgb` for the sRGB formats' endpoints); false where it is an error block of the profile, decoded as magenta.
 */
bool mg_astc_block(const u8 block[16], u32 bw, u32 bh, bool srgb, u8 *rgba);
/* The footprint of an ASTC format (GL_COMPRESSED_RGBA_ASTC_4x4_KHR to 12x12, 0x93B0 to 0x93BD, and their sRGB twins, 0x93D0 to 0x93DD); false for another. */
bool mg_astc_footprint(u32 internal, u32 *bw, u32 *bh);
/* The bytes of a w x h level of an ASTC format (0 for another format). */
size_t mg_astc_size(u32 internal, u32 w, u32 h);
/* A w x h level of an ASTC format decoded into RGBA8 rows `stride` bytes apart; false where any of its blocks was an error block. */
bool mg_astc_image(u32 internal, const u8 *data, u32 w, u32 h, u8 *rgba, size_t stride);
/*
 * For the tests: five trits from the eight bits of a group of an integer sequence, three quints from seven; and a value of
 * a range of `levels` unquantized as a weight (0 to 64) or a colour (0 to 255), 0xFFFFFFFF for a range ASTC has not.
 */
void mg_astc_unpack_trits(u32 t, u32 out[5]);
void mg_astc_unpack_quints(u32 q, u32 out[3]);
u32 mg_astc_unquant(bool weight, u32 levels, u32 v);

#ifdef __cplusplus
}
#endif

#endif
