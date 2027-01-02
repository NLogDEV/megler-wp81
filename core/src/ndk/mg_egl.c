#include "mg_egl.h"

#include <stdio.h>

#include "../bionic/mg_bionic.h"
#include "../bionic/mg_fd.h"
#include "../mg_core.h"
#include "../host/mg_host.h"
#include "../ld/mg_ld.h"
#include "../run/mg_run.h"
#include "mg_ahb.h"
#include "mg_gpuname.h"
#include "mg_ndk.h"
#include "zlib.h"

/* Where the function this is written in returns to: called by a guest, an address in the guest's code. */
#if defined(_MSC_VER)
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
#define CALLER() _ReturnAddress()
#else
#define CALLER() MG_HOST_CALLER()
#endif

/* ------------------------------------------------------------- the source */

static void *(*g_provider)(const char *name);
static void *g_lib_egl, *g_lib_gles;
static bool g_angle_tried;
static mg_lock g_egl_lock = MG_LOCK_INIT;      /* the display */
static mg_lock g_angle_lock = MG_LOCK_INIT;    /* loading ANGLE: taken while the display's lock is held */
/*
 * Which OpenGL ES the process draws with (megler_run_config.gles, mg_egl_choose): ANGLE, libEGL.dll and libGLESv2.dll at the
 * package's root, or Mesa's freedreno, asked for and loaded (mesa_load). One of them, once: a process cannot have both,
 * the guest's OpenGL ES being bound to one library's functions for the whole process.
 */
static bool g_mesa_asked, g_mesa_loaded;
#if !MG_MOBILE_GRAPHICS
static bool g_mesa_d3d12;
#endif
/* Whether this EGL makes contexts without a configuration (EGL_KHR_no_config_context; g_eglCreateContext): -1, not asked yet. */
static int g_no_config = -1;

/* ANGLE's glGetString, under the layer's own (w_get_string); looked up again after this changes. */
static const u8 *(*h_get_string)(u32 name);
static void kept_forget(void);
static void reset_status_forget(void);
static void lost_forget(void);

void mg_egl_set_provider(void *(*resolve)(const char *name))
{
    g_provider = resolve;
    g_no_config = -1;
    h_get_string = NULL;
    kept_forget();
    reset_status_forget();
    /* (And the texture policy's: the functions it calls are the new OpenGL's, found again at the next name resolved.) */
    mg_gltex_forget_host();
    lost_forget();
}

/* On x86_64 and x86 ANGLE's function is given as its adapter (mg_gl_adapters.c), of the core's convention, which is the guest's. */
#if MG_GL_ADAPTERS
#define ADAPTED(name, p) mg_gl_adapter(name, p)
#else
#define ADAPTED(name, p) (p)
#endif

void mg_egl_choose(const char *gles)
{
#if MG_MOBILE_GRAPHICS
    const bool mesa = gles && !strcmp(gles, "mesa");
    mg_lock_acquire(&g_angle_lock);
    if (!g_angle_tried) g_mesa_asked = mesa;
    else if (mesa != g_mesa_loaded)
        mg_warn("egl: %s asked for once OpenGL ES was loaded: this process keeps %s", mesa ? "Mesa's freedreno" : "ANGLE",
                g_mesa_loaded ? "Mesa's freedreno" : "ANGLE");
#else
    const bool d3d12 = gles && !strcmp(gles, "mesa-d3d12");
    const bool mesa = d3d12 || (gles && !strcmp(gles, "mesa"));
    mg_lock_acquire(&g_angle_lock);
    if (!g_angle_tried) {
        g_mesa_asked = mesa;
        g_mesa_d3d12 = d3d12;
    } else if (mesa != g_mesa_loaded || (mesa && d3d12 != g_mesa_d3d12)) {
        mg_warn("egl: %s requested after OpenGL ES was loaded: this process keeps %s",
                d3d12 ? "Mesa D3D12" : mesa ? "Mesa freedreno" : "ANGLE",
                !g_mesa_loaded ? "ANGLE" : g_mesa_d3d12 ? "Mesa D3D12" : "Mesa freedreno");
    }
#endif
    mg_lock_release(&g_angle_lock);
}

bool mg_egl_gpu_is_adreno(const char *name, u32 vendor)
{
    /* (Qualcomm's PCI vendor id, which Windows gives a Snapdragon's graphics processor: "QC".) */
    return vendor == 0x5143 || (name && strstr(name, "Adreno") != NULL);
}

/* A flag mesa-env-<NAME>=<value>: the variable set in the process's environment, for Mesa's DLLs about to load. */
static void mesa_env(const char *rest, void *user)
{
    char name[96];
    const char *eq = strchr(rest, '=');
    size_t n = eq ? (size_t)(eq - rest) : 0;
    (void)user;
    if (!n || n >= sizeof(name)) {
        mg_warn("egl: the flag mesa-env-%s says no variable: its name is mesa-env-<NAME>=<value>", rest);
        return;
    }
    memcpy(name, rest, n);
    name[n] = 0;
    if (mg_host_setenv(name, eq + 1)) mg_info("egl: Mesa's environment: %s=%s (a flag mesa-env-)", name, eq + 1);
    else mg_warn("egl: Mesa's environment: %s could not be set (the process's environment refused it)", name);
}

/*
 * The D3DKMT core's journal of bringing up a GPU it was never verified on (drivers/mesa-arm32/src/src/fdkmt/fd_kmt.c, "the
 * bring-up journal"; the Lumia 950 XL's Adreno 430, the 950's 418): each step -- the adapter, the device, the first
 * allocations, the core's own self-test, the first submits with their command buffers in fdkmt-submit-<n>.bin -- put on the
 * disk before the next is tried, in the data folder's fdkmt-steps.txt (FDKMT_STEPS_FILE), until "ok: ..." (the GPU ran the
 * first submits), "failed: ..." (a self-test or a submit refused, a lost device) or "closed: ...". A Lumia 950 XL on
 * Windows 10 Mobile 15254 arm64 restarted itself at Minecraft's first frames on Mesa (0.1.0.908), and all the log had of
 * its last four seconds was zeros. So the start before's journal is read here: one with none of "ok:" and "closed:" -- the
 * app, or the whole phone, ended while the GPU was being brought up, or it failed -- and Mesa is not tried again for this
 * app: its lines go into the log, the app draws with ANGLE, and the journal stays, so that every start says so, until the
 * flag mesa-retry tries Mesa again, or another package of the app's does (an update: the journal names the package that
 * asked for it in fdkmt-steps.package.txt) -- the journal then kept as fdkmt-steps.prev.txt. False, with why, where Mesa is not to
 * be tried. The flags mesa-steps and mesa-no-steps keep the journal on any GPU, or none (FDKMT_STEPS); mesa-selftest and
 * mesa-no-selftest run the core's self-test on any GPU, or none (FDKMT_SELFTEST).
 */
int mg_egl_mesa_journal_verdict(const char *text, size_t n, char *last, size_t size, unsigned *lines)
{
    const char *at = text, *end = text ? text + n : NULL;
    bool ended = false, failed = false;
    if (last && size) last[0] = 0;
    if (lines) *lines = 0;
    /* Its lines: "<seconds> <what>", CR LF after each; what a restart left unwritten reads as zeros, and ends it. */
    while (at && at < end && *at) {
        const char *eol = at, *what, *stop;
        size_t len;
        while (eol < end && *eol && *eol != '\n') eol++;
        stop = eol;
        while (stop > at && (stop[-1] == '\r' || stop[-1] == ' ')) stop--;
        if (stop > at) {
            /* (The seconds come padded with spaces, "%7.3f": past them, past the number, past the space after it.) */
            what = at;
            while (what < stop && *what == ' ') what++;
            while (what < stop && *what != ' ') what++;
            while (what < stop && *what == ' ') what++;
            if (what == stop) what = at;
            len = (size_t)(stop - what);
            if ((len >= 3 && !strncmp(what, "ok:", 3)) || (len >= 7 && !strncmp(what, "closed:", 7))) ended = true;
            if (len >= 7 && !strncmp(what, "failed:", 7)) failed = true;
            if (last && size) snprintf(last, size, "%.*s", (int)len, what);
            if (lines) (*lines)++;
        }
        at = eol < end && *eol == '\n' ? eol + 1 : eol;
    }
    return failed ? 2 : ended ? 0 : 1;
}

static bool mesa_journal(char *why, size_t size)
{
    char *path = mg_sprintf("%s/fdkmt-steps.txt", megler_data_dir());
    char *made_by = mg_sprintf("%s/fdkmt-steps.package.txt", megler_data_dir());
    const char *package = megler_package_dir() ? megler_package_dir() : "";
    size_t n = 0, m = 0;
    u8 *text = path ? mg_file_read_all(path, &n) : NULL;
    /* (The package the journal was asked for by: its folder's name has its version. Another package -- an update, which may
       carry a Mesa that does better -- tries Mesa again once, as the flag mesa-retry does.) */
    u8 *was = made_by ? mg_file_read_all(made_by, &m) : NULL;
    const bool other_package = was && m && strcmp((const char *)was, package) != 0;
    bool go = true;
    free(was);
    if (text && n) {
        char last[200];
        unsigned lines = 0;
        const int verdict = mg_egl_mesa_journal_verdict((const char *)text, n, last, sizeof(last), &lines);
        if (verdict == 0) {
            mg_info("egl: Mesa's bring-up journal of the start before (%u lines) ended: %s", lines, last);
        } else {
            /* (Every line of it into the log: what the adapter said, where the GPU stopped.) */
            unsigned said = 0;
            char *line = (char *)text, *next;
            mg_warn("egl: Mesa's bring-up journal of the start before (%s, %u lines) did not end well; its lines follow", path, lines);
            for (; line && *line && said < 120; line = next) {
                char *end;
                next = strchr(line, '\n');
                if (next) *next++ = 0;
                end = line + strlen(line);
                while (end > line && (end[-1] == '\r' || end[-1] == ' ')) *--end = 0;
                if (*line) {
                    mg_warn("egl: the start before's journal: %s", line);
                    said++;
                }
            }
            if (mg_flag("mesa-retry")) {
                mg_info("egl: the flag mesa-retry: Mesa is tried again; the journal before is kept as fdkmt-steps.prev.txt");
            } else if (other_package) {
                mg_info("egl: the journal before was another package's (an update since): Mesa is tried again; the journal before is "
                        "kept as fdkmt-steps.prev.txt");
            } else {
                snprintf(why, size, "%s (\"%s\"): Mesa is not tried again for this app on this GPU -- the flag mesa-retry tries it",
                         verdict == 2 ? "the start before on Mesa failed on this graphics processor"
                                      : "the start before on Mesa ended while its graphics processor was being brought up -- the "
                                        "app or the whole phone stopped at its last step",
                         last);
                go = false;
            }
        }
        if (go) {
            char *prev = mg_sprintf("%s/fdkmt-steps.prev.txt", megler_data_dir());
            if (prev) {
                (void)mg_path_remove(prev, NULL);
                (void)mg_path_rename(path, prev, NULL);
            }
            free(prev);
        }
    }
    free(text);
    if (go) {
        if (!path || !mg_host_setenv("FDKMT_STEPS_FILE", path))
            mg_warn("egl: Mesa's bring-up journal could not be asked for (the process's environment refused it)");
        else if (made_by)
            (void)mg_file_write_all(made_by, package, strlen(package));
        if (mg_flag("mesa-steps") || mg_flag("mesa-no-steps")) {
            const bool on = mg_flag("mesa-steps");
            if (mg_host_setenv("FDKMT_STEPS", on ? "1" : "0"))
                mg_info("egl: the flag %s: Mesa's bring-up journal %s", on ? "mesa-steps" : "mesa-no-steps",
                        on ? "is kept whatever the GPU" : "is not kept");
        }
        if (mg_flag("mesa-selftest") || mg_flag("mesa-no-selftest")) {
            const bool on = mg_flag("mesa-selftest");
            if (mg_host_setenv("FDKMT_SELFTEST", on ? "1" : "0"))
                mg_info("egl: the flag %s: the D3DKMT core's self-test %s", on ? "mesa-selftest" : "mesa-no-selftest",
                        on ? "runs whatever the GPU" : "does not run");
        }
    }
    free(made_by);
    free(path);
    return go;
}

/*
 * Mesa's freedreno (tools/build-appx.sh, drivers/mesa-arm32): its libEGL_mesa.dll and libGLESv2_mesa.dll import its driver,
 * libgallium_wgl.dll, which Windows finds beside them at the package's root. They are named apart from ANGLE's on purpose:
 * Windows takes a DLL asked for by name for any loaded module of that name, and ANGLE's libEGL.dll imports libGLESv2.dll by
 * name -- with Mesa's own names a Mesa that loaded and then failed stays loaded, unused (a driver that has begun is not
 * safely let go of), and ANGLE loads beside it as ever. Mesa is taken only once its display has initialized, before any of
 * its functions is handed out: an app's library binds its OpenGL ES functions as it is loaded, before it asks for a
 * display, and a function of Mesa's bound then could not become ANGLE's after. False, with why in `why`, where it cannot
 * be: then the process draws with ANGLE. Under g_angle_lock, once.
 */
/* Mesa's shader cache's files, counted (mg_egl_mesa_cache_bound): the folder's, and its folders' (one level, as the cache has them). */
typedef struct cache_walk {
    const char *dir;
    u64 bytes;
    unsigned files;
    bool remove, top;
} cache_walk;

static MG_HOSTCB void cache_entry(const char *name, const mg_stat *st, void *user)
{
    cache_walk *w = (cache_walk *)user;
    char *path;
    if (!strcmp(name, ".") || !strcmp(name, "..")) return;
    path = mg_sprintf("%s/%s", w->dir, name);
    if (!path) return;
    if (st->is_dir && w->top) {
        cache_walk sub = *w;
        sub.dir = path;
        sub.top = false;
        (void)mg_path_list_stat(path, cache_entry, &sub, NULL);
        w->bytes = sub.bytes;
        w->files = sub.files;
        if (w->remove) (void)mg_path_rmdir(path, NULL);
    } else if (!st->is_dir) {
        w->bytes += st->size;
        w->files++;
        if (w->remove) (void)mg_path_remove(path, NULL);
    }
    free(path);
}

/*
 * Mesa's shader cache in `dir` kept under `limit` bytes: where its files add up to more, they are all removed, and Mesa
 * fills it again with the shaders the app compiles from then on. LV's kind of cache (0037) never evicts an entry.
 */
void mg_egl_mesa_cache_bound(const char *dir, u64 limit)
{
    cache_walk w;
    memset(&w, 0, sizeof(w));
    w.dir = dir;
    w.top = true;
    if (!mg_path_list_stat(dir, cache_entry, &w, NULL) || w.bytes <= limit) return;
    mg_info("egl: Mesa's shader cache holds %u files, %.1f MB, over %.0f MB: emptied", w.files, (double)w.bytes / 1048576.0,
            (double)limit / 1048576.0);
    memset(&w, 0, sizeof(w));
    w.dir = dir;
    w.top = true;
    w.remove = true;
    (void)mg_path_list_stat(dir, cache_entry, &w, NULL);
}

/*
 * What Mesa's core calls, from its own thread, when an allocation of `bytes` found no room and its cache given back made none
 * either (drivers/mesa-arm32, fd_kmt.c): one of the reserves of addresses given back for it (mg_host_reserve_free_for), 1
 * where one was, and the core asks the kernel once more. Mesa is given its address in FDKMT_RESERVE_FN (mesa_load). Plain C,
 * as fd_kmt.c declares it: int (*)(unsigned long long).
 */
int mg_egl_mesa_reserve_for(unsigned long long bytes)
{
    return mg_host_reserve_free_for((u64)bytes, "a buffer of Mesa's core that found no room") ? 1 : 0;
}

static bool mesa_load(char *why, size_t size)
{
    static const char *const files[] = { "libgallium_wgl.dll", "libGLESv2_mesa.dll", "libEGL_mesa.dll" };
    /* (EGL's types are named below: a display is a pointer, EGLBoolean unsigned, EGLint int.) */
    typedef void *(*fn_get_display_)(void *);
    typedef unsigned (*fn_initialize_)(void *, int *, int *);
    typedef int (*fn_get_error_)(void);
    char missing[160] = "", gpu[128] = "";
    u32 vendor = 0;
    size_t i, n;
    void *gles, *egl, *d;
    fn_get_display_ get;
    fn_initialize_ init;
    fn_get_error_ error;
    int major = 0, minor = 0;
#if MG_MOBILE_GRAPHICS
    bool diag, caught, local = false;
    char *folder = NULL;
    /*
     * The flag mesa-local: Mesa's three DLLs from the data folder's mesa\ (the shell puts there what the newest
     * Pictures\Megler\diag\<package>\mesa-<n> holds: shell/PicturesDiag.h), not the package's -- a build of Mesa tried on
     * the phone without a package of Megler's made for it. Where they are not all there, the package's.
     */
    if (mg_flag("mesa-local")) {
#else
    bool diag, caught, loaded = false, local = false;
    char *folder = NULL;
    /*
     * The flag mesa-local: Mesa's three DLLs from the data folder's mesa\ (the shell puts there what the newest
     * Pictures\Megler\diag\<package>\mesa-<n> holds: shell/PicturesDiag.h), not the package's -- a build of Mesa tried on
     * the phone without a package of Megler's made for it. Where they are not all there, the package's.
     */
    if (!g_mesa_d3d12 && mg_flag("mesa-local")) {
#endif
        folder = mg_sprintf("%s/mesa", megler_data_dir());
        local = true;
        for (i = 0; i < MG_COUNT(files) && local; i++) {
            char *path = mg_sprintf("%s/%s", folder, files[i]);
            mg_stat st;
            local = mg_path_stat(path, &st, NULL);
            free(path);
        }
        if (local) mg_info("egl: the flag mesa-local: Mesa's DLLs from %s", folder);
        else mg_warn("egl: the flag mesa-local: %s has not all of Mesa's DLLs; the package's are taken", folder);
    }
    for (i = 0; i < MG_COUNT(files) && !local; i++) {
        char *path = mg_sprintf("%s/%s", megler_package_dir(), files[i]);
        mg_stat st;
        n = strlen(missing);
        if (!mg_path_stat(path, &st, NULL)) snprintf(missing + n, sizeof(missing) - n, "%s%s", n ? ", " : "", files[i]);
        free(path);
    }
    if (missing[0]) {
        snprintf(why, size, "its DLLs are not in this package (%s): an app's own package made while the app went by ANGLE has none -- "
                            "Megler's Library makes it again with them (the app's Update)", missing);
        return false;
    }
    /* (The flag mesa-any-gpu tries it on whatever the graphics processor is: an Adreno that Windows names otherwise.) */
#if MG_MOBILE_GRAPHICS
    if (!mg_flag("mesa-any-gpu")) {
#else
    if (!g_mesa_d3d12 && !mg_flag("mesa-any-gpu")) {
#endif
        if (!mg_host_gpu_adapter(gpu, sizeof(gpu), &vendor)) {
            snprintf(why, size, "the graphics processor could not be asked what it is, and Mesa's freedreno drives an Adreno alone");
            return false;
        }
        if (!mg_egl_gpu_is_adreno(gpu, vendor)) {
            snprintf(why, size, "the graphics processor is %s (vendor 0x%04x), not an Adreno, which is what Mesa's freedreno drives", gpu,
                     (unsigned)vendor);
            return false;
        }
    }
    /* (The start before's bring-up journal, and this one's asked for: mesa_journal.) */
    if (!mesa_journal(why, size)) return false;
    /*
     * The flag mesa-diag: Mesa's own diagnosis, which Megler's patch to it leaves off (drivers/mesa-arm32, megler-0025):
     * its crash handlers -- a vectored one, for the whole process and in front of Megler's own, that prints a backtrace on
     * stderr for every exception, and its C runtime's for an invalid parameter and abort() -- and its log files, fd_kmt's
     * statistics every 2 s (fdkmt.log) and the shared pbuffers it could not make (fd_egl_share.log), in the data folder
     * beside megler.log, where the package's log copies take them (the shell's LogMirror and PicturesDiag). Set before its
     * DLLs load: their C runtime reads the process's environment as it starts.
     */
    diag = mg_flag("mesa-diag");
#if MG_MOBILE_GRAPHICS
    if (diag) {
#else
    if (diag && !g_mesa_d3d12) {
#endif
        /* (And a hung GPU's command buffers, the core's dump_hang, there too: fdkmt_hang_<n>.bin, which the log copies take.) */
        bool set = mg_host_setenv("MESA_CRASH_HANDLERS", "1") && mg_host_setenv("MESA_LOG_DIR", megler_data_dir())
                   && mg_host_setenv("FDKMT_DUMP_HANG", "1");
        if (set) mg_info("egl: the flag mesa-diag: Mesa's crash handlers on, and its log files (fdkmt.log, fd_egl_share.log, a hung GPU's fdkmt_hang_<n>.bin) in %s", megler_data_dir());
        else mg_warn("egl: the flag mesa-diag: Mesa's diagnosis could not be asked for (the process's environment refused it)");
    }
    /*
     * GMEM or system memory. Mesa renders in GMEM tiles by default since LV's patch 0036 (always with hardware binning on
     * Windows, whose lack had hung the GPU: dEQP's color_clear 7 runs of 16; a5xx's autotune sends a pass to system memory
     * where that is worth more, 0045 to 0058); before it, patch 0017 had every batch in system memory (bypass). The flag
     * mesa-sysmem has every batch in system memory again (FD_D3DKMT_GMEM=0), for telling a GMEM fault from another; the
     * flag mesa-gmem sets FD_D3DKMT_GMEM=1: GMEM where it is not the default, an a4xx's (Megler's megler-0032 has an Adreno
     * 4xx render in system memory: its small passes would be GMEM without binning, which hung LV's a5xx). Read when Mesa's
     * screen is made, from the environment its DLLs take as they load.
     */
#if MG_MOBILE_GRAPHICS
    if (mg_flag("mesa-sysmem") || mg_flag("mesa-gmem")) {
#else
    if (!g_mesa_d3d12 && (mg_flag("mesa-sysmem") || mg_flag("mesa-gmem"))) {
#endif
        const bool sysmem = mg_flag("mesa-sysmem");
        if (mg_host_setenv("FD_D3DKMT_GMEM", sysmem ? "0" : "1"))
            mg_info("egl: the flag %s: Mesa renders %s (FD_D3DKMT_GMEM=%s)", sysmem ? "mesa-sysmem" : "mesa-gmem",
                    sysmem ? "every batch in system memory" : "in GMEM tiles, an Adreno 4xx too", sysmem ? "0" : "1");
        else
            mg_warn("egl: the flag %s: it could not be asked for (the process's environment refused it)", sysmem ? "mesa-sysmem" : "mesa-gmem");
    }
    /*
     * What Mesa says of its errors -- on its C runtime's stderr (mesa_log, fd_kmt's failures with their NTSTATUS, EGL's
     * warnings), which an app's process has nowhere to go -- into the log as "mesa: ...": its DLLs take a pipe of the
     * host's as their stderr as they load (mg_host_stderr_to_log_begin). Warnings and errors (MESA_LOG_LEVEL=warning), and
     * Mesa's own default, information too, under the flag mesa-diag. A texture GTA: Vice City's map could not be given
     * memory for ended it at once, and the reason was lost (package 745).
     */
    if (!diag) mg_host_setenv("MESA_LOG_LEVEL", "warning");
    /*
     * Mesa's shader cache (drivers/mesa-arm32, LV's patches 0037 and 0047: a file a key, keyed by a hash of the compiler's
     * sources, where Mesa had no cache on Windows at all): in the data folder's mesa-cache, its entries kept as they are (the
     * build has no zlib). With it Mesa compiles a shader once, not at every start, and offers a program binary format, so a
     * game's own cache of its programs works too (glGetProgramBinary): Asphalt 9 compiled every shader again at every start,
     * 40 to 70 s of it. That kind of cache never evicts (MESA_SHADER_CACHE_MAX_SIZE is not read), and a build of Mesa with
     * another compiler leaves the old entries behind: so the folder is emptied here once it holds more than 256 MB
     * (mg_egl_mesa_cache_bound). The flag mesa-env-MESA_SHADER_CACHE_DISABLE=true turns it off; mesa-env- flags, set after,
     * change the rest.
     */
    {
        char *cache = mg_sprintf("%s/mesa-cache", megler_data_dir());
        if (cache) {
            mg_egl_mesa_cache_bound(cache, 256ull << 20);
            if (mg_host_setenv("MESA_SHADER_CACHE_DIR", cache)) mg_info("egl: Mesa's shader cache is %s (emptied when over 256 MB)", cache);
        }
        free(cache);
    }
    /*
     * The flags mesa-env-<NAME>=<value>: that variable of Mesa's set before its DLLs load, for trying its own switches on
     * the phone (FD_MESA_DEBUG, FD_D3DKMT_GMEM, FDKMT_DEBUG, FD_MAX_BATCH_DRAWS...; drivers/mesa-arm32/README.md).
     */
    mg_flags_each("mesa-env-", mesa_env, NULL);
    /*
     * The function Mesa's core asks for a reserve of addresses through (mg_egl_mesa_reserve_for), its address in hexadecimal:
     * after an allocation of its found no room and its cache given back did not make room either, one of the reserves is
     * given back for it and the core asks the kernel once more, which can then put the buffer there (drivers/mesa-arm32,
     * fd_kmt.c, kmt_bo_alloc_i; "fdkmt: alloc retry OK: ... in the addresses Megler kept in reserve").
     */
#if MG_MOBILE_GRAPHICS
    {
        char fn[32];
        snprintf(fn, sizeof(fn), "%p", (void *)mg_egl_mesa_reserve_for);
        if (!mg_host_setenv("FDKMT_RESERVE_FN", fn)) mg_warn("egl: Mesa is not given the reserves of addresses (the process's environment refused it)");
    }
    /* (And each of those lines read for a device lost: "a lost device", below.) */
    mg_host_stderr_watch(mg_egl_mesa_said);
#else
    if (!g_mesa_d3d12) {
        char fn[32];
        snprintf(fn, sizeof(fn), "%p", (void *)mg_egl_mesa_reserve_for);
        if (!mg_host_setenv("FDKMT_RESERVE_FN", fn)) mg_warn("egl: Mesa is not given the reserves of addresses (the process's environment refused it)");
    }
    /* (And each of those lines read for a device lost: "a lost device", below.) */
    if (g_mesa_d3d12) {
        if (!mg_host_setenv("GALLIUM_DRIVER", "d3d12")) {
            snprintf(why, size, "could not select the Gallium D3D12 driver");
            return false;
        }
    } else {
        mg_host_stderr_watch(mg_egl_mesa_said);
    }
#endif
    caught = mg_host_stderr_to_log_begin("mesa: ");
    if (local) {
        /* (The driver first, by its path: the other two import it by name, which is then the one loaded.) */
        char *path = mg_sprintf("%s/libgallium_wgl.dll", folder);
        void *driver = mg_dl_open_file(path);
        free(path);
        gles = egl = NULL;
        if (driver) {
            path = mg_sprintf("%s/libGLESv2_mesa.dll", folder);
            gles = mg_dl_open_file(path);
            free(path);
            path = mg_sprintf("%s/libEGL_mesa.dll", folder);
            egl = gles ? mg_dl_open_file(path) : NULL;
            free(path);
        }
    } else {
        gles = mg_dl_open("libGLESv2_mesa.dll");
        egl = gles ? mg_dl_open("libEGL_mesa.dll") : NULL;
    }
    free(folder);
#if MG_MOBILE_GRAPHICS
    if (caught) mg_host_stderr_to_log_end();
    else mg_warn("egl: what Mesa says of its errors cannot be taken into the log (the host's line before says why)");
    if (!gles || !egl) {
        snprintf(why, size, "%s did not load (the host's line before says why)", gles ? "libEGL_mesa.dll" : "libGLESv2_mesa.dll");
        return false;
    }
    get = (fn_get_display_)mg_dl_sym(egl, "eglGetDisplay");
    init = (fn_initialize_)mg_dl_sym(egl, "eglInitialize");
    error = (fn_get_error_)mg_dl_sym(egl, "eglGetError");
    if (!get || !init) {
        snprintf(why, size, "its libEGL_mesa.dll has no eglGetDisplay or eglInitialize");
        return false;
    }
    /* (Its display is the default one, drawing through the phone's own kernel-mode graphics driver, D3DKMT: make_display.) */
    d = get(NULL);
    if (!d) {
        snprintf(why, size, "it made no display (EGL error 0x%x)", error ? (unsigned)error() : 0u);
        return false;
    }
    if (!init(d, &major, &minor)) {
        snprintf(why, size, "its display did not initialize (EGL error 0x%x)", error ? (unsigned)error() : 0u);
        return false;
    }
    g_lib_gles = gles;
    g_lib_egl = egl;
    mg_info("egl: OpenGL ES is Mesa's freedreno, as the app's setting asks: EGL %d.%d, on %s", (int)major, (int)minor,
            gpu[0] ? gpu : "a graphics processor not asked (the flag mesa-any-gpu)");
#else
    if (!caught) mg_warn("egl: what Mesa says of its errors cannot be taken into the log (the host's line before says why)");
    if (!gles || !egl) {
        snprintf(why, size, "%s did not load (the host's line before says why)", gles ? "libEGL_mesa.dll" : "libGLESv2_mesa.dll");
        goto end_capture;
    }
    get = (fn_get_display_)mg_dl_sym(egl, "eglGetDisplay");
    init = (fn_initialize_)mg_dl_sym(egl, "eglInitialize");
    error = (fn_get_error_)mg_dl_sym(egl, "eglGetError");
    if (!get || !init) {
        snprintf(why, size, "its libEGL_mesa.dll has no eglGetDisplay or eglInitialize");
        goto end_capture;
    }
    /* (Its display is the default one, drawing through the phone's own kernel-mode graphics driver, D3DKMT: make_display.) */
    d = get(NULL);
    if (!d) {
        snprintf(why, size, "it made no display (EGL error 0x%x)", error ? (unsigned)error() : 0u);
        goto end_capture;
    }
    if (!init(d, &major, &minor)) {
        snprintf(why, size, "its display did not initialize (EGL error 0x%x)", error ? (unsigned)error() : 0u);
        goto end_capture;
    }
    loaded = true;

end_capture:
    if (caught) mg_host_stderr_to_log_end();
    if (!loaded) return false;
    g_lib_gles = gles;
    g_lib_egl = egl;
    if (g_mesa_d3d12)
        mg_info("egl: OpenGL ES is Mesa D3D12 (experimental): EGL %d.%d", major, minor);
    else
        mg_info("egl: OpenGL ES is Mesa freedreno: EGL %d.%d, on %s", major, minor,
                gpu[0] ? gpu : "a graphics processor not asked (the flag mesa-any-gpu)");
#endif
    return true;
}

/* ANGLE's own function by name, or its adapter: everything here, and everything given to guest code, calls ANGLE through this. */
static void *angle(const char *name)
{
    void *p;
    if (g_provider) return ADAPTED(name, g_provider(name));
    if (!g_angle_tried) {
        mg_lock_acquire(&g_angle_lock);
        if (!g_angle_tried) {
            char why[400];
            /*
             * The flag kmt-trace: what this process asks of the graphics kernel from now on -- ANGLE's Direct3D 11 device
             * through Qualcomm's own driver, or Mesa's D3DKMT core -- with the command buffers it submits, into
             * kmt-trace.bin beside the log (host/mg_kmt_trace.c, tools/kmt-trace.py). Before either loads: a device's
             * context and its first buffers are made as it starts.
             */
            if (mg_flag("kmt-trace")) {
                char *path = mg_sprintf("%s/kmt-trace.bin", megler_data_dir()), said[700];
                int traced = mg_host_kmt_trace_start(path, said, sizeof(said));
                if (traced) mg_info("egl: the flag kmt-trace: %s, into %s", said, path);
                else mg_warn("egl: the flag kmt-trace: no trace: %s", said);
                free(path);
            }
            if (g_mesa_asked) {
                g_mesa_loaded = mesa_load(why, sizeof(why));
#if MG_MOBILE_GRAPHICS
                if (!g_mesa_loaded) mg_warn("egl: Mesa's freedreno was asked for, ANGLE instead: %s", why);
#else
                if (!g_mesa_loaded) mg_warn("egl: %s requested, using ANGLE: %s",
                                            g_mesa_d3d12 ? "Mesa D3D12" : "Mesa freedreno", why);
#endif
            }
            if (!g_mesa_loaded) {
                /*
                 * Ways of Megler's ANGLE chosen by flags, to compare a phone's driver with and without them, or
                 * should an app draw wrong with one: angle-no-buffers-alone (angle/0010 off: a change of the vertex
                 * attributes' buffers alone taken as any change of them, the input layout and the shaders synced
                 * again), angle-uniforms-mapped (angle/0011: the uniforms' constant buffers dynamic, written with
                 * Map(WRITE_DISCARD) and not UpdateSubresource, where the ring of angle/0013 is not used; a Qualcomm
                 * driver has it so anyway), angle-no-uniform-ring (angle/0013 off: a constant buffer for each
                 * program's uniforms, not one ring of them written with Map(WRITE_NO_OVERWRITE) and bound at
                 * offsets, which a Qualcomm driver has where it can) and angle-uniform-ring (the ring on another
                 * vendor's driver too: on a PC's NVIDIA one it cost more than it saved). ANGLE reads each once, from
                 * the environment, and says the way it took for the uniforms in MEGLER_ANGLE_UNIFORMS_WAY
                 * (angle_uniforms_way_said, at a swap).
                 */
                if (mg_flag("angle-no-buffers-alone") && mg_host_setenv("MEGLER_ANGLE_NO_BUFFERS_ALONE", "1"))
                    mg_info("egl: the flag angle-no-buffers-alone: ANGLE syncs its input layout and shaders at any change of the vertex attributes");
                if (mg_flag("angle-uniforms-mapped") && mg_host_setenv("MEGLER_ANGLE_UNIFORMS_MAPPED", "1"))
                    mg_info("egl: the flag angle-uniforms-mapped: ANGLE writes the uniforms' constant buffers with Map(WRITE_DISCARD)");
                if (mg_flag("angle-no-uniform-ring") && mg_host_setenv("MEGLER_ANGLE_NO_UNIFORM_RING", "1"))
                    mg_info("egl: the flag angle-no-uniform-ring: ANGLE keeps a constant buffer for each program's uniforms, not one ring of them");
                if (mg_flag("angle-uniform-ring") && mg_host_setenv("MEGLER_ANGLE_UNIFORM_RING", "1"))
                    mg_info("egl: the flag angle-uniform-ring: ANGLE writes the programs' uniforms into one ring of constants on any driver that can");
                g_lib_gles = mg_dl_open("libGLESv2.dll");
                g_lib_egl = mg_dl_open("libEGL.dll");
                if (!g_lib_egl || !g_lib_gles)
                    mg_err("egl: ANGLE did not load (libEGL.dll %s, libGLESv2.dll %s): the host's lines before say why",
                           g_lib_egl ? "loaded" : "not loaded", g_lib_gles ? "loaded" : "not loaded");
            }
#if !MG_MOBILE_GRAPHICS
#if MG_CORE_ELF && MG_ARCH_ARM64
            /* Arm64Runtime preloads Xbox Mesa D3D12 and GraphicsBridge exposes it
             * under the default EGL name. Identify it before creating a context
             * so reset notification and pixel readback use the D3D12 path. */
            if (!g_mesa_loaded && g_lib_egl && mg_bionic_has_arm64_process_host() &&
                mg_dl_sym(g_lib_egl, "MesaGLInteropEGLQueryDeviceInfo")) {
                g_mesa_loaded = true;
                g_mesa_d3d12 = true;
            }
#endif
#endif
            g_angle_tried = true;
        }
        mg_lock_release(&g_angle_lock);
    }
    p = g_lib_egl ? mg_dl_sym(g_lib_egl, name) : NULL;
    if (!p && g_lib_gles) p = mg_dl_sym(g_lib_gles, name);
    if (!p && g_lib_egl && name[0] == 'e' && mg_egl_is_mesa()) {
        /* Mesa's libEGL.dll exports EGL 1.5's functions alone: its extensions' (eglQuerySurfacePointerANGLE, for the
           shared textures of EGL_ANGLE_surface_d3d_texture_2d_share_handle) come from its eglGetProcAddress. */
        typedef void *(*fn_proc_address)(const char *);
        fn_proc_address get = (fn_proc_address)mg_dl_sym(g_lib_egl, "eglGetProcAddress");
        if (get) p = get(name);
    }
    if (!p && g_lib_gles && name[0] == 'g' && mg_egl_is_mesa()) {
        /*
         * Mesa's DLLs export the core functions alone, where ANGLE's export the extensions' too: cocos2d-x 3 asks for
         * glGenVertexArraysOES and called NULL (Kingdom Rush Vengeance, cocos2d::Renderer::setupVBOAndVAO). The core
         * function the extension became (ES 3's glGenVertexArrays for GL_OES_vertex_array_object), else Mesa's own
         * eglGetProcAddress, which has every extension it offers.
         */
        size_t n = strlen(name);
        if (n > 5 && n < 120 && (!strcmp(name + n - 3, "OES") || !strcmp(name + n - 3, "EXT"))) {
            char core[128];
            memcpy(core, name, n - 3);
            core[n - 3] = 0;
            p = mg_dl_sym(g_lib_gles, core);
        }
        if (!p && g_lib_egl) {
            typedef void *(*fn_proc_address)(const char *);
            fn_proc_address get = (fn_proc_address)mg_dl_sym(g_lib_egl, "eglGetProcAddress");
            if (get) p = get(name);
        }
    }
    return ADAPTED(name, p);
}

/* -------------------------------------------------------------- EGL names */

typedef void *EGLDisplay, *EGLConfig, *EGLSurface, *EGLContext;
typedef int EGLint;
typedef unsigned EGLBoolean, EGLenum;

#define EGL_SUCCESS 0x3000
#define EGL_NOT_INITIALIZED 0x3001
#define EGL_BAD_ALLOC 0x3003
#define EGL_BAD_ATTRIBUTE 0x3004
#if !MG_MOBILE_GRAPHICS
#define EGL_BAD_CONTEXT 0x3006
#endif
#define EGL_BAD_DISPLAY 0x3008
#define EGL_BAD_MATCH 0x3009
#define EGL_BAD_NATIVE_WINDOW 0x300B
#define EGL_BAD_SURFACE 0x300D
#define EGL_CONTEXT_LOST 0x300E
#define EGL_DRAW 0x3059
#define EGL_READ 0x305A
#define EGL_SURFACE_TYPE 0x3033
#define EGL_NATIVE_VISUAL_ID 0x302E
#define EGL_RECORDABLE_ANDROID 0x3142
#define EGL_FRAMEBUFFER_TARGET_ANDROID 0x3147
#define EGL_RED_SIZE 0x3024
#define EGL_NONE 0x3038
#define EGL_PBUFFER_BIT 1
#define EGL_WINDOW_BIT 4
#define EGL_HEIGHT 0x3056
#define EGL_WIDTH 0x3057
#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_EXTENSIONS 0x3055
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_CONFIG_ID 0x3028
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_CONTEXT_FLAGS_KHR 0x30FC
#define EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT 0x30BF
#define EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT 0x3138
#define EGL_CONTEXT_PRIORITY_LEVEL_IMG 0x3100
#define EGL_CONTEXT_OPENGL_ROBUST_ACCESS 0x31B2
#define EGL_CONTEXT_OPENGL_NO_ERROR_KHR 0x31B3
#define EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY 0x31BD
#define EGL_NO_RESET_NOTIFICATION 0x31BE
#define EGL_LOSE_CONTEXT_ON_RESET 0x31BF
#define EGL_OPENGL_ES2_BIT 4
#define EGL_OPENGL_ES3_BIT 0x40
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_PLATFORM_ANGLE_ANGLE 0x3202
#define EGL_PLATFORM_ANGLE_TYPE_ANGLE 0x3203
#define EGL_PLATFORM_ANGLE_MAX_VERSION_MAJOR_ANGLE 0x3204
#define EGL_PLATFORM_ANGLE_MAX_VERSION_MINOR_ANGLE 0x3205
#define EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE 0x3208
#define EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE 0x3209
#define EGL_PLATFORM_ANGLE_DEVICE_TYPE_D3D_WARP_ANGLE 0x320B
#define EGL_PLATFORM_ANGLE_ENABLE_AUTOMATIC_TRIM_ANGLE 0x320F
#define EGL_FEATURE_OVERRIDES_ENABLED_ANGLE 0x3466
#define EGL_FEATURE_OVERRIDES_DISABLED_ANGLE 0x3467
#define EGL_DEVICE_EXT 0x322C
#define EGL_D3D11_DEVICE_ANGLE 0x33A1
#define EGL_D3D_TEXTURE_ANGLE 0x33A3
#define EGL_DXGI_KEYED_MUTEX_ANGLE 0x33A2

#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_EXTENSIONS 0x1F03
#define GL_MAX_TEXTURE_SIZE 0x0D33

#define A(type, name) ((type)angle(name))

typedef EGLDisplay (*fn_platform_display)(EGLenum, void *, const EGLint *);
typedef EGLDisplay (*fn_platform_display_attrib)(EGLenum, void *, const intptr_t *);
typedef EGLBoolean (*fn_initialize)(EGLDisplay, EGLint *, EGLint *);
typedef EGLint (*fn_get_error)(void);
typedef const char *(*fn_query_string)(EGLDisplay, EGLint);
typedef EGLBoolean (*fn_choose_config)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLBoolean (*fn_get_configs)(EGLDisplay, EGLConfig *, EGLint, EGLint *);
typedef EGLBoolean (*fn_get_config_attrib)(EGLDisplay, EGLConfig, EGLint, EGLint *);
typedef EGLSurface (*fn_pbuffer)(EGLDisplay, EGLConfig, const EGLint *);
typedef EGLSurface (*fn_pbuffer_from)(EGLDisplay, EGLenum, void *, EGLConfig, const EGLint *);
typedef EGLBoolean (*fn_destroy_surface)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*fn_query_surface)(EGLDisplay, EGLSurface, EGLint, EGLint *);
typedef EGLContext (*fn_create_context)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLBoolean (*fn_destroy_context)(EGLDisplay, EGLContext);
typedef EGLBoolean (*fn_make_current)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLBoolean (*fn_swap)(EGLDisplay, EGLSurface);
typedef EGLSurface (*fn_current_surface)(EGLint);
typedef EGLContext (*fn_current_ctx)(void);
typedef EGLBoolean (*fn_surface_attrib)(EGLDisplay, EGLSurface, EGLint, EGLint);
typedef EGLBoolean (*fn_query_display_attrib)(EGLDisplay, EGLint, intptr_t *);
typedef EGLBoolean (*fn_query_device_attrib)(void *, EGLint, intptr_t *);
typedef const u8 *(*fn_gl_get_string)(unsigned);
typedef void (*fn_gl_get_integerv)(unsigned, int *);
typedef void (*fn_gl_void)(void);

/* ------------------------------------------------------------ the display */

static EGLDisplay g_display;
static bool g_initialized, g_device_attached;
static EGLint g_major, g_minor;
static EGLint g_told_minor;            /* the version the guest is told is 1.<this>: see tell_version */
static char g_told_version[96];        /* and its EGL_VERSION string, where that is not ANGLE's own */
static int g_d3d_level;                /* 0x9300, 0xA000, 0xB100...; 0 when unknown */
static void *g_d3d_device;
static char g_how[48];                 /* which attempt made the display */
static MG_THREAD_LOCAL EGLint g_error = EGL_SUCCESS;

/* A display to be made: for whom (NULL: the app), the native display ANGLE is given, and what came of it. */
typedef struct made_display {
    const char *whose;
    void *native;
    EGLDisplay d;
    EGLint major, minor;
    char how[48];
} made_display;

/*
 * ANGLE's own choices that the app's display is made without (EGL_ANGLE_feature_control, by feature name):
 *
 * allowTranslateUniformBlockToStructuredBuffer -- on Windows 10 ANGLE turns a uniform block that is one array of structures
 * into a structured buffer (it compiles faster with dynamic indexing), and then makes a Direct3D buffer of its own, with
 * its view, for each range of a GL buffer bound to it. A game that keeps its uniforms in one large buffer and binds a new
 * range of it for each draw (glBindBufferRange) has a new Direct3D buffer made for nearly every draw: in a race of
 * Asphalt 9's, two thirds of the render thread went to ResourceManager11::allocate<ID3D11Buffer> and the driver's calls
 * into the kernel below it, at one or two frames a second, with the graphics processor idle. Without it a uniform block is
 * a constant buffer, and a bound range is that buffer at an offset (Direct3D 11.1's constant buffer offsets).
 *
 * loseContextOnOutOfMemory -- ANGLE loses a context made to be lost on a reset (EGL_LOSE_CONTEXT_ON_RESET) for good at its
 * first GL_OUT_OF_MEMORY, with the device there: a workaround of its front end's for Chromium drawing straight on ANGLE,
 * which wants a lost context then. Android's drivers lose no context for it: the call fails with GL_OUT_OF_MEMORY and the
 * context goes on. Chromium here draws on an ANGLE of its own over this EGL (its DisplayEGL), which loses its own contexts on
 * that error itself, and runs them on one context of ours: its display's renderer, made as its display is initialized and kept
 * as long as the display, for every context of Chrome's default virtualization group (EGL_DONT_CARE); another group has a
 * renderer of its own, kept while a context of the group lives (DisplayEGL::createContext). A context of Chrome's asks ours
 * for its reset status (ContextGL::getResetStatus). Lost, ours took every context Chrome made after with it: on 0.1.0.793 (HP
 * Elite x3) Direct3D had no room for a texture of 1440x2476 as the keyboard came up, and every SharedContextState Chrome 158
 * made after that said GL_UNKNOWN_CONTEXT_RESET at once (InitializeGL's "driver error : 33365"), 31000 times in 22 minutes;
 * its GPU, in the browser's process (--in-process-gpu), where Chrome cannot start another and its display lives on, never
 * drew again. Without it the app is told GL_OUT_OF_MEMORY, as on Android, the log says so (w_get_error), and the contexts
 * Chrome makes after run on one of ours that works. A context still says it was reset when the Direct3D device is removed
 * or reset (RendererD3D::getResetStatus), as before.
 *
 * The WebView's display is made as ANGLE would make it: Chromium chooses for itself.
 */
static const char *const k_app_features_off[] = { "allowTranslateUniformBlockToStructuredBuffer", "loseContextOnOutOfMemory", NULL };

/*
 * Features of ANGLE's turned on by the flags angle-enable-<name> (its FeaturesD3D's names: zeroMaxLodWorkaround,
 * emulateIsnanFloat, rewriteUnaryMinusOperator...), to try one of its driver workarounds on a device it is not turned on for
 * -- Subway Surfers' reflective trains hung the HP Elite x3's Adreno, for which this ANGLE has no workaround of its own
 * (renderer11_utils.cpp names none for Qualcomm). At most nine; their names kept for the display's life.
 *
 * And cacheCompiledShader, ANGLE's front end's own, first, unless the flag no-shader-cache (or no-angle-cache) is set: each
 * shader ANGLE translates (glCompileShader: the app's GLSL to HLSL, with what it learns of its variables and registers) kept
 * with its linked programs in the blob cache (below: the app's angle-cache folder), by a hash of its source and every
 * option it is translated with, and loaded from there when the same shader is compiled again, in any context and at any
 * later start. ANGLE has it off but on Vulkan; without it only the program's link was found again, and every context
 * translated every shader again first: Spotify's Rive renderer makes a context of its own, and compiles its shaders, for
 * each animated Wrapped card (13.8 s of its main thread on the HP Elite x3, 0.1.0.889). On Android the driver keeps
 * compiled shaders so too. Over Direct3D 11 upstream ANGLE cannot load one (ShaderD3D::load is UNREACHABLE()): the first
 * shader found there ended the process, a read at 0x14 in libGLESv2.dll (codex d1eec7a0 to 39949c68, the win suite's
 * --angle-windows); angle/0009-d3d-shader-cache.patch keeps and loads the Direct3D part too. An ANGLE without that patch
 * marks its shaders otherwise, and blob_get and blob_set leave those out (blob_unloadable): there the feature is asked
 * for and does nothing. (The flag angle-enable-cacheCompiledShader, which asked for it while it was off, is left out.)
 */
#define FEATURES_ON_MAX 9
static char g_features_on_names[FEATURES_ON_MAX][64];
static const char *g_features_on[FEATURES_ON_MAX + 1];
static int g_features_on_count = -1;

static void feature_on_flag(const char *rest, void *user)
{
    (void)user;
    if (g_features_on_count >= FEATURES_ON_MAX || !rest[0]) return;
    if (!strcmp(rest, "cacheCompiledShader")) return;     /* on by default, off by no-shader-cache, whatever this flag says */
    mg_strlcpy(g_features_on_names[g_features_on_count], rest, sizeof(g_features_on_names[0]));
    g_features_on[g_features_on_count] = g_features_on_names[g_features_on_count];
    g_features_on_count++;
}

static const char *const *features_on(void)
{
    if (g_features_on_count < 0) {
        g_features_on_count = 0;
        if (!mg_flag("no-shader-cache") && !mg_flag("no-angle-cache")) g_features_on[g_features_on_count++] = "cacheCompiledShader";
        mg_flags_each("angle-enable-", feature_on_flag, NULL);
        g_features_on[g_features_on_count] = NULL;
        if (g_features_on_count) mg_info("egl: ANGLE's features turned on: %d (the first: %s; the rest from the flags angle-enable-*)", g_features_on_count, g_features_on[0]);
    }
    return g_features_on_count ? g_features_on : NULL;
}

/* Those features as words: "a, b and c". */
static void features_off_text(char *out, size_t n)
{
    size_t at = 0, i, count = 0;
    while (k_app_features_off[count]) count++;
    out[0] = 0;
    for (i = 0; i < count && at < n; i++)
        at += (size_t)snprintf(out + at, n - at, "%s%s", i == 0 ? "" : i + 1 == count ? " and " : ", ", k_app_features_off[i]);
}

/*
 * The feature level of the graphics processor's own Direct3D where it is below the 9_3 ANGLE needs -- a Surface RT's and a
 * Surface 2's Tegra drivers offer 9_1 (docs/RT.md) -- and 0 where it is not: 9_3 and up, as every phone's, or no Direct3D at
 * all. The flag egl-level-9_1 takes it for 9_1 whatever it is, to try that way on a machine that has more.
 */
static int below_9_3(void)
{
    const int level = mg_flag("egl-level-9_1") ? 0x9100 : mg_host_d3d11_hardware_level();
    return level > 0 && level < 0x9300 ? level : 0;
}
static bool g_said_software;

/*
 * Whether the process's OpenGL ES is Mesa's rather than ANGLE: Mesa's as the app's setting asked (mesa_load), or a libEGL.dll
 * whose exports Mesa's alone has MesaGLInteropEGLQueryDeviceInfo among (MESA_GLINTEROP: a Mesa build put where ANGLE's is,
 * MEGLER_ANGLE). The flag egl-default-display says yes with any EGL.
 */
static int g_mesa = -1;
bool mg_egl_is_mesa(void)
{
    if (g_mesa < 0) {
        bool mesa = mg_flag("egl-default-display");
        if (!mesa && !g_provider) {
            if (!g_angle_tried) (void)angle("eglGetDisplay");
            mesa = g_mesa_loaded || (g_lib_egl && mg_dl_sym(g_lib_egl, "MesaGLInteropEGLQueryDeviceInfo"));
        }
        g_mesa = mesa ? 1 : 0;
    }
    return g_mesa == 1;
}

const char *mg_egl_gles(void)
{
    if (!g_angle_tried && !g_provider) return NULL;
    return mg_egl_is_mesa() ? "mesa" : "angle";
}

static void make_display(made_display *m)
{
    /*
     * What a feature-level-10+ GPU takes, then what a 9_3 phone needs. Software rendering is not worth trying on a phone: WARP,
     * Direct3D in software, is the third attempt, made only once those two have failed on a graphics processor below 9_3
     * (below_9_3), which no phone's is -- a Surface RT's or a Surface 2's, whose ANGLE has no other way to draw.
     */
    static const EGLint by_default[] = {
        EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
        EGL_PLATFORM_ANGLE_ENABLE_AUTOMATIC_TRIM_ANGLE, 1,
        EGL_NONE,
    };
    static const EGLint level_9_3[] = {
        EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
        EGL_PLATFORM_ANGLE_MAX_VERSION_MAJOR_ANGLE, 9,
        EGL_PLATFORM_ANGLE_MAX_VERSION_MINOR_ANGLE, 3,
        EGL_PLATFORM_ANGLE_ENABLE_AUTOMATIC_TRIM_ANGLE, 1,
        EGL_NONE,
    };
    static const EGLint warp[] = {
        EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
        EGL_PLATFORM_ANGLE_DEVICE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_DEVICE_TYPE_D3D_WARP_ANGLE,
        EGL_PLATFORM_ANGLE_ENABLE_AUTOMATIC_TRIM_ANGLE, 1,
        EGL_NONE,
    };
    static const struct { const EGLint *attribs; const char *name; } tries[] = {
        { by_default, "Direct3D 11" },
        { level_9_3, "Direct3D 11 at feature level 9_3" },
        { warp, "Direct3D 11 on WARP, in software" },
    };
    fn_platform_display get = A(fn_platform_display, "eglGetPlatformDisplayEXT");
    /* EGL 1.5's, whose attributes are as wide as a pointer: the features turned off are a list of names. */
    fn_platform_display_attrib get_attrib = m->whose ? NULL : A(fn_platform_display_attrib, "eglGetPlatformDisplay");
    fn_initialize init = A(fn_initialize, "eglInitialize");
    char features[160];
    size_t i;
    features_off_text(features, sizeof(features));
    if (!get) get = A(fn_platform_display, "eglGetPlatformDisplay");
    if (!init) return;
    /* Mesa's freedreno in ANGLE's place (the app's setting Graphics, mesa_load): it knows no ANGLE platform, and its display
       is the default one, drawing through the phone's own kernel-mode graphics driver (D3DKMT), initialized once already. */
    if (mg_egl_is_mesa()) {
        typedef EGLDisplay (*fn_get_display)(void *);
        fn_get_display plain = A(fn_get_display, "eglGetDisplay");
        EGLDisplay d;
        mg_info("egl: asking Mesa for its default display%s%s", m->whose ? " for " : "", m->whose ? m->whose : "");
        /* (EGL_DEFAULT_DISPLAY: the WebView's own native display is ANGLE's alone, and Mesa gives the one display to both.) */
        d = plain ? plain(NULL) : NULL;
        if (d && init(d, &m->major, &m->minor)) {
#if MG_MOBILE_GRAPHICS
            mg_strlcpy(m->how, "Mesa (freedreno, D3DKMT)", sizeof(m->how));
#else
            mg_strlcpy(m->how, g_mesa_d3d12 ? "Mesa (Gallium D3D12)" : "Mesa (freedreno, D3DKMT)", sizeof(m->how));
#endif
            m->d = d;
            return;
        }
        mg_warn("egl: Mesa made no display%s%s", m->whose ? " for " : "", m->whose ? m->whose : "");
        return;
    }
#if defined(MG_WP81)
    /* ANGLE.WindowsStore's Phone build predates the feature override
       attributes. Its default display already chooses the phone's D3D11. */
    {
        typedef EGLDisplay (*fn_default_display)(void *);
        fn_default_display plain = A(fn_default_display, "eglGetDisplay");
        EGLDisplay d = plain ? plain(NULL) : NULL;
        if (d && init(d, &m->major, &m->minor)) {
            mg_strlcpy(m->how, "Phone ANGLE", sizeof(m->how));
            m->d = d;
            return;
        }
    }
#endif
#ifdef MG_WP81
    // ANGLE.WindowsStore exports the EGL 1.5 entry but predates
    // EGL_ANGLE_feature_control. Use only its supported attributes.
    get_attrib = NULL;
    if (get) {
        static const EGLint phone[] = {
            EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_D3D11_ANGLE,
            EGL_PLATFORM_ANGLE_MAX_VERSION_MAJOR_ANGLE, 9,
            EGL_PLATFORM_ANGLE_MAX_VERSION_MINOR_ANGLE, 3, EGL_NONE
        };
        EGLDisplay d = get(EGL_PLATFORM_ANGLE_ANGLE, m->native, phone);
        if (d && init(d, &m->major, &m->minor)) {
            mg_strlcpy(m->how, "Phone ANGLE 9_3", sizeof(m->how));
            m->d = d;
            return;
        }
        fn_get_error error = A(fn_get_error, "eglGetError");
        mg_warn("egl: Phone display failed (0x%x)", error ? error() : 0);
    }
#endif
    if (!get) return;
    for (i = 0; i < MG_COUNT(tries); i++) {
        EGLDisplay d;
        /* The flag egl-level-9_3: the display is made at feature level 9_3 whatever the graphics processor has, to see a Lumia 650's
           OpenGL ES 2 at most (and its OpenGL ES 1, mg_angle_windows.c) on an HP Elite x3 or a PC. */
        if (tries[i].attribs == by_default && mg_flag("egl-level-9_3")) continue;
        if (tries[i].attribs == warp) {
            const int level = below_9_3();
            if (!level) break;
            if (!g_said_software) {
                g_said_software = true;
                mg_warn("egl: the graphics processor has feature level %d_%d: OpenGL ES drawn in software by WARP, slowly", level >> 12,
                        (level >> 8) & 15);
            }
        }
        /* Said before it is tried: this is the first thing ANGLE does on a device, and where a bad package would end the process. */
        mg_info("egl: asking ANGLE for a display%s%s as %s%s%s", m->whose ? " for " : "", m->whose ? m->whose : "", tries[i].name,
                get_attrib ? ", without its " : "", get_attrib ? features : "");
        if (get_attrib) {
            intptr_t attribs[24];
            size_t k = 0, n;
            for (n = 0; tries[i].attribs[n] != EGL_NONE && k + 8 < MG_COUNT(attribs); n += 2) {
                attribs[k++] = tries[i].attribs[n];
                attribs[k++] = tries[i].attribs[n + 1];
            }
            attribs[k++] = EGL_FEATURE_OVERRIDES_DISABLED_ANGLE;
            attribs[k++] = (intptr_t)k_app_features_off;
            if (features_on()) {
                attribs[k++] = EGL_FEATURE_OVERRIDES_ENABLED_ANGLE;
                attribs[k++] = (intptr_t)features_on();
            }
            attribs[k] = EGL_NONE;
            d = get_attrib(EGL_PLATFORM_ANGLE_ANGLE, m->native, attribs);
        } else {
            d = get(EGL_PLATFORM_ANGLE_ANGLE, m->native, tries[i].attribs);
        }
        if (d && init(d, &m->major, &m->minor)) {
            mg_strlcpy(m->how, tries[i].name, sizeof(m->how));
            m->d = d;
            return;
        }
        mg_warn("egl: no display%s%s as %s", m->whose ? " for " : "", m->whose ? m->whose : "", tries[i].name);
    }
}

/* ------------------------------------------ the thread that outlives the app's
 *
 * Making ANGLE's display, and asking the shell for a swap chain on its
 * device, leave things behind that belong to the thread that did it: Windows
 * keeps a hidden window for a thread that has spoken to the UI thread's
 * dispatcher or to the application's events, and the window goes when the
 * thread ends. An app may set its graphics up on a thread that then ends.
 * Unity does, and half a second later the shell's UI thread brought the whole
 * app down, inside the system, posting to a window that was no longer there.
 * So these few things are done on a thread of this layer's own, which never
 * ends; the thread that asked waits for it.
 */
typedef struct service {
    mg_lock lock;
    mg_cond wake, done;
    void (*fn)(void *);
    void *arg;
    u32 posted, finished;
    mg_thread *thread;
    const char *name;
} service;

/*
 * Three such threads: this one, and for each of the layer's displays one for hardware buffers' textures (below), which keeps
 * a context of the layer's own current, and whose jobs come from the app's graphics threads while this one may be waiting
 * for the shell.
 */
static service G_SERVICE = { MG_LOCK_INIT, MG_COND_INIT, MG_COND_INIT, 0, 0, 0, 0, 0, "graphics-service" };
static service G_BUFFERS = { MG_LOCK_INIT, MG_COND_INIT, MG_COND_INIT, 0, 0, 0, 0, 0, "graphics-buffers" };
static service G_BUFFERS_WEBVIEW = { MG_LOCK_INIT, MG_COND_INIT, MG_COND_INIT, 0, 0, 0, 0, 0, "graphics-buffers-webview" };

static MG_HOSTCB void service_main(void *p)
{
    service *s = (service *)p;
    mg_lock_acquire(&s->lock);
    for (;;) {
        void (*fn)(void *);
        void *arg;
        while (!s->fn) mg_cond_wait(&s->wake, &s->lock);
        fn = s->fn;
        arg = s->arg;
        mg_lock_release(&s->lock);
        fn(arg);
        mg_lock_acquire(&s->lock);
        s->fn = NULL;
        s->finished++;
        mg_cond_broadcast(&s->done);
    }
}

static void run_on(service *s, void (*fn)(void *), void *arg)
{
    u32 mine;
    mg_lock_acquire(&s->lock);
    if (!s->thread) s->thread = mg_thread_start(service_main, s, 512 * 1024, s->name);
    if (!s->thread) {
        mg_lock_release(&s->lock);
        fn(arg);
        return;
    }
    /* One job at a time, in the order asked. */
    while (s->fn) mg_cond_wait(&s->done, &s->lock);
    s->fn = fn;
    s->arg = arg;
    mine = ++s->posted;
    mg_cond_broadcast(&s->wake);
    while ((i32)(s->finished - mine) < 0) mg_cond_wait(&s->done, &s->lock);
    mg_lock_release(&s->lock);
}

static void on_service_thread(void (*fn)(void *), void *arg) { run_on(&G_SERVICE, fn, arg); }

/* What the shell is asked for, as jobs for that thread. */
typedef struct shell_job {
    int what;                          /* 0 attach_device, 1 acquire_target, 2 release_target */
    void *device, *texture;
    int width, height;
    bool ok;
} shell_job;

static void shell_job_run(void *p)
{
    shell_job *j = (shell_job *)p;
    const megler_run_config *run = mg_run_config();
    if (j->what == 0) j->ok = run->window.attach_device(run->window.user, j->device);
    else if (j->what == 1) j->texture = run->window.acquire_target(run->window.user, j->width, j->height);
    else run->window.release_target(run->window.user);
}

static bool shell_attach_device(void *device)
{
    shell_job j;
    memset(&j, 0, sizeof(j));
    j.what = 0;
    j.device = device;
    on_service_thread(shell_job_run, &j);
    return j.ok;
}

static void *shell_acquire_target(int width, int height)
{
    shell_job j;
    memset(&j, 0, sizeof(j));
    j.what = 1;
    j.width = width;
    j.height = height;
    on_service_thread(shell_job_run, &j);
    return j.texture;
}

static void shell_release_target(void)
{
    shell_job j;
    memset(&j, 0, sizeof(j));
    j.what = 2;
    on_service_thread(shell_job_run, &j);
}

static void make_display_job(void *p) { make_display((made_display *)p); }

bool mg_egl_display_try(char *how, size_t size)
{
    made_display m;
    memset(&m, 0, sizeof(m));
    make_display(&m);
    mg_strlcpy(how, m.how, size);
    return m.d != NULL;
}

/*
 * The version the guest is told. EGL 1.5 makes fence syncs part of EGL itself, and what is built on EGL takes 1.5 to
 * mean them: the ANGLE inside Chromium's WebView does, and then calls eglCreateSyncKHR, which it has loaded only where
 * EGL_KHR_fence_sync is named -- a call through nothing. ANGLE over Direct3D 11 says 1.5 without having fence syncs:
 * the guest is told 1.4 then, as most Android devices say.
 */
static void tell_version(const char *extensions, const char *version)
{
    const char *rest = version ? strchr(version, ' ') : NULL;
    g_told_minor = g_minor;
    g_told_version[0] = 0;
    if (g_major == 1 && g_minor >= 5 && !(extensions && strstr(extensions, "EGL_KHR_fence_sync"))) {
        g_told_minor = 4;
        snprintf(g_told_version, sizeof(g_told_version), "1.4%s", rest ? rest : "");
        mg_info("egl: told as EGL 1.4: this EGL %d.%d has no fence syncs (EGL_KHR_fence_sync)", g_major, g_minor);
    }
}

/* ------------------------------------------------------------- ANGLE's programs kept on disk */

/*
 * EGL_ANDROID_blob_cache on the app's display: ANGLE hands over each program it links -- its shaders translated to HLSL
 * and compiled by d3dcompiler, which on the phone takes tens to hundreds of milliseconds a program -- and asks for it
 * again before it links the same one. On Android the system's EGL keeps those for every app (its shader cache); here no
 * one did, and every start of a game or of a map compiled every shader again. Each entry is a file of the app's data,
 * angle-cache\<the key's hash>.blob: "MGBC", the key's and the value's sizes, the key (compared, as two keys may share a
 * hash), the value. Written beside, then renamed over. At most BLOB_CACHE_MAX bytes: past that the folder is emptied
 * and fills again. The WebView's display is left to Chromium, which keeps its own.
 */
typedef intptr_t blob_size;
typedef void (*fn_set_blob)(const void *key, blob_size key_size, const void *value, blob_size value_size);
typedef blob_size (*fn_get_blob)(const void *key, blob_size key_size, void *value, blob_size value_size);
typedef void (*fn_set_blob_funcs)(EGLDisplay, fn_set_blob, fn_get_blob);
#define BLOB_CACHE_MAX (48u << 20)
static mg_lock g_blob_lock = MG_LOCK_INIT;
static char g_blob_dir[600];
static u64 g_blob_bytes;
static bool g_blob_counted;
static volatile i32 g_blob_hits, g_blob_misses, g_blob_stores;

static u64 blob_hash(const void *key, blob_size size)
{
    const u8 *p = (const u8 *)key;
    u64 h = 1469598103934665603ull;
    blob_size i;
    for (i = 0; i < size; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

static void blob_path(char *out, size_t size, const void *key, blob_size key_size)
{
    snprintf(out, size, "%s/%016llx.blob", g_blob_dir, (unsigned long long)blob_hash(key, key_size));
}

static MG_HOSTCB void blob_count_one(const char *name, bool is_dir, void *user)
{
    char path[700];
    mg_stat st;
    (void)user;
    if (is_dir) return;
    snprintf(path, sizeof(path), "%s/%s", g_blob_dir, name);
    if (mg_path_stat(path, &st, NULL)) g_blob_bytes += st.size;
}

static MG_HOSTCB void blob_remove_one(const char *name, bool is_dir, void *user)
{
    char path[700];
    if (is_dir || (!user && !strcmp(name, "angle.stamp"))) return;       /* (user: the stamp too, blob_stamp_check) */
    snprintf(path, sizeof(path), "%s/%s", g_blob_dir, name);
    mg_path_remove(path, NULL);
}

/*
 * A shader an ANGLE without angle/0009-d3d-shader-cache.patch kept (features_on: cacheCompiledShader): ANGLE's values are
 * gzip, and its shaders begin with the front end's identifier, 0x12345678 where that patch's ANGLE writes "MGD1". Such an
 * ANGLE keeps only the front end's part of a shader, and loading one ended the process (ShaderD3D::load, UNREACHABLE()):
 * those are neither kept nor handed back, and the shader is translated again, as without the feature. Read from the first
 * four bytes inflated; a program, or a damaged value, is not one.
 */
static volatile bool g_blob_said_unloadable;

static bool blob_unloadable(const void *value, blob_size size)
{
    const u8 *v = (const u8 *)value;
    u8 head[4] = { 0, 0, 0, 0 };
    z_stream z;
    bool old;
    if (!v || size < 18 || v[0] != 0x1f || v[1] != 0x8b) return false;
    memset(&z, 0, sizeof(z));
    if (inflateInit2(&z, 16 + MAX_WBITS) != Z_OK) return false;
    z.next_in = (Bytef *)v;
    z.avail_in = (uInt)size;
    z.next_out = head;
    z.avail_out = sizeof(head);
    inflate(&z, Z_SYNC_FLUSH);
    old = z.avail_out == 0 && head[0] == 0x78 && head[1] == 0x56 && head[2] == 0x34 && head[3] == 0x12;
    inflateEnd(&z);
    if (old && !g_blob_said_unloadable) {
        g_blob_said_unloadable = true;
        mg_warn("egl: this ANGLE keeps its translated shaders without their Direct3D part (built without "
                "angle/0009-d3d-shader-cache.patch): they are not kept or loaded, and every context translates them again");
    }
    return old;
}

static blob_size blob_get(const void *key, blob_size key_size, void *value, blob_size value_size)
{
    char path[700];
    size_t size = 0;
    u8 *data;
    u32 ks, vs;
    blob_size found = 0;
    if (!key || key_size <= 0) return 0;
    blob_path(path, sizeof(path), key, key_size);
    mg_lock_acquire(&g_blob_lock);
    data = mg_file_read_all(path, &size);
    mg_lock_release(&g_blob_lock);
    if (data && size >= 12 && !memcmp(data, "MGBC", 4)) {
        memcpy(&ks, data + 4, 4);
        memcpy(&vs, data + 8, 4);
        if ((blob_size)ks == key_size && 12ull + ks + vs == size && !memcmp(data + 12, key, (size_t)ks)
            && !blob_unloadable(data + 12 + ks, (blob_size)vs)) {
            found = (blob_size)vs;
            /* Asked with room enough, it is copied; asked with less (or none), its size alone is the answer. */
            if (value && value_size >= found) memcpy(value, data + 12 + ks, vs);
        }
    }
    free(data);
    if (found && value) {
        i32 n = mg_atomic_add(&g_blob_hits, 1);
        if (n == 1 || n == 10 || n == 100 || n == 1000)
            mg_info("egl: ANGLE's cache of programs and shaders: %d found there, %d not, %d kept", (int)n, (int)g_blob_misses, (int)g_blob_stores);
    } else if (!found) {
        /* (And the misses at the same counts: a program asked for and not there is one d3dcompiler compiles now.) */
        i32 n = mg_atomic_add(&g_blob_misses, 1);
        if (n == 1 || n == 10 || n == 100 || n == 1000)
            mg_info("egl: ANGLE's cache of programs and shaders: %d not there (compiled now), %d found, %d kept", (int)n, (int)g_blob_hits, (int)g_blob_stores);
    }
    return found;
}

void mg_egl_blob_counts(int *found, int *missed, int *kept)
{
    if (found) *found = (int)g_blob_hits;
    if (missed) *missed = (int)g_blob_misses;
    if (kept) *kept = (int)g_blob_stores;
}

static void blob_set(const void *key, blob_size key_size, const void *value, blob_size value_size)
{
    char path[700], next[720];
    u8 *data;
    u32 ks = (u32)key_size, vs = (u32)value_size;
    size_t size;
    if (!key || key_size <= 0 || !value || value_size <= 0 || (u64)key_size + (u64)value_size > BLOB_CACHE_MAX / 4) return;
    if (blob_unloadable(value, value_size)) return;
    size = 12 + (size_t)ks + vs;
    data = (u8 *)malloc(size);
    if (!data) return;
    memcpy(data, "MGBC", 4);
    memcpy(data + 4, &ks, 4);
    memcpy(data + 8, &vs, 4);
    memcpy(data + 12, key, ks);
    memcpy(data + 12 + ks, value, vs);
    blob_path(path, sizeof(path), key, key_size);
    snprintf(next, sizeof(next), "%s.new", path);
    mg_lock_acquire(&g_blob_lock);
    if (!g_blob_counted) {
        g_blob_counted = true;
        g_blob_bytes = 0;
        mg_path_list(g_blob_dir, blob_count_one, NULL, NULL);
    }
    if (g_blob_bytes + size > BLOB_CACHE_MAX) {
        mg_info("egl: ANGLE's program cache reached %u MB: emptied, to fill again", (unsigned)(g_blob_bytes >> 20));
        mg_path_list(g_blob_dir, blob_remove_one, NULL, NULL);
        g_blob_bytes = 0;
    }
    if (mg_file_write_all(next, data, size) && mg_path_rename(next, path, NULL)) {
        i32 n = mg_atomic_add(&g_blob_stores, 1);
        g_blob_bytes += size;
        if (n == 1 || n == 10 || n == 100 || n == 1000)
            mg_info("egl: ANGLE's cache of programs and shaders: %d kept, %u KB in all", (int)n, (unsigned)(g_blob_bytes >> 10));
    } else {
        mg_path_remove(next, NULL);
    }
    mg_lock_release(&g_blob_lock);
    free(data);
}

/*
 * The cache is ANGLE's own: what it keeps is what this build of it translated and compiled, under keys of ANGLE's upstream
 * version, which Megler's patches (angle/*.patch) leave as it is -- a patch that changes the HLSL a shader is translated
 * to, or a program's, would find the old ones there and use them (angle/0009: translated shaders are kept too). So the
 * folder says which libGLESv2.dll filled it, angle.stamp: its link time and size from its PE header, in memory where it
 * is loaded; another ANGLE, or a folder without it (0.1.0.891 and before), and the folder is emptied first. Mesa's
 * freedreno keeps nothing here this way.
 */
/* Which libGLESv2.dll of ANGLE's this is, "libGLESv2.dll <link time> <size>"; false where the process's OpenGL ES is not one. */
static bool angle_dll_stamp(char *out, size_t size)
{
    const u8 *base = (const u8 *)g_lib_gles;
    u32 pe = 0, stamp = 0, image = 0;
#if MG_CORE_ELF && MG_ARCH_ARM64
    /* GraphicsBridge returns an opaque library token, not a mapped PE image.
     * Without a driver stamp this guest cannot safely reuse ANGLE program binaries. */
    if (!strcmp(mg_host_name(), "win32-x64-arm64-translated")) return false;
#endif
    if (!base || g_provider || g_mesa_loaded || base[0] != 'M' || base[1] != 'Z') return false;
    memcpy(&pe, base + 0x3c, 4);
    if (pe < 0x40 || pe > 4096 || memcmp(base + pe, "PE\0\0", 4)) return false;
    memcpy(&stamp, base + pe + 8, 4);                         /* IMAGE_FILE_HEADER.TimeDateStamp */
    memcpy(&image, base + pe + 24 + 56, 4);                   /* IMAGE_OPTIONAL_HEADER.SizeOfImage */
    snprintf(out, size, "libGLESv2.dll %08x %u", (unsigned)stamp, (unsigned)image);
    return true;
}

static void blob_stamp_check(void)
{
    char path[700], want[80], *have;
    size_t n = 0, w;
    if (!angle_dll_stamp(want, sizeof(want))) return;
    w = strlen(want);
    snprintf(path, sizeof(path), "%s/angle.stamp", g_blob_dir);
    have = (char *)mg_file_read_all(path, &n);
    if (!have || n != w || memcmp(have, want, n)) {
        if (have) mg_info("egl: ANGLE's cache was kept by another ANGLE (%.*s; now %s): emptied", (int)(n < 60 ? n : 60), have, want);
        mg_path_list(g_blob_dir, blob_remove_one, (void *)1, NULL);
        mg_file_write_all(path, want, w);
    }
    free(have);
}

/*
 * The app's display given the cache, before its first context is made (g_eglCreateContext): a program is linked in a
 * context, and the functions may be given a display once. Tried until a display that has the extension takes them.
 */
static volatile bool g_blob_started;
static mg_lock g_blob_start_lock = MG_LOCK_INIT;
static EGLDisplay display(void);

static void blob_cache_offer(EGLDisplay d)
{
    fn_set_blob_funcs set;
    fn_query_string qs;
    const char *data = megler_data_dir(), *extensions;
    if (g_blob_started || !d || d != display() || !data || !*data) return;
    mg_lock_acquire(&g_blob_start_lock);
    qs = A(fn_query_string, "eglQueryString");
    extensions = qs ? qs(d, EGL_EXTENSIONS) : NULL;
    set = A(fn_set_blob_funcs, "eglSetBlobCacheFuncsANDROID");
    if (!g_blob_started && extensions && strstr(extensions, "EGL_ANDROID_blob_cache") && set && !mg_flag("no-angle-cache")) {
        snprintf(g_blob_dir, sizeof(g_blob_dir), "%s/angle-cache", data);
        if (!mg_path_mkdirs(g_blob_dir)) {
            mg_warn("egl: no folder for ANGLE's program cache (%s): its programs are compiled at each start", g_blob_dir);
        } else {
            blob_stamp_check();
            set(d, blob_set, blob_get);
            g_blob_started = true;
            mg_info("egl: ANGLE's programs kept in %s (EGL_ANDROID_blob_cache), at most %u MB", g_blob_dir, BLOB_CACHE_MAX >> 20);
        }
    }
    mg_lock_release(&g_blob_start_lock);
}

/* The display, initialised; NULL when ANGLE cannot make one. */
static EGLDisplay display(void)
{
    if (g_initialized) return g_display;
    mg_lock_acquire(&g_egl_lock);
    if (!g_initialized) {
        made_display m;
        u32 combined_before = 0, combined_after = 0;
        u64 combined_bytes_before = mg_host_combined_bytes(&combined_before), combined_bytes_after;
        memset(&m, 0, sizeof(m));
        /* The flag "no-egl": there is no display, as on a device ANGLE cannot run on. */
        if (!mg_flag("no-egl")) on_service_thread(make_display_job, &m);
        /*
         * (What ANGLE's own Direct3D device took of the graphics driver's write-combined blocks as it was made: Facebook's
         * 950 had seven of 32 MB, 238 MB of its addresses, and made a display it drew nothing with.)
         */
        combined_bytes_after = mg_host_combined_bytes(&combined_after);
        if (combined_after || combined_before)
            mg_info("egl: the graphics driver's write-combined memory as ANGLE's display was made: %u blocks, %u MB (%u, %u MB before)",
                    (unsigned)combined_after, (unsigned)(combined_bytes_after >> 20), (unsigned)combined_before, (unsigned)(combined_bytes_before >> 20));
        g_display = m.d;
        g_major = m.major;
        g_minor = m.minor;
        mg_strlcpy(g_how, m.how, sizeof(g_how));
        if (g_display) {
            fn_query_display_attrib qd = A(fn_query_display_attrib, "eglQueryDisplayAttribEXT");
            fn_query_device_attrib qv = A(fn_query_device_attrib, "eglQueryDeviceAttribEXT");
            intptr_t device = 0, d3d = 0;
            if (qd && qv && qd(g_display, EGL_DEVICE_EXT, &device) && device && qv((void *)device, EGL_D3D11_DEVICE_ANGLE, &d3d)) {
                g_d3d_device = (void *)d3d;
                g_d3d_level = mg_host_d3d11_feature_level(g_d3d_device);
            }
            mg_info("egl: ANGLE display as %s, EGL %d.%d, Direct3D feature level %d_%d", g_how, g_major, g_minor, g_d3d_level >> 12, (g_d3d_level >> 8) & 15);
            {
                bool offsets = false, partial = false;
                if (mg_host_d3d11_options(g_d3d_device, &offsets, &partial))
                    mg_info("egl: the driver's Direct3D 11.1: constant buffers at an offset %s, updated in part %s%s", offsets ? "yes" : "no", partial ? "yes" : "no",
                            offsets ? "" : " (ANGLE makes a buffer of its own for each range of a uniform buffer bound)");
            }
            {
                fn_query_string qs = A(fn_query_string, "eglQueryString");
                const char *ext = qs ? qs(g_display, EGL_EXTENSIONS) : NULL;
                size_t n = ext ? strlen(ext) : 0, at = 0;
                while (at < n) {
                    size_t take = n - at > 700 ? 700 : n - at;
                    mg_info("egl extensions: %.*s", (int)take, ext + at);
                    at += take;
                }
                tell_version(ext, qs ? qs(g_display, EGL_VERSION) : NULL);
            }
        } else {
            mg_err("egl: ANGLE could not make a display");
        }
        g_initialized = true;
    }
    mg_lock_release(&g_egl_lock);
    return g_display;
}

/*
 * The WebView's display. ANGLE's Direct3D 11 renderer belongs to a display and serves every context made on it with one
 * state manager, which keeps what was last bound and set (the vertex array, the framebuffer, the program, the pipeline's
 * states), and with its device's one immediate context. It counts on that display's contexts taking turns: eglMakeCurrent
 * makes a context current, which resets those caches and marks the whole state of the context now current to be set again.
 * Two threads that each keep a context of the same display current and draw take no turns. Neither makes current again;
 * each draws with what the other left bound, and both use the immediate context, which is not made for two threads, at
 * once -- ANGLE as gecko-w10m builds it gives each context that shares nothing a lock of its own, and lets them. A game
 * drawing while the WebView's Chromium draws on its GPU thread is that: Asphalt 9 ended in glDrawElements, ANGLE reading the
 * vertex array through a null pointer the other context's eglMakeCurrent had left, a second and a half after the WebView of
 * an ad page started (package 276). So Chromium's code has a display of its own. ANGLE makes another display for another
 * native display: EGL_D3D11_ONLY_DISPLAY_ANGLE, which beside a Direct3D 11 renderer asked for by name says nothing more,
 * and the display comes with a renderer, a state manager and a Direct3D device of its own. Which code is Chromium's is
 * told by where eglGetDisplay is called from: libwebviewchromium.so. Where ANGLE cannot make it, the WebView shares the
 * app's display, as before.
 */
#define EGL_D3D11_ONLY_DISPLAY_ANGLE ((void *)(mg_addr)-3)
static EGLDisplay g_webview_display;
static bool g_webview_initialized;

static EGLDisplay webview_display(void)
{
    if (g_webview_initialized) return g_webview_display;
    if (!display()) return NULL;
    mg_lock_acquire(&g_egl_lock);
    if (!g_webview_initialized) {
        made_display m;
        memset(&m, 0, sizeof(m));
        m.whose = "the WebView";
        m.native = EGL_D3D11_ONLY_DISPLAY_ANGLE;
        on_service_thread(make_display_job, &m);
        if (m.d && m.d != g_display) {
            g_webview_display = m.d;
            mg_info("egl: the WebView's Chromium draws on a display of its own (%s, with a Direct3D device of its own), not on the app's", m.how);
        } else {
            mg_warn("egl: no display of its own for the WebView's Chromium: it draws on the app's");
        }
        g_webview_initialized = true;
    }
    mg_lock_release(&g_egl_lock);
    return g_webview_display;
}

/* Whether a display is one of the layer's: the app's or the WebView's. */
static bool ours(EGLDisplay d) { return d && (d == display() || (g_webview_initialized && d == g_webview_display)); }

/* Which of the layer's displays a display is: 1 the WebView's, 0 the app's (or one that is neither). */
static int which_display(EGLDisplay d) { return d && g_webview_initialized && d == g_webview_display ? 1 : 0; }

/*
 * Whether the WebView's Chromium is given that display of its own: only with the flag webview-own-display (or a test's
 * mg_egl_webview_own_display). Since the turns below, two threads' contexts of one display drawing at once are made to take
 * turns, which is what the WebView's own display was for; and a display of its own is a Direct3D device of its own, with
 * its own heaps of graphics memory in the process's 2 GB: Spotify's WebView, drawn on the graphics processor through the
 * draw functor (drivers/mg_java_webview.c), took 225 MB of addresses within seconds of making it, its largest free stretch
 * went from 279 MB to 62, and Chromium ended asking for 120 MB in one piece (package 555). So it shares the app's.
 */
static i32 g_webview_own = -1;

void mg_egl_webview_own_display(bool on) { g_webview_own = on ? 1 : 0; }

void *mg_egl_display_for_library(const char *name)
{
    if (g_webview_own < 0) g_webview_own = mg_flag("webview-own-display") ? 1 : 0;
    if (name && g_webview_own > 0 && strstr(name, "libwebviewchromium")) {
        EGLDisplay w = webview_display();
        if (w) return w;
    }
    return display();
}

void *mg_egl_webview_display(void) { return webview_display(); }

/* --------------------------------------------------------------- surfaces */

/*
 * The app's window surfaces. On the window a driver made for the app's whole surface, a surface is EGL's own, over the
 * shell's texture. On a window of someone else's -- a SurfaceView's, which native code had from ANativeWindow_fromSurface
 * (drivers/mg_java_ndk.c) -- it is the window's own (`native`, mg_nwindow_ops), and what the app is given as its EGLSurface is
 * this entry: the surface of EGL's that it stands for is another once the window has been resized (a swap after the size
 * changed makes a new one, as Android's next buffer has the window's new size), so every EGL call that takes one is given the
 * one it stands for now (real_of), and eglGetCurrentSurface gives the app's back.
 */
/*
 * A window surface of native code's on Mesa whose frames go to the shell by their textures (megler_gfx_host.window_frame,
 * mesa_ring_swap): three pbuffers taking turns under the app's one handle, as a window's own surface stands for one of EGL's.
 */
typedef struct mesa_ring {
    EGLDisplay d;
    EGLSurface pb[3];
    void *share[3];                    /* each one's Direct3D texture, as a DXGI shared handle */
    void *fence[3];                    /* EGL_KHR_fence_sync after the frame drawn in it; NULL: none */
    int cur, prev;                     /* drawn into now; swapped last (-1: none yet) */
    int width, height;
    bool shell;                        /* the shell takes the frames; false: read back (mesa_present) from the current one */
    u64 frames;
} mesa_ring;

typedef struct surface {
    EGLSurface handle;                 /* what the app was given: EGL's own surface, or this entry for a window's own */
    mg_nwindow *window;
    int width, height;
    bool from_host;                    /* its texture is the shell's */
    mesa_ring *ring;                   /* a NativeActivity's window on Mesa, shown from the pbuffers' textures; then native is it too */
    void *native;                      /* the window's own surface (mg_nwindow_ops.egl_create); NULL for one of EGL's */
    int current;                       /* a window's own: the threads it is current on, as draw and as read, each counted */
    bool doomed;                       /* eglDestroySurface came while it was current: it ends once the last thread lets it go */
} surface;
static surface g_surfaces[16];
static mg_lock g_surfaces_lock = MG_LOCK_INIT;
#if !MG_MOBILE_GRAPHICS
/* Serializes the ANGLE surface that owns the shell's single window target. */
static mg_lock g_host_target_lock = MG_LOCK_INIT;
static surface *g_host_target_owner;
#endif
/* The windows' own surfaces current on this thread, as the app named them (eglMakeCurrent's draw and read). */
static MG_THREAD_LOCAL surface *t_draw, *t_read;
static void mesa_ring_free(mesa_ring *r);
static bool mesa_ring_swap(mesa_ring *r);
static mesa_ring *mesa_ring_make(EGLDisplay d, EGLConfig config, int width, int height);
static bool has_ext(const char *list, const char *name);

static surface *surface_of(EGLSurface s)
{
    size_t i;
    surface *found = NULL;
    if (!s) return NULL;
    mg_lock_acquire(&g_surfaces_lock);
    for (i = 0; i < MG_COUNT(g_surfaces) && !found; i++)
        if (g_surfaces[i].handle == s) found = &g_surfaces[i];
    mg_lock_release(&g_surfaces_lock);
    return found;
}

/* The entry a handle is, when it is one of the windows' own surfaces (the app's handle is the entry's address). */
static surface *window_surface(EGLSurface h)
{
    mg_addr at = (mg_addr)h, base = (mg_addr)g_surfaces;
    surface *s;
    if (at < base || at >= base + sizeof(g_surfaces) || (at - base) % sizeof(surface)) return NULL;
    s = (surface *)h;
    return s->native && s->handle == h ? s : NULL;
}

/* The surface of EGL's that a window's own stands for now, and its size. */
static EGLSurface window_real(surface *s, int *width, int *height)
{
    if (s->ring) {
        if (width) *width = s->ring->width;
        if (height) *height = s->ring->height;
        return s->ring->pb[s->ring->cur];
    }
    return (EGLSurface)s->window->ops->egl_handle(s->native, width, height);
}

/*
 * What there was as a call was refused for want of memory (EGL_BAD_ALLOC) or with the context lost, said the first few
 * times: whether ANGLE's Direct3D device is still there, the memory in use, the addresses left, the graphics memory. The
 * error alone does not tell a device removed over a suspension from a Direct3D with no room (an Adreno's takes addresses 32 MB
 * at a time, so 300 MB free in stretches of 18 are none): Age of History II's surface was refused as the app came back
 * with 1.2 GB in use, and its log could not say which it was.
 */
static void state_text(char *text, size_t size)
{
    u32 free_mb = 0, largest = 0, reserved = 0, committed = 0, used = 0, budget = 0, gone;
    size_t at;
    gone = mg_egl_device_removed();
    if (gone) at = (size_t)snprintf(text, size, "the Direct3D device has been removed (0x%x)", (unsigned)gone);
    else at = (size_t)snprintf(text, size, "the Direct3D device %s", g_d3d_device ? "is there" : "is not known");
    if (at < size)
        at += (size_t)snprintf(text + at, size - at, "; memory: %u MB in use of %u", (unsigned)(mg_mem_usage() >> 20), (unsigned)(mg_mem_limit() >> 20));
    if (mg_host_address_space(&free_mb, &largest, &reserved, &committed) && at < size)
        at += (size_t)snprintf(text + at, size - at, ", addresses %u MB free (the largest stretch %u), %u committed", (unsigned)free_mb, (unsigned)largest,
                               (unsigned)committed);
    if (mg_egl_gpu_memory(&used, &budget) && at < size) snprintf(text + at, size - at, ", graphics memory %u of %u MB", (unsigned)used, (unsigned)budget);
}

static void refused_state(EGLint e)
{
    static volatile i32 said;
    char text[320];
    if ((e != EGL_BAD_ALLOC && e != EGL_CONTEXT_LOST) || mg_atomic_add(&said, 1) > 5) return;
    state_text(text, sizeof(text));
    mg_warn("egl: as it was refused, %s", text);
}

/* ------------------------------------------------------------ a lost device
 *
 * Mesa's freedreno (mesa_load) draws through one D3DKMT device a process, its D3DKMT core's (drivers/mesa-arm32/src/src/
 * fdkmt). When the kernel resets it -- the GPU hung on a submit, or faulted -- every submit after is refused, and Mesa knows
 * nothing of it: its GL goes on, its fences of the refused submits never pass, so nothing those submits used is ever free
 * for use again, and each frame takes new memory. Royal Revolt 2 on a Lumia 950 XL's Adreno 430 (0.1.0.826): the GPU hung
 * on the game's first frame, the kernel reset the device 2.6 s later, and the game went on at 55 frames a second into it,
 * every submit refused, the process 100 MB larger every 10 s -- 4 MB heap blocks of Mesa's, 240 of them -- until it had no
 * addresses left. Mesa says nothing to the app either: its d3dkmt backend counts no faults (glGetGraphicsResetStatus says
 * none).
 *
 * So what Mesa writes on its standard error is watched (mesa_load, mg_host_stderr_watch): the core's line "device lost"
 * (Megler's, at the first refused submit, with the device's execution state), a SubmitCommand it says the kernel refused with
 * the device gone, or -- the core saying neither -- Mesa's own "fd_kmt_submit failed: -5" three times. From then on the app's
 * contexts are lost, as Android's are after a reset of the graphics processor: eglSwapBuffers and eglMakeCurrent of a
 * context say EGL_CONTEXT_LOST, glGetGraphicsResetStatus GL_UNKNOWN_CONTEXT_RESET, and a thread's context is let go of at
 * its next eglSwapBuffers, eglMakeCurrent, glGetError or glGetGraphicsResetStatus (mg_egl_lost_take_current), so that its
 * calls go nowhere from then on -- Mesa's functions with no context do nothing -- and nothing more is submitted; glGetError
 * says GL_CONTEXT_LOST once to such a thread. Those are the calls the app makes through Megler's own code on Mesa: its other
 * calls may go to Mesa straight -- the thunks (turns, below) are left out by the flag no-gl-turns, in a build without guest
 * code, and on Mesa itself as LV has it (lv-1130, cbea0b5e) -- so a frame's draws until its swap still reach Mesa, and are
 * refused there. A new context would draw
 * into the same device (Mesa has no other to make: its screen is the process's), so it is refused (EGL_BAD_ALLOC), and the
 * app, which cannot draw again, is ended mg_egl_lost_grace_ns later with the reason, unless it has ended itself (a
 * GLSurfaceView's thread throws as Android's does when its context cannot be made again: mg_java_gl.c).
 */
static volatile i32 g_lost;             /* the NTSTATUS that told of it, or 1; 0 while nothing is lost */
static volatile i32 g_lost_state = -1;  /* the device's execution state then (D3DKMT_DEVICEEXECUTION_*), -1 not said */
static volatile i32 g_lost_eio;         /* Mesa's refused submits seen, where the core said nothing more */
static volatile i32 g_lost_core_said;   /* the core said what the kernel said of a refused submit: its word goes */
static volatile i32 g_lost_refused;     /* calls of the app's refused since */
static volatile i32 g_lost_gen;         /* counted up as a loss is forgotten (mg_egl_set_provider): an older end is not done */
static char g_lost_why[200];
static MG_THREAD_LOCAL bool t_lost_error; /* glGetError owes this thread GL_CONTEXT_LOST: its context was let go of for the loss */
u64 mg_egl_lost_grace_ns = 10000000000ull;

u32 mg_egl_lost(void) { return (u32)g_lost; }

static const char *execution_state_text(int state)
{
    switch (state) {
    case 1: return "active";
    case 2: return "reset";
    case 3: return "hung";
    case 4: return "stopped";
    case 5: return "out of memory";
    case 6: return "a DMA fault";
    case 7: return "a page fault in its DMA";
    default: return "its state not said";
    }
}

/* The number in hexadecimal after `key` in `line`; false where there is none. */
static bool hex_after(const char *line, const char *key, u32 *out)
{
    const char *p = strstr(line, key);
    char *end;
    unsigned long v;
    if (!p) return false;
    p += strlen(key);
    v = strtoul(p, &end, 16);
    if (end == p) return false;
    *out = (u32)v;
    return true;
}

/* The app ended once the loss has been a while: whatever it does, nothing more is drawn in this process. */
static MG_HOSTCB void lost_end_main(void *arg)
{
    const i32 gen = (i32)(mg_addr)arg;
    char why[400];
    mg_sleep_ns(mg_egl_lost_grace_ns);
    if (g_lost_gen != gen || !g_lost) return;
    snprintf(why, sizeof(why), "Mesa's graphics device was lost (%s) and nothing more can be drawn with it in this process: the app was told "
             "(EGL_CONTEXT_LOST) and is ended. With its Graphics setting on ANGLE it draws through Direct3D instead.", g_lost_why);
    mg_warn("egl: %.1f s after Mesa's device was lost, %d call%s of the app's refused since: %s%s", (double)mg_egl_lost_grace_ns / 1e9,
            (int)g_lost_refused, g_lost_refused == 1 ? "" : "s", why, mg_run_active() ? "" : " (no app runs here: nothing to end)");
    mg_run_stop_because(why);
}

static void lost_found(u32 status, int state, const char *how)
{
    char text[320];
    if (mg_atomic_cas(&g_lost, 0, (i32)(status ? status : 1u)) != 0) return;
    g_lost_state = state;
    if (state >= 0) snprintf(g_lost_why, sizeof(g_lost_why), "%s: 0x%08x, the device %s", how, (unsigned)status, execution_state_text(state));
    else if (status) snprintf(g_lost_why, sizeof(g_lost_why), "%s: 0x%08x", how, (unsigned)status);
    else snprintf(g_lost_why, sizeof(g_lost_why), "%s", how);
    state_text(text, sizeof(text));
    mg_warn("egl: Mesa's graphics device is lost (%s): nothing it submits runs, and what a refused submit used is never free again. "
            "The app's contexts are lost, as on Android after a GPU reset: EGL_CONTEXT_LOST at the next eglSwapBuffers or eglMakeCurrent, "
            "GL_UNKNOWN_CONTEXT_RESET from glGetGraphicsResetStatus; a thread's context is let go of at its next swap or glGetError, "
            "a new one is refused (Mesa has no other device in this process), and the app is ended in %.0f s unless it ends itself; %s", g_lost_why,
            (double)mg_egl_lost_grace_ns / 1e9, text);
    {
        mg_thread *t = mg_thread_start(lost_end_main, (void *)(mg_addr)g_lost_gen, 256 * 1024, "graphics-lost");
        if (t) mg_thread_detach(t);
        else mg_warn("egl: no thread to end the app with Mesa's device lost: it runs on, drawing nothing");
    }
}

void mg_egl_mesa_said(const char *line)
{
    const char *at;
    u32 status = 0;
    if (!line) return;
    /*
     * Mesa's core found no room for a buffer ("fdkmt: alloc FAIL first" and "... retry", with the kernel's status): the address
     * map, what holds the addresses and what cut them up, at most twice a minute (mg_host_address_map). A buffer of the kernel
     * driver's is a range of the process's addresses on the phones', and Asphalt 9 ended for want of 40 MB of them in one
     * stretch with 238 MB free (0.1.0.836), where nothing said what lay between the stretches.
     */
    if (strstr(line, "fdkmt: alloc FAIL")) mg_host_address_map("Mesa's core found no room for a buffer", false);
    if (g_lost) return;
    /* "device lost (<status>): execution state <n> ...", at the first refused submit, and "device lost for good (...)" as the
       core (megler-0031's side) gives the device up. */
    if ((at = strstr(line, "fdkmt: device lost")) != NULL && (at = strchr(at, '(')) != NULL && hex_after(at, "(", &status)) {
        const char *st = strstr(line, "execution state ");
        const int state = st ? atoi(st + 16) : -1;
        g_lost_core_said = 1;
        /* (Active: the submit was refused for something else, and the device runs on.) */
        if (state != 1) lost_found(status, state, "a submit of Mesa's refused");
        return;
    }
    if (strstr(line, "fdkmt: ") && strstr(line, "SubmitCommand(") && hex_after(line, ") failed: ", &status)) {
        g_lost_core_said = 1;
        /* STATUS_GRAPHICS_GPU_EXCEPTION_ON_DEVICE, STATUS_DEVICE_REMOVED. */
        if (status == 0xC01E0200u || status == 0xC00002B6u) lost_found(status, -1, "a submit of Mesa's refused");
        return;
    }
    /* (Only where the core says nothing of its refused submits -- LV's own, without Megler's report: a refusal the core
       found the device active through, out of memory say, is no loss.) */
    if (strstr(line, "fd_kmt_submit failed: -5") && !g_lost_core_said && mg_atomic_add(&g_lost_eio, 1) == 3)
        lost_found(0, -1, "Mesa's submits refused three times (EIO)");
}

void mg_egl_lost_refused(const char *what)
{
    const i32 n = mg_atomic_add(&g_lost_refused, 1);
    if (n == 1 || n == 10 || n == 100 || n == 1000 || n == 10000 || n == 100000)
        mg_warn("egl: %d call%s of the app's refused since Mesa's device was lost (the last: %s)", (int)n, n == 1 ? "" : "s", what);
}

static void lost_forget(void)
{
    mg_atomic_add(&g_lost_gen, 1);
    g_lost_state = -1;
    g_lost_eio = 0;
    g_lost_core_said = 0;
    g_lost_refused = 0;
    g_lost_why[0] = 0;
    t_lost_error = false;
    mg_atomic_xchg(&g_lost, 0);
}

/*
 * glGetGraphicsResetStatus (and its EXT and KHR names): the first times a context of the app's says it was reset, with what
 * there was then, as for a refused call above; and how many times it has been said, now and then. ANGLE says so for a
 * Direct3D device removed, and -- for a context made to be lost on a reset, as Chromium's are -- after any GL_OUT_OF_MEMORY
 * of the context's own (its frontend feature loseContextOnOutOfMemory), with the device there: on the app's display no more
 * (k_app_features_off), where such an error is now said by w_get_error, below. Chrome 158's GPU contexts were
 * lost on 0.1.0.778, and each new one as it was made, 8322 in 30 s, its page standing still, and nothing in the log said
 * which it was (HP Elite x3: three copies of libchrome.so in the process then, its largest free stretch of addresses 9 MB).
 *
 * And which context it is: the app's how-manieth, how long ago it was made, and how many the app has made in all. Chrome's own
 * ANGLE draws over this EGL and runs its contexts on one of ours (DisplayEGL's renderer: its display's, made as the display is
 * initialized, for Chrome's default virtualization group), so a context of Chrome's made anew can be one of ours made long
 * before: on 0.1.0.793 every SharedContextState Chrome made after a loss said 0x8255 at once, 31000 times in 22 minutes, and
 * the log could not tell an old context of ours asked again from a new one born lost.
 */
typedef u32 (*fn_gl_reset_status)(void);
static fn_gl_reset_status h_reset_status[3];
static const char *const k_reset_status[3] = { "glGetGraphicsResetStatus", "glGetGraphicsResetStatusEXT", "glGetGraphicsResetStatusKHR" };
static void live_said(char *out, size_t n);

static u32 reset_said(u32 status)
{
    static volatile i32 said;
    char text[320], which[160];
    i32 n;
    if (!status) return status;
    n = mg_atomic_add(&said, 1);
    if (n <= 3) {
        state_text(text, sizeof(text));
        live_said(which, sizeof(which));
        mg_warn("gl: a context of the app's says it was reset (glGetGraphicsResetStatus 0x%x: %s); %s; %s", (unsigned)status,
                status == 0x8253 ? "guilty" : status == 0x8254 ? "innocent" : status == 0x8255 && g_lost ? "unknown: Mesa's device was lost, which "
                "its driver does not count" : status == 0x8255 ? "unknown, as ANGLE says after a device removed or a GL_OUT_OF_MEMORY of a "
                "context lost on a reset" : "?", text, which);
    } else if (n == 10 || n == 100 || n == 1000 || n == 10000 || n == 100000) {
        live_said(which, sizeof(which));
        mg_warn("gl: contexts of the app's have said %d times that they were reset (the last: %s)", (int)n, which);
    }
    return status;
}
/*
 * With Mesa's device lost ("a lost device", above) the calling thread's context is let go of first -- this wrapper is Megler's
 * own code the app's call runs through on Mesa too, where its other calls go to Mesa straight -- and a reset is said where
 * Mesa says none (its d3dkmt backend counts no faults).
 */
#if MG_MOBILE_GRAPHICS
static u32 reset_or_lost(fn_gl_reset_status fn)
{
    u32 status;
    if (g_lost) mg_egl_lost_take_current();
    status = fn();
    return !status && g_lost ? 0x8255u : status;
#else
static void mesa_d3d12_note_reset(u32 status)
{
    if (g_mesa_loaded && g_mesa_d3d12 && (status == 0x8253u || status == 0x8254u || status == 0x8255u))
        lost_found(status, -1, "Mesa D3D12 reported a graphics reset");
}

static void mesa_d3d12_note_egl_loss(EGLint error, const char *call)
{
    if (error == EGL_CONTEXT_LOST && g_mesa_loaded && g_mesa_d3d12 && !g_lost)
        lost_found((u32)error, -1, call);
}

i32 mg_egl_mesa_reset_strategy_attribute(void *display)
{
    fn_query_string query;
    const char *version, *extensions;
    int major = 0, minor = 0;
    if (!g_mesa_loaded || !g_mesa_d3d12 || !display) return 0;
    query = A(fn_query_string, "eglQueryString");
    if (!query) return 0;

    version = query(display, EGL_VERSION);
    if (version && sscanf(version, "%d.%d", &major, &minor) == 2 && (major > 1 || (major == 1 && minor >= 5)))
        return EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY;

    extensions = query(display, EGL_EXTENSIONS);
    return has_ext(extensions, "EGL_EXT_create_context_robustness") ? EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT : 0;
}

static MG_THREAD_LOCAL EGLContext t_mesa_reset_context;
static MG_THREAD_LOCAL fn_gl_reset_status t_mesa_reset;

static void mesa_d3d12_prepare_reset(EGLContext ctx)
{
    fn_gl_get_string string;
    const char *ext, *version = NULL;
    if (!g_mesa_loaded || !g_mesa_d3d12 || g_lost || ctx == t_mesa_reset_context) return;
    t_mesa_reset_context = NULL;
    t_mesa_reset = NULL;
    if (!ctx) return;
    string = A(fn_gl_get_string, "glGetString");
    if (!string) return;
    ext = (const char *)string(GL_EXTENSIONS);
    if (has_ext(ext, "GL_KHR_robustness")) t_mesa_reset = A(fn_gl_reset_status, "glGetGraphicsResetStatusKHR");
    if (!t_mesa_reset && has_ext(ext, "GL_EXT_robustness")) t_mesa_reset = A(fn_gl_reset_status, "glGetGraphicsResetStatusEXT");
    if (!t_mesa_reset) {
        int major = 0, minor = 0;
        version = (const char *)string(GL_VERSION);
        if (version && sscanf(version, "OpenGL ES %d.%d", &major, &minor) == 2 &&
            (major > 3 || (major == 3 && minor >= 2)))
            t_mesa_reset = A(fn_gl_reset_status, "glGetGraphicsResetStatus");
    }
    // Discover support while the context is healthy. After a reset, GL string queries may no longer work.
    if (ext || version) t_mesa_reset_context = ctx;
}

void mg_egl_poll_mesa_reset(void)
{
    fn_current_ctx current;
    EGLContext ctx;
    if (!g_mesa_loaded || !g_mesa_d3d12 || g_lost) return;
    current = A(fn_current_ctx, "eglGetCurrentContext");
    ctx = current ? current() : NULL;
    mesa_d3d12_prepare_reset(ctx);
    if (ctx && t_mesa_reset) mesa_d3d12_note_reset(t_mesa_reset());
}

static u32 reset_or_lost(fn_gl_reset_status fn)
{
    u32 status;
    if (g_lost) {
        mg_egl_lost_take_current();
        return 0x8255u; /* GL_UNKNOWN_CONTEXT_RESET */
    }
    status = fn();
    mesa_d3d12_note_reset(status);
    if (g_lost) mg_egl_lost_take_current();
    return status;
#endif
}
static u32 w_reset_status0(void) { return reset_said(reset_or_lost(h_reset_status[0])); }
static u32 w_reset_status1(void) { return reset_said(reset_or_lost(h_reset_status[1])); }
static u32 w_reset_status2(void) { return reset_said(reset_or_lost(h_reset_status[2])); }
static void *const k_reset_status_wrappers[3] = { (void *)w_reset_status0, (void *)w_reset_status1, (void *)w_reset_status2 };

/*
 * glGetError: the first times the app is told GL_OUT_OF_MEMORY, said in the log with what there was then (as for a reset
 * above: the device, the memory, the addresses) and which context it was; and how many times, now and then. ANGLE lost a
 * context made to be lost on a reset for it, and the app's display has that turned off (k_app_features_off): the context
 * goes on, as on Android, and this is where the log shows that Direct3D had no room.
 */
typedef u32 (*fn_gl_get_error)(void);
static fn_gl_get_error h_get_error;
static u32 w_get_error(void)
{
    static volatile i32 said;
    char text[320], which[160];
    u32 e;
    i32 n;
    /*
     * (With Mesa's device lost the thread's context let go of first, as by glGetGraphicsResetStatus above, and a thread whose
     * context was let go of so is told once: "a lost device", above.)
     */
    if (g_lost) mg_egl_lost_take_current();
    e = h_get_error();
    if (!e && t_lost_error) {
        t_lost_error = false;
        return 0x0507;                   /* GL_CONTEXT_LOST */
    }
    if (e != 0x0505) return e;           /* GL_OUT_OF_MEMORY */
    n = mg_atomic_add(&said, 1);
    if (n <= 3) {
        state_text(text, sizeof(text));
        live_said(which, sizeof(which));
        mg_warn("gl: the app is told GL_OUT_OF_MEMORY: a call of its context found no room; the context goes on, as on Android; %s; %s", text, which);
        /* (And what it last asked for, among which what found no room: mg_gltex_recent.) */
        {
            char recent[600];
            mg_gltex_recent(recent, sizeof(recent));
            mg_warn("gl:   the app's last allocations of graphics memory, the newest first: %s", recent[0] ? recent : "none seen");
        }
        /* (And what holds the addresses, where it was for want of them: the map, at most twice a minute.) */
        mg_host_address_map("the app told GL_OUT_OF_MEMORY", false);
    } else if (n == 10 || n == 100 || n == 1000 || n == 10000 || n == 100000) {
        mg_warn("gl: the app has been told GL_OUT_OF_MEMORY %d times", (int)n);
    }
    return e;
}

static void reset_status_forget(void)
{
    memset((void *)h_reset_status, 0, sizeof(h_reset_status));
    h_get_error = NULL;
}

/*
 * An EGL call of the app's that EGL refused: said in the log, the first ten of each kind, with the error -- which stays the
 * app's to read with eglGetError, as if nothing had asked first.
 */
static void refused(const char *what, volatile i32 *said)
{
    typedef EGLint (*fn_error)(void);
    fn_error err = A(fn_error, "eglGetError");
    EGLint e = err ? err() : 0;
    i32 n;
    if (e && e != EGL_SUCCESS) g_error = e;
#if !MG_MOBILE_GRAPHICS
    mesa_d3d12_note_egl_loss(e, what);
#endif
    n = mg_atomic_add(said, 1);
    if (n <= 10) mg_warn("egl: %s was refused (EGL error 0x%x)%s", what, (unsigned)e, n == 10 ? "; the next of these are not said" : "");
    refused_state(e);
}

/* The OpenGL ES version a context was asked for (1.0 where nothing says, as EGL has it), and the rest of what was asked, as words. */
static void context_asked(const EGLint *attribs, int *major, int *minor, char *rest, size_t n)
{
    size_t at = 0;
    *major = 1;
    *minor = 0;
    rest[0] = 0;
    for (; attribs && attribs[0] != EGL_NONE; attribs += 2) {
        EGLint k = attribs[0], v = attribs[1];
        char one[64];
        one[0] = 0;
        switch (k) {
        case EGL_CONTEXT_CLIENT_VERSION: *major = v; break;     /* EGL_CONTEXT_MAJOR_VERSION too */
        case EGL_CONTEXT_MINOR_VERSION: *minor = v; break;
        case EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY:
        case EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY_EXT:
            snprintf(one, sizeof(one), ", %s on a reset", v == EGL_LOSE_CONTEXT_ON_RESET ? "lost" : v == EGL_NO_RESET_NOTIFICATION ? "not told" : "?");
            break;
        case EGL_CONTEXT_OPENGL_ROBUST_ACCESS:
        case EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT: snprintf(one, sizeof(one), ", robust access %s", v ? "on" : "off"); break;
        case EGL_CONTEXT_FLAGS_KHR: snprintf(one, sizeof(one), ", flags 0x%x", (unsigned)v); break;
        case EGL_CONTEXT_OPENGL_NO_ERROR_KHR: snprintf(one, sizeof(one), ", no errors %s", v ? "on" : "off"); break;
        case EGL_CONTEXT_PRIORITY_LEVEL_IMG: snprintf(one, sizeof(one), ", priority 0x%x", (unsigned)v); break;
        default: snprintf(one, sizeof(one), ", 0x%x = 0x%x", (unsigned)k, (unsigned)v); break;
        }
        if (one[0] && at < n) at += (size_t)snprintf(rest + at, n - at, "%s", one);
    }
    if (at >= n && n) rest[n - 1] = 0;
}

/*
 * The highest OpenGL ES version ANGLE's display makes: 3.0 on Direct3D 11 from feature level 10_1 on (3.1 it does not do on
 * Direct3D 11 at all: renderer11_utils.cpp, GetMaximumClientVersion), 2.0 below; 3.0 where the level is not known.
 */
static int display_es_version(void) { return !g_d3d_level || g_d3d_level >= 0xA100 ? 30 : 20; }

/*
 * eglCreateContext refused. Asked for a version of OpenGL ES above what the display makes, EGL refuses with EGL_BAD_MATCH,
 * as Android's EGL does on a graphics processor that has less than what is asked (EGL_KHR_create_context), and whoever
 * asked tries a lower one: the WebView's own ANGLE, which draws over this EGL, asks for 3.2, 3.1, 3.0 and 2.0 in turn, each
 * first with its context lost on a reset and then without (DisplayEGL::initializeContext), so it is refused four times on
 * every start before it has its 3.0 -- where Android's EGL on a phone's Adreno gives it 3.2 at once. That is said once for
 * each version, as what it is. Any other refusal is said as before, with what was asked.
 */
static void context_refused(EGLContext share, const EGLint *attribs, volatile i32 *said)
{
    static volatile i32 versions_said;
    typedef EGLint (*fn_error)(void);
    fn_error err = A(fn_error, "eglGetError");
    EGLint e = err ? err() : 0;
    int major, minor, has = display_es_version();
    char rest[200];
    i32 n;
    context_asked(attribs, &major, &minor, rest, sizeof(rest));
    /*
     * A refusal says why on Android, always: Mesa's EGL over WGL refuses a version its driver does not make with no error
     * set (EGL_SUCCESS, Chrome 158 on an HP Elite x3's Adreno 530 asking for 3.2, report #173), and an app that reads
     * eglGetError after the null context to choose what to try next was told nothing failed. Above what the display makes
     * that is EGL_BAD_MATCH, as EGL_KHR_create_context has it; any other such refusal EGL_BAD_ALLOC.
     */
    if (!e || e == EGL_SUCCESS) e = major >= 2 && major * 10 + minor > has ? EGL_BAD_MATCH : EGL_BAD_ALLOC;
    g_error = e;
    if (e == EGL_BAD_MATCH && major >= 2 && major * 10 + minor > has) {
        i32 bit = (i32)1 << ((major & 3) * 4 + (minor & 3)), was = versions_said;
        while (!(was & bit) && mg_atomic_cas(&versions_said, was, was | bit) != was) was = versions_said;
        if (!(was & bit))
            mg_info("egl: a context of OpenGL ES %d.%d%s%s%s asked for and refused (EGL_BAD_MATCH): this display makes OpenGL ES %d.%d at most, and "
                    "EGL refuses more as Android's does on a graphics processor that has less; the app asks for a lower version next "
                    "(the WebView's ANGLE: 3.2, 3.1, then 3.0, each with its context lost on a reset first)", major, minor, rest[0] ? " (" : "",
                    rest[0] ? rest + 2 : "", rest[0] ? ")" : "", has / 10, has % 10);
        return;
    }
    n = mg_atomic_add(said, 1);
    if (n <= 10)
        mg_warn("egl: eglCreateContext was refused (EGL error 0x%x): OpenGL ES %d.%d%s%s%s", (unsigned)e, major, minor, rest, share ? ", sharing" : "",
                n == 10 ? "; the next of these are not said" : "");
}

/* What EGL itself is to be given for a surface the app names. */
static EGLSurface real_of(EGLSurface h)
{
    surface *s = window_surface(h);
    return s ? window_real(s, NULL, NULL) : h;
}

/* ------------------------------------------------------- what guests call */

static EGLint g_eglGetError(void)
{
    EGLint e = g_error;
    fn_get_error real = A(fn_get_error, "eglGetError");
    g_error = EGL_SUCCESS;
#if MG_MOBILE_GRAPHICS
    if (e != EGL_SUCCESS) return e;
    return real ? real() : EGL_NOT_INITIALIZED;
#else
    if (e == EGL_SUCCESS) {
        e = real ? real() : EGL_NOT_INITIALIZED;
        mesa_d3d12_note_egl_loss(e, "Mesa D3D12 reported EGL_CONTEXT_LOST");
    }
    return e;
#endif
}

static EGLDisplay g_eglGetDisplay(void *native)
{
    const void *pc = CALLER();
    mg_lib *lib = pc ? mg_ld_lib_of(pc) : NULL;
    (void)native;
    /* The WebView's display for Chromium's code (webview_display), the app's for everyone else's. */
    return mg_egl_display_for_library(lib ? mg_ld_lib_name(lib) : NULL);
}

static EGLBoolean g_eglInitialize(EGLDisplay d, EGLint *major, EGLint *minor)
{
    if (!ours(d)) {
        g_error = EGL_BAD_DISPLAY;
        return 0;
    }
    if (major) *major = g_major;
    if (minor) *minor = g_told_minor;
    return 1;
}

static const char *layer_extensions(const char *angle);
static const char *client_extensions(const char *angle);

static const char *g_eglQueryString(EGLDisplay d, EGLint name)
{
    fn_query_string real = A(fn_query_string, "eglQueryString");
    if (name == EGL_VERSION && ours(d) && g_told_version[0]) return g_told_version;
    if (name == EGL_EXTENSIONS && ours(d)) return layer_extensions(real ? real(d, name) : NULL);
    if (name == EGL_EXTENSIONS && !d) return client_extensions(real ? real(d, name) : NULL);
    return real ? real(d, name) : NULL;
}

/* The display outlives any one user of it: the app's terminate is its own business. */
static EGLBoolean g_eglTerminate(EGLDisplay d) { (void)d; return 1; }

static EGLBoolean g_eglChooseConfig(EGLDisplay d, const EGLint *attribs, EGLConfig *configs, EGLint size, EGLint *num)
{
    fn_choose_config real = A(fn_choose_config, "eglChooseConfig");
    fn_get_config_attrib get = A(fn_get_config_attrib, "eglGetConfigAttrib");
    EGLint copy[96], found = 0, kept = 0, i;
    EGLConfig all[256];
    int n = 0;
    if (!real) return 0;
    /*
     * A window surface is a pbuffer here, so that is what the configuration has to support. And every one can be recorded
     * and shown, as an Android phone's can: ANGLE on Direct3D names EGL_ANDROID_recordable among its extensions and has no
     * configuration that says so, and WebRTC's renderers, which ask for one, had none (issue #151).
     */
    for (; attribs && attribs[0] != EGL_NONE && n < 92; attribs += 2) {
        if (attribs[0] == EGL_RECORDABLE_ANDROID || attribs[0] == EGL_FRAMEBUFFER_TARGET_ANDROID) continue;
        copy[n] = attribs[0];
        copy[n + 1] = attribs[1];
        if (copy[n] == EGL_SURFACE_TYPE && (copy[n + 1] & EGL_WINDOW_BIT)) copy[n + 1] = (copy[n + 1] & ~EGL_WINDOW_BIT) | EGL_PBUFFER_BIT;
        n += 2;
    }
    copy[n] = EGL_NONE;
    if (!real(d, copy, all, (EGLint)MG_COUNT(all), &found)) return 0;
    /*
     * An Android device offers 8888, 888 and 565. ANGLE has 10-10-10-2 and
     * half-float configurations as well, and EGL sorts the deepest first: an
     * app that asks for 8 bits and takes the first answer (most do) would get
     * one of those. They are left out.
     */
    for (i = 0; i < found; i++) {
        EGLint red = 8;
        if (get) get(d, all[i], EGL_RED_SIZE, &red);
        if (red > 8) continue;
        if (configs && kept < size) configs[kept] = all[i];
        kept++;
    }
    if (num) *num = configs && kept > size ? size : kept;
    return 1;
}

static EGLBoolean g_eglGetConfigAttrib(EGLDisplay d, EGLConfig c, EGLint attrib, EGLint *value)
{
    fn_get_config_attrib real = A(fn_get_config_attrib, "eglGetConfigAttrib");
    EGLBoolean ok;
    if (!real) return 0;
    if (attrib == EGL_NATIVE_VISUAL_ID) {
        /* An ANativeWindow format: RGBA_8888 (1), or RGB_565 (4) for a 5-bit red channel. */
        EGLint red = 8;
        real(d, c, EGL_RED_SIZE, &red);
        *value = red == 5 ? 4 : 1;
        return 1;
    }
    if (attrib == EGL_RECORDABLE_ANDROID || attrib == EGL_FRAMEBUFFER_TARGET_ANDROID) {
        *value = 1;
        return 1;
    }
    ok = real(d, c, attrib, value);
    if (ok && attrib == EGL_SURFACE_TYPE && (*value & EGL_PBUFFER_BIT)) *value |= EGL_WINDOW_BIT;
    return ok;
}

/*
 * The configuration for a surface over the shell's texture. That texture is
 * 8 bits a channel with alpha, and ANGLE takes a client texture only for a
 * configuration whose channel sizes match it and that is not multisampled. An
 * app that asked for RGB565 or for multisampling gets the nearest
 * configuration that fits -- same depth, stencil and OpenGL ES version -- and
 * its context, made without a configuration (see g_eglCreateContext), goes
 * with either.
 *
 * Two configurations can be alike in every attribute and differ in the order
 * of their channels (RGBA and BGRA), which nothing in EGL tells apart and
 * which decides whether the texture is taken. So this gives every candidate,
 * the app's own first, and the surface is made with the first that works.
 */
static int surface_configs(EGLDisplay d, EGLConfig wanted, EGLConfig *out, int max)
{
    fn_get_config_attrib get = A(fn_get_config_attrib, "eglGetConfigAttrib");
    fn_choose_config choose = A(fn_choose_config, "eglChooseConfig");
    EGLint r = 0, g = 0, b = 0, a = 0, samples = 0, depth = 0, stencil = 0, renderable = EGL_OPENGL_ES2_BIT, n = 0, i;
    EGLint attribs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3025, 0, 0x3026, 0, EGL_RENDERABLE_TYPE, 0, EGL_NONE };
    EGLConfig found[64];
    int count = 0;
    if (!get || !choose) {
        out[0] = wanted;
        return 1;
    }
    get(d, wanted, EGL_RED_SIZE, &r);
    get(d, wanted, 0x3023, &g);
    get(d, wanted, 0x3022, &b);
    get(d, wanted, 0x3021, &a);
    get(d, wanted, 0x3031, &samples);
    if (r == 8 && g == 8 && b == 8 && a == 8 && samples <= 1) out[count++] = wanted;
    else mg_info("egl: the app's configuration is %d%d%d%d%s; its window uses an 8888 one", r, g, b, a, samples > 1 ? " multisampled" : "");
    get(d, wanted, 0x3025, &depth);
    get(d, wanted, 0x3026, &stencil);
    get(d, wanted, EGL_RENDERABLE_TYPE, &renderable);
    attribs[11] = depth;
    attribs[13] = stencil;
    attribs[15] = renderable;
    if (choose(d, attribs, found, 64, &n)) {
        for (i = 0; i < n && count < max; i++) {
            EGLint fr = 0, fa = 0, fs = 0;
            get(d, found[i], EGL_RED_SIZE, &fr);
            get(d, found[i], 0x3021, &fa);
            get(d, found[i], 0x3031, &fs);
            if (fr == 8 && fa == 8 && fs <= 1 && found[i] != wanted) out[count++] = found[i];
        }
    }
    /* Nothing fits: the app's own, which ANGLE will say no to in its own words. */
    if (!count) out[count++] = wanted;
    return count;
}

/* ------------------------------------------------------- pbuffers' keyed mutexes
 *
 * ANGLE, as gecko-w10m builds it (ANGLE_ENABLE_KEYEDMUTEX), gives every pbuffer it can share a texture made with a DXGI keyed
 * mutex (D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX), and never acquires it itself: that is the user's to do, as Firefox does
 * around its drawing (eglQuerySurfacePointerANGLE, EGL_DXGI_KEYED_MUTEX_ANGLE). Direct3D drops whatever a device does with such
 * a texture while it does not hold its mutex -- drawing, clearing, reading, copying: all of an app's frames were nothing, and
 * so was every copy the shell made of them (docs/ARCHITECTURE.md, "OpenGL ES from an app's Java"). An Android app's own
 * pbuffer is simply its own; so here ANGLE's device holds each pbuffer's mutex from the moment it is made, and lets go of it
 * only while the shell copies a frame out of it (drivers/mg_java_gl.c). With key 0 throughout: whoever has it next takes it.
 */
static void turn_begin(void);
static void turn_end(void);
static void turn_forget(EGLDisplay d);
static void turn_made_current(EGLDisplay d, EGLContext ctx);

/*
 * In the display's turn (turn_begin, below): a keyed mutex is one of ANGLE's device's textures', and the device may be
 * drawing for another thread at that moment. The WebView's functor lets go of its pbuffer's mutex and takes it back from
 * its own code, outside any call of EGL's or OpenGL ES's (drivers/mg_java_webview.c, wv_draw).
 */
bool mg_egl_keyed_mutex(void *mutex, bool acquire)
{
    typedef unsigned (*fn_keyed)(void *, int);
    bool ok;
    if (!mutex) return false;
    turn_begin();
    /* (The tests' stand-in for ANGLE has mutexes of its own: the seam is its "function" by this name.) */
    if (g_provider) {
        fn_keyed f = (fn_keyed)g_provider("meglerKeyedMutexANGLE");
        ok = f && f(mutex, acquire ? 1 : 0);
    } else {
        ok = mg_host_keyed_mutex(mutex, acquire, acquire ? 1000 : 0);
    }
    turn_end();
    return ok;
}

/*
 * Taken back by ANGLE's device once the shell has copied a frame out of the texture, for the app to draw its next frame
 * there: acquired, and the calling thread's context made current again where it was, inside ANGLE (none in between), so
 * that ANGLE binds its framebuffer to the device afresh at the next draw. Direct3D unbinds a texture from the device's
 * output when its keyed mutex is let go of, and ANGLE keeps what it has bound (StateManager11) and binds again only for a
 * framebuffer it sees change: an app that draws each frame straight into its window -- no framebuffer object bound and
 * unbound between -- had its first frame, and after the shell's first copy only its clears, which name their target
 * (ClearRenderTargetView), while every draw went nowhere. Unciv showed its clear colour alone (issue #26), DevilutionX black
 * (#41), as soon as the shell composed their windows; composed here the mutex is never let go of, and they drew. The
 * thread's surfaces as Megler keeps them are as they were: ANGLE alone is told, with its own eglMakeCurrent.
 *
 * And all of it in the display's turn, the turns told that ANGLE last had this context current. A make-current resets
 * the state manager that the display's contexts share (StateManager11::onMakeCurrent: its program, vertex array and
 * framebuffer forgotten) and leaves only the context made current to set them again. The WebView's functor takes its
 * pbuffer's mutex back from its own code, in no turn: on the Lumia 950 XL (0.1.0.815) its render thread made its context
 * current so while Chromium's GPU thread drew in its own turn, the turns still took that thread's context for ANGLE's
 * last, and its next glDrawRangeElements read the state manager's program through a null pointer
 * (StateManager11::updateState), in Play Store's Google sign-in.
 */
bool mg_egl_keyed_mutex_back(void *mutex)
{
    typedef EGLDisplay (*fn_current_display)(void);
    fn_make_current make = A(fn_make_current, "eglMakeCurrent");
    fn_current_surface surface = A(fn_current_surface, "eglGetCurrentSurface");
    fn_current_ctx context = A(fn_current_ctx, "eglGetCurrentContext");
    fn_current_display display = A(fn_current_display, "eglGetCurrentDisplay");
    EGLDisplay d;
    EGLContext ctx;
    EGLSurface draw, read;
#if MG_MOBILE_GRAPHICS
    bool held;
    turn_begin();
    held = mg_egl_keyed_mutex(mutex, true);
#else
    bool restored = false;
    turn_begin();
    if (!mg_egl_keyed_mutex(mutex, true)) {
        turn_end();
        return false;
    }
#endif
    ctx = make && surface && context && display ? context() : NULL;
    d = ctx ? display() : NULL;
    if (ctx && d) {
        draw = surface(EGL_DRAW);
        read = surface(EGL_READ);
        if (make(d, NULL, NULL, NULL) && make(d, draw, read, ctx)) {
            turn_made_current(d, ctx);
#if !MG_MOBILE_GRAPHICS
            restored = true;
#endif
        } else {
            /* (Whatever ANGLE has current now, the thread's next call makes its own current again.) */
            turn_forget(d);
            mg_note_once("egl: the context could not be made current again after the shell's copy (EGL error 0x%x): its next frame may go nowhere",
                         (unsigned)(A(fn_get_error, "eglGetError") ? A(fn_get_error, "eglGetError")() : 0));
        }
    }
    turn_end();
#if MG_MOBILE_GRAPHICS
    return held;
#else
    return restored;
#endif
}

void *mg_egl_surface_mutex(void *d, void *surface)
{
    typedef EGLBoolean (*fn_pointer)(EGLDisplay, EGLSurface, EGLint, void **);
    fn_pointer query = A(fn_pointer, "eglQuerySurfacePointerANGLE");
    void *mutex = NULL;
    if (!query || !surface || !query(d, surface, EGL_DXGI_KEYED_MUTEX_ANGLE, &mutex)) return NULL;
    return mutex;
}

/*
 * The configuration of one sample alike in all else -- channels, depth, stencil, the APIs it renders -- to a multisampled
 * one's for a pbuffer, or NULL where the configuration is not multisampled or none is alike. ANGLE offers multisampled
 * configurations for pbuffers at Direct3D feature level 9_3 and cannot make their surfaces there: Direct3D 9_x has no
 * multisampled texture a shader reads, which ANGLE's pbuffer is (a C++ exception in d3d11, then EGL_BAD_ALLOC). Flutter's
 * Impeller makes its offscreen pbuffer, a 1x1 one for its context to be current on, of the configuration of four samples it
 * found for its window, and ended on the refusal (Privat24, LocalSend, Squawker, QuaX, a Lumia's Adreno 3xx). A window is
 * one sample here whatever its configuration (surface_configs), and the app's contexts are made without a configuration
 * (g_eglCreateContext), so they are current on either.
 */
static EGLConfig pbuffer_single_sampled(EGLDisplay d, EGLConfig wanted)
{
    fn_get_config_attrib get = A(fn_get_config_attrib, "eglGetConfigAttrib");
    fn_choose_config choose = A(fn_choose_config, "eglChooseConfig");
    EGLint r = 0, g = 0, b = 0, a = 0, samples = 0, depth = 0, stencil = 0, renderable = EGL_OPENGL_ES2_BIT, n = 0, i;
    EGLint attribs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 0, 0x3023, 0, 0x3022, 0, 0x3021, 0, 0x3025, 0, 0x3026, 0,
                         EGL_RENDERABLE_TYPE, 0, 0x3032 /* EGL_SAMPLE_BUFFERS */, 0, EGL_NONE };
    EGLConfig found[64], alike = NULL;
    if (!get || !choose || !wanted || !get(d, wanted, 0x3031 /* EGL_SAMPLES */, &samples) || samples <= 1) return NULL;
    get(d, wanted, EGL_RED_SIZE, &r);
    get(d, wanted, 0x3023, &g);
    get(d, wanted, 0x3022, &b);
    get(d, wanted, 0x3021, &a);
    get(d, wanted, 0x3025, &depth);
    get(d, wanted, 0x3026, &stencil);
    get(d, wanted, EGL_RENDERABLE_TYPE, &renderable);
    attribs[3] = r;
    attribs[5] = g;
    attribs[7] = b;
    attribs[9] = a;
    attribs[11] = depth;
    attribs[13] = stencil;
    attribs[15] = renderable;
    if (!choose(d, attribs, found, (EGLint)MG_COUNT(found), &n)) return NULL;
    for (i = 0; i < n; i++) {
        EGLint fr = 0, fg = 0, fb = 0, fa = 0, fs = 0, fd = 0, fst = 0;
        get(d, found[i], EGL_RED_SIZE, &fr);
        get(d, found[i], 0x3023, &fg);
        get(d, found[i], 0x3022, &fb);
        get(d, found[i], 0x3021, &fa);
        get(d, found[i], 0x3031, &fs);
        get(d, found[i], 0x3025, &fd);
        get(d, found[i], 0x3026, &fst);
        if (fr != r || fg != g || fb != b || fa != a || fs > 1) continue;
        /* (The same depth and stencil first; EGL's choice has at least those.) */
        if (fd == depth && fst == stencil) return found[i];
        if (!alike) alike = found[i];
    }
    return alike;
}

static EGLSurface g_eglCreatePbufferSurface(EGLDisplay d, EGLConfig config, const EGLint *attribs)
{
    static volatile i32 said, refused_mutex, refused_made, single_said;
    fn_pbuffer real = A(fn_pbuffer, "eglCreatePbufferSurface");
    EGLSurface h = real ? real(d, config, attribs) : NULL;
    void *mutex;
    if (!h && real) {
        EGLConfig single = pbuffer_single_sampled(d, config);
        if (single) {
            fn_get_error err = A(fn_get_error, "eglGetError");
            /* (The refusal's error is not the app's: the pbuffer is made after all.) */
            if (err) err();
            h = real(d, single, attribs);
            if (h && !mg_atomic_xchg(&single_said, 1))
                mg_info("egl: a multisampled pbuffer was refused, as ANGLE makes none at Direct3D feature level 9_3: it is made of the configuration of "
                        "one sample alike in all else (said once)");
        }
    }
    if (!h) {
        refused("eglCreatePbufferSurface", &refused_made);
        return NULL;
    }
    mutex = mg_egl_surface_mutex(d, h);
    if (!mutex) return h;
    if (!mg_atomic_xchg(&said, 1))
        mg_info("egl: ANGLE shares its pbuffers' textures with a keyed mutex: each is held by ANGLE's device from its making, else what is drawn in it is dropped");
#if MG_MOBILE_GRAPHICS
    if (!mg_egl_keyed_mutex(mutex, true) && mg_atomic_add(&refused_mutex, 1) <= 10)
        mg_warn("egl: a new pbuffer's keyed mutex could not be acquired: what is drawn in it will be dropped");
#else
    if (!mg_egl_keyed_mutex(mutex, true)) {
        fn_destroy_surface destroy = A(fn_destroy_surface, "eglDestroySurface");
        if (destroy) destroy(d, h);
        if (mg_atomic_add(&refused_mutex, 1) <= 10)
            mg_warn("egl: a new pbuffer's keyed mutex could not be acquired");
        g_error = mg_egl_device_removed() ? EGL_CONTEXT_LOST : EGL_BAD_ALLOC;
        return NULL;
    }
#endif
    return h;
}

/*
 * Contexts are made without a configuration where ANGLE allows it, so a
 * context goes with whatever configuration its surface ended up with.
 */
/*
 * The app's contexts that live, by share group, for what their objects take (mg_egl_objects_memory): ANGLE counts a share
 * group's buffers, textures and renderbuffers once, asked of any context in it. Sixteen at most; more go uncounted.
 * And by the textures they share (`textures`, for the images of textures ANGLE cannot copy, below): their share group's,
 * or, for a context made with EGL_DISPLAY_TEXTURE_SHARE_GROUP_ANGLE, the display's, whose textures every such context of
 * it has -- as Chromium's command decoders' contexts are made. And by when they were made, and how-manieth (live_said).
 */
#define EGL_DISPLAY_TEXTURE_SHARE_GROUP_ANGLE 0x33AF
static struct { EGLDisplay d; EGLContext ctx; EGLConfig config; u32 group, textures, serial; bool display_textures; u64 made_ns; } g_live[64];
static u32 g_live_groups, g_live_made;
static mg_lock g_live_lock = MG_LOCK_INIT;

static void live_add(EGLDisplay d, EGLContext ctx, EGLConfig config, EGLContext share, const EGLint *attribs)
{
    u32 group = 0, textures = 0;
    bool display_textures = false;
    size_t i;
    for (; attribs && attribs[0] != EGL_NONE; attribs += 2)
        if (attribs[0] == EGL_DISPLAY_TEXTURE_SHARE_GROUP_ANGLE) display_textures = attribs[1] != 0;
    mg_lock_acquire(&g_live_lock);
    for (i = 0; share && i < MG_COUNT(g_live); i++)
        if (g_live[i].ctx == share) {
            group = g_live[i].group;
            textures = g_live[i].textures;
        }
    for (i = 0; display_textures && !textures && i < MG_COUNT(g_live); i++)
        if (g_live[i].ctx && g_live[i].d == d && g_live[i].display_textures) textures = g_live[i].textures;
    if (!group) group = ++g_live_groups;
    if (!textures) textures = display_textures ? ++g_live_groups : group;
    g_live_made++;
    for (i = 0; i < MG_COUNT(g_live); i++)
        if (!g_live[i].ctx) {
            g_live[i].d = d;
            g_live[i].ctx = ctx;
            g_live[i].config = config;
            g_live[i].group = group;
            g_live[i].textures = textures;
            g_live[i].display_textures = display_textures;
            g_live[i].serial = g_live_made;
            g_live[i].made_ns = mg_time_monotonic_ns();
            break;
        }
    mg_lock_release(&g_live_lock);
}

/* Which of the app's contexts the calling thread's current one is, as words: its number, its age, how many were made after it. */
static void live_said(char *out, size_t n)
{
    fn_current_ctx current = A(fn_current_ctx, "eglGetCurrentContext");
    EGLContext ctx = current ? current() : NULL;
    u32 serial = 0, made;
    u64 at = 0;
    size_t i;
    mg_lock_acquire(&g_live_lock);
    made = g_live_made;
    for (i = 0; ctx && i < MG_COUNT(g_live); i++)
        if (g_live[i].ctx == ctx) {
            serial = g_live[i].serial;
            at = g_live[i].made_ns;
        }
    mg_lock_release(&g_live_lock);
    if (!ctx) snprintf(out, n, "no context is current on the thread");
    else if (!serial) snprintf(out, n, "the context current on the thread is none the layer counted (%u made by the app)", (unsigned)made);
    else
        snprintf(out, n, "the context is the app's %u%s made, %.1f s ago; %u made after it", (unsigned)serial,
                 serial % 10 == 1 && serial % 100 != 11 ? "st" : serial % 10 == 2 && serial % 100 != 12 ? "nd" : serial % 10 == 3 && serial % 100 != 13 ? "rd" : "th",
                 (double)(mg_time_monotonic_ns() - at) / 1e9, (unsigned)(made - serial));
}

/* The textures a context of the app's shares (above): 0 for none known. */
static u32 live_textures(EGLContext ctx)
{
    u32 textures = 0;
    size_t i;
    if (!ctx) return 0;
    mg_lock_acquire(&g_live_lock);
    for (i = 0; i < MG_COUNT(g_live); i++)
        if (g_live[i].ctx == ctx) textures = g_live[i].textures;
    mg_lock_release(&g_live_lock);
    return textures;
}

/*
 * eglQueryContext, as Android's EGL answers it: EGL_CONFIG_ID is the configuration the app made the context with. Where the
 * display makes contexts without one (EGL_KHR_no_config_context, g_eglCreateContext), ANGLE says 0, and code that makes a
 * surface of its own for the context by that number (eglChooseConfig with EGL_CONFIG_ID) finds none: Rive's renderer
 * (Spotify's Wrapped cards) made its 1x1 pbuffer so, on a context of EGL14's. Everything else is ANGLE's answer.
 */
static EGLBoolean g_eglQueryContext(EGLDisplay d, EGLContext ctx, EGLint attrib, EGLint *value)
{
    typedef EGLBoolean (*fn_query_context)(EGLDisplay, EGLContext, EGLint, EGLint *);
    fn_query_context real = A(fn_query_context, "eglQueryContext");
    fn_get_config_attrib get = A(fn_get_config_attrib, "eglGetConfigAttrib");
    EGLConfig config = NULL;
    size_t i;
    if (!real) return 0;
    if (attrib == EGL_CONFIG_ID && ctx && value) {
        mg_lock_acquire(&g_live_lock);
        for (i = 0; i < MG_COUNT(g_live); i++)
            if (g_live[i].ctx == ctx && g_live[i].d == d) config = g_live[i].config;
        mg_lock_release(&g_live_lock);
        if (config && get && get(d, config, EGL_CONFIG_ID, value)) return 1;
    }
    return real(d, ctx, attrib, value);
}

/* Whether a live context of the app's is in share group of textures `textures`. */
static bool live_group_has(u32 textures)
{
    bool has = false;
    size_t i;
    mg_lock_acquire(&g_live_lock);
    for (i = 0; i < MG_COUNT(g_live); i++)
        if (g_live[i].ctx && g_live[i].textures == textures) has = true;
    mg_lock_release(&g_live_lock);
    return has;
}

static void live_remove(EGLContext ctx)
{
    size_t i;
    mg_lock_acquire(&g_live_lock);
    for (i = 0; i < MG_COUNT(g_live); i++)
        if (g_live[i].ctx == ctx) g_live[i].ctx = NULL;
    mg_lock_release(&g_live_lock);
}

bool mg_egl_objects_memory(u32 *mb)
{
    enum { CONTEXT_MEMORY_USAGE_ANGLE = 0x3462 };
    typedef EGLBoolean (*fn_query_context)(EGLDisplay, EGLContext, EGLint, EGLint *);
    static int known = -1;
    fn_query_context query;
    u32 counted[MG_COUNT(g_live)];
    size_t i, j, ncounted = 0;
    u64 total = 0;
    bool any = false;
    /* (Nothing asked of ANGLE before the app has a context: an app that never draws with OpenGL does not load it for this.) */
    for (i = 0; i < MG_COUNT(g_live) && !g_live[i].ctx; i++) {}
    if (i == MG_COUNT(g_live) || !g_display) return false;
    query = A(fn_query_context, "eglQueryContext");
    if (known < 0) {
        fn_query_string qs = A(fn_query_string, "eglQueryString");
        const char *ext = qs && g_display ? qs(g_display, EGL_EXTENSIONS) : NULL;
        if (!ext) return false;
        known = strstr(ext, "EGL_ANGLE_memory_usage_report") ? 1 : 0;
    }
    if (!known || !query) return false;
    mg_lock_acquire(&g_live_lock);
    for (i = 0; i < MG_COUNT(g_live); i++) {
        EGLint v[2] = { 0, 0 };
        if (!g_live[i].ctx) continue;
        for (j = 0; j < ncounted && counted[j] != g_live[i].group; j++) {}
        if (j < ncounted) continue;
        if (!query(g_live[i].d, g_live[i].ctx, CONTEXT_MEMORY_USAGE_ANGLE, v)) continue;
        counted[ncounted++] = g_live[i].group;
        total += (u64)(u32)v[0] | (u64)(u32)v[1] << 32;
        any = true;
    }
    mg_lock_release(&g_live_lock);
    *mb = (u32)(total >> 20);
    return any;
}

/*
 * The configuration a context is made with. Where the display makes contexts without one (EGL_KHR_no_config_context), they
 * are made so, and go with a surface of any configuration: the app's, or the 8888 one its window takes (surface_configs).
 * OpenGL ES 1 ANGLE makes only with one: its validation refuses a version-1 context of no configuration with EGL_BAD_MATCH
 * ("Invalid config"), though every configuration of its displays has EGL_OPENGL_ES_BIT -- version 1 is its front end's own,
 * drawn with OpenGL ES 3 shaders of its making (Display::initialize, GLES1Renderer). So a version-1 context (asked for with
 * no version, as EGL has it, or with 1) is made with the configuration the app's window surface is made with first: the
 * app's own where it is 8888 and not multisampled, else the 8888 one like it (surface_configs), which ANGLE finds
 * compatible with that surface; the Java side's one configuration is such. Made without one, every version-1 context was
 * refused, and the Java side's were made of version 2, where the fixed-function calls of GL10 do nothing: Google Maps'
 * legacy renderer, OpenGL ES 1 throughout, drew Transit's map black (0.1.0.675).
 */
static EGLConfig context_config(EGLDisplay d, EGLConfig config, const EGLint *attribs, bool no_config)
{
    EGLConfig candidates[8];
    EGLint major = 1;
    for (; attribs && attribs[0] != EGL_NONE; attribs += 2)
        if (attribs[0] == EGL_CONTEXT_CLIENT_VERSION) major = attribs[1];
    if (major != 1) return no_config ? NULL : config;
    if (!config) return NULL;
    return surface_configs(d, config, candidates, (int)MG_COUNT(candidates)) > 0 ? candidates[0] : config;
}

/*
 * OpenGL ES 1 on a display of OpenGL ES 2 at most (Direct3D feature level 9_x: a Lumia 650's Adreno 304, most Lumias). ANGLE
 * draws version 1 itself (GLES1Renderer), with shaders of its making. As gecko-w10m builds it they are OpenGL ES 3's
 * ("#version 300 es"), which such a display does not compile: an app's first draw of version 1 is refused there, and its
 * second ends the app in ANGLE, which kept the failed program's place and asks a program that is not there for its id
 * (gl::Program::id on null, from GLES1Renderer::initializeRendererProgram): Transit, whose Google Maps draws with its legacy
 * renderer, OpenGL ES 1 throughout, ended so as its map came up on a Lumia 650 (0.1.0.683, "access violation at
 * libGLESv2.dll+0x91100, address 0000017c"). Megler's own ANGLE (tools/build-angle.py, angle/0004-gles1-feature-level-9.patch)
 * writes them in OpenGL ES 2's language there, for the state each draw is in, and refuses a draw it has no program for
 * rather than end the app. Which of the two the package has is found out by drawing (es1_drawn_here): the first time a
 * version-1 context is asked for on such a display, one is made on a pbuffer of the layer's own and draws once -- a single
 * draw, which the other ANGLE refuses without ending anything. Drawn, version 1 is made as asked from then on. Refused, a
 * version-1 context is made of version 2, where the fixed-function calls of GL10 do nothing and are refused
 * (GL_INVALID_OPERATION): the app goes on with its map black, as 0.1.0.684 did on every such display. `out` holds the
 * attributes then (32 at most).
 */
static bool es1_drawn_here(EGLDisplay d);
static mg_lock g_es1_lock = MG_LOCK_INIT;
static int g_es1_draws = -1;           /* whether ANGLE draws OpenGL ES 1 on this display: -1 not tried yet */

static const EGLint *es1_on_es2(EGLDisplay d, const EGLint *attribs, EGLint *out, size_t n)
{
    int major, minor, draws;
    char rest[8];
    size_t k = 0;
    context_asked(attribs, &major, &minor, rest, sizeof(rest));
    if (major != 1 || display_es_version() >= 30) return attribs;
    mg_lock_acquire(&g_es1_lock);
    if (g_es1_draws < 0) g_es1_draws = es1_drawn_here(d) ? 1 : 0;
    draws = g_es1_draws;
    mg_lock_release(&g_es1_lock);
    if (draws) return attribs;
    for (; attribs && attribs[0] != EGL_NONE && k + 4 < n; attribs += 2)
        if (attribs[0] != EGL_CONTEXT_CLIENT_VERSION && attribs[0] != EGL_CONTEXT_MINOR_VERSION) {
            out[k++] = attribs[0];
            out[k++] = attribs[1];
        }
    out[k++] = EGL_CONTEXT_CLIENT_VERSION;
    out[k++] = 2;
    out[k] = EGL_NONE;
    mg_note_once("egl: this ANGLE does not draw OpenGL ES 1 on this graphics processor (Direct3D feature level 9_x; Megler's own ANGLE, "
                 "tools/build-angle.py, does): the app's version-1 contexts are made of version 2, where its fixed-function drawing does "
                 "nothing, rather than end the app in ANGLE");
    return out;
}

static EGLContext g_eglCreateContext(EGLDisplay d, EGLConfig config, EGLContext share, const EGLint *attribs)
{
    static volatile i32 said;
    fn_create_context real = A(fn_create_context, "eglCreateContext");
    EGLContext made;
    EGLConfig with;
    EGLint es2[32];
    mg_trace("eglCreateContext(share %p)", (void *)share);
    if (!real) return NULL;
    if (g_lost) {
        /* (It would draw into the same lost device: Mesa makes no other in this process. "a lost device".) */
        g_error = EGL_BAD_ALLOC;
        mg_egl_lost_refused("eglCreateContext: EGL_BAD_ALLOC, no device to draw into");
        return NULL;
    }
    if (g_no_config < 0) {
        fn_query_string qs = A(fn_query_string, "eglQueryString");
        const char *ext = qs ? qs(d, EGL_EXTENSIONS) : NULL;
        g_no_config = ext && strstr(ext, "EGL_KHR_no_config_context") ? 1 : 0;
    }
    if (!g_blob_started) blob_cache_offer(d);
    /* (After the program cache is offered: the try's program is kept with the app's.) */
    attribs = es1_on_es2(d, attribs, es2, MG_COUNT(es2));
    with = context_config(d, config, attribs, g_no_config != 0);
    made = real(d, with, share, attribs);
    if (made && with && g_no_config)
        mg_note_once("egl: OpenGL ES 1: its contexts are made with the configuration of their window surface, as ANGLE makes version 1 only "
                     "with one (every other version without)");
    if (!made) context_refused(share, attribs, &said);
    else live_add(d, made, config, share, attribs);
    mg_trace("eglCreateContext -> %p", made);
    return made;
}

/* A free entry, taken (its handle set to something not null until the caller fills it); NULL when all are in use. */
static surface *take_entry(void)
{
    size_t i;
    surface *s = NULL;
    mg_lock_acquire(&g_surfaces_lock);
    for (i = 0; i < MG_COUNT(g_surfaces) && !s; i++)
        if (!g_surfaces[i].handle) s = &g_surfaces[i];
    if (s) {
        memset(s, 0, sizeof(*s));
        s->handle = (EGLSurface)s;
    }
    mg_lock_release(&g_surfaces_lock);
    return s;
}

static void free_entry(surface *s)
{
    mg_lock_acquire(&g_surfaces_lock);
    memset(s, 0, sizeof(*s));
    mg_lock_release(&g_surfaces_lock);
}

/*
 * A window surface on a window of someone else's (a SurfaceView's): the window's own, made with the configurations an 8888
 * surface can have that are nearest the app's (the window's frames go to the shell as 8888 textures), the app's first.
 */
static EGLSurface window_surface_create(EGLDisplay d, EGLConfig config, mg_nwindow *window)
{
    EGLConfig candidates[32];
    surface *s;
    void *native;
    int count;
    if (!mg_nwindow_valid(window)) {
        mg_info("egl: no window surface on a window whose surface has gone");
        g_error = EGL_BAD_NATIVE_WINDOW;
        return NULL;
    }
    s = take_entry();
    if (!s) {
        mg_warn("egl: no window surface: %d are in use", (int)MG_COUNT(g_surfaces));
        g_error = EGL_BAD_ALLOC;
        return NULL;
    }
    count = surface_configs(d, config, candidates, (int)MG_COUNT(candidates));
    native = window->ops->egl_create(window, candidates, count);
    if (!native) {
        free_entry(s);
        mg_warn("egl: no window surface on a view's window (EGL_BAD_ALLOC to the app)");
        g_error = EGL_BAD_ALLOC;
        return NULL;
    }
    mg_nwindow_acquire(window);
    s->window = window;
    s->native = native;
    window_real(s, &s->width, &s->height);
    mg_info("egl: window surface %dx%d on a view's window: its frames are shown where the view is", s->width, s->height);
    return s->handle;
}

static EGLSurface g_eglCreateWindowSurface(EGLDisplay d, EGLConfig config, mg_nwindow *window, const EGLint *attribs)
{
    const megler_run_config *run = mg_run_config();
    surface *s = NULL;
    EGLint none[] = { EGL_NONE };
    (void)attribs;
    if (!window) {
        g_error = EGL_BAD_NATIVE_WINDOW;
        return NULL;
    }
    if (window->ops && window->ops->egl_create) return window_surface_create(d, config, window);
    s = take_entry();
    if (!s) {
        g_error = EGL_BAD_ALLOC;
        return NULL;
    }
    {
        /* (The entry stays taken, its handle its own address, until EGL's surface is in it.) */
        EGLSurface h = NULL;
        int width, height;
        bool from_host = false;
        mg_nwindow_buffer_size(window, &width, &height);
        if (run->window.acquire_target && g_d3d_device) {
#if MG_MOBILE_GRAPHICS
            fn_pbuffer_from from = A(fn_pbuffer_from, "eglCreatePbufferFromClientBuffer");
            void *texture;
            if (!g_device_attached) {
                g_device_attached = true;
                if (run->window.attach_device && !shell_attach_device(g_d3d_device)) mg_err("egl: the shell could not make a swap chain on ANGLE's device");
            }
            fn_get_error err = A(fn_get_error, "eglGetError");
            EGLConfig candidates[32];
            int count = surface_configs(d, config, candidates, (int)MG_COUNT(candidates)), k, first_error = 0;
            texture = shell_acquire_target(width, height);
            if (!from) mg_err("egl: this ANGLE has no eglCreatePbufferFromClientBuffer");
            for (k = 0; texture && from && k < count && !h; k++) {
                h = from(d, EGL_D3D_TEXTURE_ANGLE, texture, candidates[k], none);
                if (!h && !first_error && err) first_error = err();
            }
            if (h) {
                from_host = true;
                if (k > 1) mg_info("egl: the shell's texture was taken with the %s of %d configurations tried", k == 2 ? "second" : "last", k);
            } else {
                mg_err("egl: no surface over the shell's %dx%d texture (%d configurations tried, EGL error 0x%x); frames will not be shown", width, height,
                       texture && from ? count : 0, first_error);
                if (texture && run->window.release_target) shell_release_target();
            }
#else
            static volatile i32 attach_failed;
            fn_pbuffer_from from = A(fn_pbuffer_from, "eglCreatePbufferFromClientBuffer");
            mg_lock_acquire(&g_host_target_lock);
            if (!g_device_attached)
                g_device_attached = !run->window.attach_device || shell_attach_device(g_d3d_device);
            if (!g_device_attached) {
                if (!mg_atomic_xchg(&attach_failed, 1))
                    mg_err("egl: the shell could not make a swap chain on ANGLE's device; another window surface can retry");
            } else if (!from) {
                mg_note_once("egl: this ANGLE has no eglCreatePbufferFromClientBuffer");
            } else {
                fn_get_error err = A(fn_get_error, "eglGetError");
                EGLConfig candidates[32];
                int count = surface_configs(d, config, candidates, (int)MG_COUNT(candidates)), k, first_error = 0;
                void *texture;
                // Acquiring a target replaces the previous one, even if the new allocation fails.
                g_host_target_owner = NULL;
                texture = shell_acquire_target(width, height);
                for (k = 0; texture && k < count && !h; k++) {
                    h = from(d, EGL_D3D_TEXTURE_ANGLE, texture, candidates[k], none);
                    if (!h && !first_error && err) first_error = err();
                }
                if (h) {
                    from_host = true;
                    if (k > 1) mg_info("egl: the shell's texture was taken with the %s of %d configurations tried", k == 2 ? "second" : "last", k);
                } else {
                    mg_err("egl: no surface over the shell's %dx%d texture (%d configurations tried, EGL error 0x%x); frames will not be shown", width, height,
                           texture ? count : 0, first_error);
                    if (texture && run->window.release_target) shell_release_target();
                }
            }
            if (!from_host) mg_lock_release(&g_host_target_lock);
#endif
        }
        if (!h && mg_egl_is_mesa()) {
            /* Mesa: pbuffers taking turns, whose textures the shell shows (mesa_ring_swap), where it and EGL can; else one read back. */
            mesa_ring *ring = mesa_ring_make(d, config, width, height);
            if (ring) {
                mg_nwindow_acquire(window);
                mg_lock_acquire(&g_surfaces_lock);
                s->window = window;
                s->width = width;
                s->height = height;
                s->ring = ring;
                s->native = ring;
                s->handle = (EGLSurface)s;
                mg_lock_release(&g_surfaces_lock);
                mg_info("egl: window surface %dx%d: Mesa's frames go to the shell by their shared textures, three pbuffers in turn, each once "
                        "its fence has passed (nothing read back)", width, height);
                return s->handle;
            }
        }
        if (!h) {
            /* No shell behind us (the tests), or its texture was refused: an off-screen buffer keeps the app running. */
            EGLint size[] = { EGL_WIDTH, 0, EGL_HEIGHT, 0, EGL_NONE };
            size[1] = width;
            size[3] = height;
            h = g_eglCreatePbufferSurface(d, config, size);
        }
        if (!h) {
            free_entry(s);
            return NULL;
        }
        mg_nwindow_acquire(window);
        mg_lock_acquire(&g_surfaces_lock);
        s->window = window;
        s->width = width;
        s->height = height;
        s->from_host = from_host;
        s->handle = h;
        mg_lock_release(&g_surfaces_lock);
#if !MG_MOBILE_GRAPHICS
        if (from_host) {
            g_host_target_owner = s;
            mg_lock_release(&g_host_target_lock);
        }
#endif
        mg_info("egl: window surface %dx%d%s", width, height, from_host ? "" : " (off-screen)");
        return h;
    }
}

/* A window's own surface ended: with the window's part of it, and the entry is free again. */
static void window_surface_end(surface *w)
{
    mg_nwindow *window = w->window;
    void *native = w->native;
    mesa_ring *ring = w->ring;
    free_entry(w);
    if (ring) {
        mesa_ring_free(ring);
        mg_nwindow_release(window);
        return;
    }
    window->ops->egl_destroy(native);
    mg_nwindow_release(window);
}

/*
 * What each thread has current, by its id, as ANGLE was given it (turn_bound), and the surfaces and contexts eglDestroySurface
 * and eglDestroyContext were asked to end while a thread had them current. EGL ends such a one once no thread has it
 * current, and ANGLE does so; but a thread's turn (turn_refresh) makes nothing current on it for a moment, which ANGLE took
 * for the thread letting go: it ended the pbuffer or the context there, and the next moment it was made current again,
 * ended. Yandex Maps' map ended in ANGLE so, an access at address 4, on the first turns after a second thread's context
 * (package 528). They are ended here, ANGLE asked only once no thread has them current. A thread that ends with something
 * current keeps its slot, which is only compared, never followed. (Window surfaces have their own: surface_hold.)
 */
#define BINDINGS 64
static struct {
    u32 tid;
    EGLSurface draw, read;
    EGLContext ctx;
} g_bindings[BINDINGS];
static struct {
    EGLDisplay d;
    void *h;
    bool context;
} g_doomed[32];
static volatile i32 g_ndoomed;
static mg_lock g_bindings_lock = MG_LOCK_INIT;

/* Whether a thread has the surface (or the context) current. With g_bindings_lock held. */
static bool bound_anywhere(const void *h, bool context)
{
    int i;
    for (i = 0; i < BINDINGS; i++) {
        if (!g_bindings[i].tid) continue;
        if (context ? g_bindings[i].ctx == h : (g_bindings[i].draw == h || g_bindings[i].read == h)) return true;
    }
    return false;
}

/* What the calling thread has current now (nothing: its slot freed). */
static void binding_set(EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    u32 me = mg_thread_self_id();
    int i, free_at = -1;
    mg_lock_acquire(&g_bindings_lock);
    for (i = 0; i < BINDINGS; i++) {
        if (g_bindings[i].tid == me) break;
        if (!g_bindings[i].tid && free_at < 0) free_at = i;
    }
    if (i == BINDINGS) i = ctx ? free_at : -1;
    if (i >= 0) {
        g_bindings[i].tid = ctx ? me : 0;
        g_bindings[i].draw = ctx ? draw : NULL;
        g_bindings[i].read = ctx ? read : NULL;
        g_bindings[i].ctx = ctx;
    }
    mg_lock_release(&g_bindings_lock);
}

/* A pbuffer or a context to end that a thread has current: put off, true; false to end it now. */
static bool doom(EGLDisplay d, void *h, bool context)
{
    bool later = false;
    int i;
    if (!h) return false;
    mg_lock_acquire(&g_bindings_lock);
    if (bound_anywhere(h, context)) {
        for (i = 0; i < g_ndoomed; i++)
            if (g_doomed[i].h == h && g_doomed[i].context == context) break;
        if (i < g_ndoomed) {
            later = true;
        } else if (g_ndoomed < (i32)MG_COUNT(g_doomed)) {
            g_doomed[g_ndoomed].d = d;
            g_doomed[g_ndoomed].h = h;
            g_doomed[g_ndoomed].context = context;
            g_ndoomed++;
            later = true;
        }
    }
    mg_lock_release(&g_bindings_lock);
    if (later) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) < 10)
            mg_info("egl: a %s destroyed while it is current on a thread: ended once no thread has it current, as EGL has it", context ? "context" : "pbuffer");
    }
    return later;
}

/*
 * A window's own surface made current on the calling thread, or no longer: counted, and one that eglDestroySurface was
 * asked to end while it was current somewhere ends when the last thread lets it go. EGL defers it so, and Android's does:
 * HERE WeGo's UI thread destroys its map's surface and makes a new one while its render thread is still drawing a frame in
 * the old one, which it makes current again only after. Ended at once, the surface's texture and EGL's own went from under
 * that frame, and ANGLE ended the app (Framebuffer11::markAttachmentsDirty at address 4, packages 498 and 499).
 */
static void surface_hold(surface *s)
{
    if (!s) return;
    mg_lock_acquire(&g_surfaces_lock);
    s->current++;
    mg_lock_release(&g_surfaces_lock);
}

static void surface_let_go(surface *s)
{
    bool end;
    if (!s) return;
    mg_lock_acquire(&g_surfaces_lock);
    if (s->current > 0) s->current--;
    end = s->current == 0 && s->doomed && s->native;
    mg_lock_release(&g_surfaces_lock);
    if (end) {
        mg_info("egl: a window surface destroyed while it was current is ended now that no thread has it current");
        window_surface_end(s);
    }
}

/* A surface of EGL's own (not a window's) ended: ANGLE's, and the entry the layer kept for it. */
static EGLBoolean surface_end_now(EGLDisplay d, EGLSurface handle)
{
    fn_destroy_surface real = A(fn_destroy_surface, "eglDestroySurface");
#if MG_MOBILE_GRAPHICS
    surface *s = surface_of(handle);
    EGLBoolean ok = real ? real(d, handle) : 0;
    if (s) {
        const megler_run_config *run = mg_run_config();
        if (s->from_host && run->window.release_target) shell_release_target();
        if (s->window) mg_nwindow_release(s->window);
        free_entry(s);
    }
#else
    mg_nwindow *window = NULL;
    surface *s;
    EGLBoolean ok;
    mg_lock_acquire(&g_host_target_lock);
    s = surface_of(handle);
    ok = real ? real(d, handle) : 0;
    if (ok && s) {
        const megler_run_config *run = mg_run_config();
        if (g_host_target_owner == s) {
            g_host_target_owner = NULL;
            if (run->window.release_target) shell_release_target();
        }
        window = s->window;
        free_entry(s);
    }
    mg_lock_release(&g_host_target_lock);
    if (window) mg_nwindow_release(window);
#endif
    return ok;
}

static EGLBoolean g_eglDestroySurface(EGLDisplay d, EGLSurface handle)
{
    surface *w = window_surface(handle);
    mg_trace("eglDestroySurface(%p)%s", handle, w ? ", a window's" : "");
    if (w) {
        bool later;
        mg_lock_acquire(&g_surfaces_lock);
        later = w->current > 0;
        if (later) w->doomed = true;
        mg_lock_release(&g_surfaces_lock);
        if (later) {
            static volatile i32 said;
            if (mg_atomic_add(&said, 1) < 10) mg_info("egl: a window surface destroyed while it is current on a thread: ended once no thread has it current, as EGL has it");
            return 1;
        }
        window_surface_end(w);
        return 1;
    }
    if (doom(d, handle, false)) return 1;
    return surface_end_now(d, handle);
}

static EGLBoolean g_eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext ctx);
static EGLContext turn_own_ctx(void);
static void turn_forget(EGLDisplay d);

/*
 * A context destroyed: put off while another thread has it current (doom). The calling thread's own current one is let
 * go of on it first, and ended now: an app that destroys the context it has current is done with it (Yandex Maps' map
 * probes OpenGL ES 3 so as it starts), and kept current it counted as a second thread with a context for the whole run,
 * which had every frame of its map's thread made current again after the other's turns -- where ANGLE ended it (package
 * 530).
 */
static bool kept_context_ends(EGLDisplay d, EGLContext ctx, u32 textures);

static EGLBoolean g_eglDestroyContext(EGLDisplay d, EGLContext ctx)
{
    fn_destroy_context real = A(fn_destroy_context, "eglDestroyContext");
    u32 textures = live_textures(ctx);
    mg_trace("eglDestroyContext(%p)%s", ctx, ctx && turn_own_ctx() == ctx ? ", current here" : "");
    if (ctx && turn_own_ctx() == ctx) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) < 5) mg_info("egl: a thread destroyed the context it has current: let go of on that thread, and ended");
        g_eglMakeCurrent(d, NULL, NULL, NULL);
    }
    live_remove(ctx);
    /* (Kept while EGL images of its textures live, and destroyed with the last of them: "images of textures ANGLE cannot copy".) */
    if (kept_context_ends(d, ctx, textures)) return 1;
    if (doom(d, ctx, true)) return 1;
    if (!real || !real(d, ctx)) return 0;
    turn_forget(d);
    /* The last context of a share group gone: its textures' names are free (mg_gltex.c's spaces). */
    if (textures && !live_group_has(textures)) mg_gltex_group_gone(textures);
    return 1;
}

/* After a thread's make-current: what was put off and no thread has current any more, ended now (in the thread's turn). */
static void doomed_sweep(void)
{
    if (!g_ndoomed) return;
    for (;;) {
        EGLDisplay d = NULL;
        void *h = NULL;
        bool context = false, found = false;
        int i;
        mg_lock_acquire(&g_bindings_lock);
        for (i = 0; i < g_ndoomed; i++)
            if (!bound_anywhere(g_doomed[i].h, g_doomed[i].context)) {
                d = g_doomed[i].d;
                h = g_doomed[i].h;
                context = g_doomed[i].context;
                g_doomed[i] = g_doomed[g_ndoomed - 1];
                g_ndoomed--;
                found = true;
                break;
            }
        mg_lock_release(&g_bindings_lock);
        if (!found) return;
        if (context) {
            fn_destroy_context real = A(fn_destroy_context, "eglDestroyContext");
            if (real && real(d, (EGLContext)h)) turn_forget(d);
        } else {
            surface_end_now(d, (EGLSurface)h);
        }
    }
}

static EGLBoolean g_eglQuerySurface(EGLDisplay d, EGLSurface handle, EGLint attrib, EGLint *value)
{
    fn_query_surface real = A(fn_query_surface, "eglQuerySurface");
    surface *w = window_surface(handle), *s;
    if (w) {
        int width = 0, height = 0;
        EGLSurface h = window_real(w, &width, &height);
        /*
         * The window's size as it is now, not the surface's until its next swap makes it that (mg_java_gl.c): Android's EGL
         * asks the window each time (Mesa's droid_query_surface: ANATIVEWINDOW_QUERY_DEFAULT_WIDTH), so an app that sizes
         * its drawing by the query the moment surfaceChanged tells it of a new size gets the new one. Here it got the old:
         * DevilutionX, its window grown from 1600x1200 to 2560x1600 as it started on a PC, showed its picture at 1600x1200
         * in the top left corner of the larger window, as a viewport sized by the old answer and placed by the new would
         * (issue #65; SDL sizes its viewport as it hears of the change).
         */
        if (!w->ring && w->window && w->window->ops && w->window->ops->egl_size && mg_nwindow_valid(w->window)) {
            int now_w = 0, now_h = 0;
            w->window->ops->egl_size(w->window, &now_w, &now_h);
            if (now_w > 0 && now_h > 0) {
                width = now_w;
                height = now_h;
            }
        }
        if (attrib == EGL_WIDTH || attrib == EGL_HEIGHT) {
            if (value) *value = attrib == EGL_WIDTH ? width : height;
            return 1;
        }
        return real ? real(d, h, attrib, value) : 0;
    }
    s = surface_of(handle);
    if (s && attrib == EGL_WIDTH) {
        *value = s->width;
        return 1;
    }
    if (s && attrib == EGL_HEIGHT) {
        *value = s->height;
        return 1;
    }
    return real ? real(d, handle, attrib, value) : 0;
}

/*
 * The surfaces the app makes current are what EGL is given for them (real_of); which of the windows' own are current on this
 * thread is kept, for eglGetCurrentSurface, a swap, and a surface replaced under the app's handle.
 */
/* ------------------------------------------------------------- GL errors
 *
 * The flag trace-gl-errors: what ANGLE finds wrong with an app's OpenGL ES, in the log. Each context an app makes current
 * gets ANGLE's debug output (GL_KHR_debug) with a callback of the layer's, which logs ANGLE's errors, warnings and
 * performance notes -- the first five of each message, then every hundredth with its count -- and a shader that does not
 * compile or a program that does not link is said with its info log (glCompileShader and glLinkProgram go through the
 * layer while the flag is on). A scene drawn only in part is usually ANGLE refusing draws or shaders, of which an app says
 * nothing itself. At most 3000 lines a run.
 */
typedef void (*fn_debug_proc)(u32 source, u32 type, u32 id, u32 severity, i32 length, const char *message, const void *user);
typedef void (*fn_debug_callback)(fn_debug_proc proc, const void *user);
typedef void (*fn_debug_control)(u32 source, u32 type, u32 severity, i32 count, const u32 *ids, u8 enabled);
typedef void (*fn_gl_enum)(u32 cap);
typedef void (*fn_gl_uint)(u32 name);
typedef void (*fn_get_iv)(u32 name, u32 pname, i32 *value);
typedef void (*fn_get_log)(u32 name, i32 size, i32 *length, char *log);

static int g_gl_errors = -1;
static volatile i32 g_gl_error_lines;
static mg_lock g_gl_errors_lock = MG_LOCK_INIT;
static struct {
    u32 hash, count;
} g_gl_seen[512];
static EGLContext g_gl_debugged[64];
static fn_gl_uint h_compile_shader, h_link_program;

static bool gl_errors_wanted(void)
{
    if (g_gl_errors < 0) g_gl_errors = mg_flag("trace-gl-errors") ? 1 : 0;
    return g_gl_errors != 0;
}

static bool gl_error_line_left(void) { return mg_atomic_add(&g_gl_error_lines, 1) <= 3000; }

static void gl_debug_message(u32 source, u32 type, u32 id, u32 severity, i32 length, const char *message, const void *user)
{
    static const char *const k_types[] = { "error", "deprecated", "undefined behaviour", "portability", "performance", "other" };
    u32 hash = 2166136261u, count = 0;
    const char *m;
    int i, n = 0;
    (void)source;
    (void)user;
    if (!message) return;
    for (m = message; *m && (length < 0 || m - message < length); m++) hash = (hash ^ (u8)*m) * 16777619u;
    hash ^= type * 31u + id;
    mg_lock_acquire(&g_gl_errors_lock);
    for (i = 0; i < (int)MG_COUNT(g_gl_seen); i++) {
        u32 at = (hash + (u32)i) & (MG_COUNT(g_gl_seen) - 1);
        if (!g_gl_seen[at].count || g_gl_seen[at].hash == hash) {
            g_gl_seen[at].hash = hash;
            count = ++g_gl_seen[at].count;
            break;
        }
    }
    mg_lock_release(&g_gl_errors_lock);
    if (count > 5 && count % 100) return;
    if (!gl_error_line_left()) return;
    n = length >= 0 && length < 600 ? length : 600;
    mg_info("gl: ANGLE says (%s, severity 0x%x, %u time%s): %.*s", type >= 0x824C && type <= 0x8251 ? k_types[type - 0x824C] : "message", (unsigned)severity,
            (unsigned)count, count == 1 ? "" : "s", n, message);
}

/* The calling thread's context, just made current: ANGLE's debug output to the layer's callback, the first time. */
static void gl_debug_context(EGLContext ctx)
{
    fn_gl_enum enable = A(fn_gl_enum, "glEnable");
    fn_debug_callback set = A(fn_debug_callback, "glDebugMessageCallbackKHR");
    fn_debug_control control = A(fn_debug_control, "glDebugMessageControlKHR");
    size_t i, free_at = MG_COUNT(g_gl_debugged);
    mg_lock_acquire(&g_gl_errors_lock);
    for (i = 0; i < MG_COUNT(g_gl_debugged); i++) {
        if (g_gl_debugged[i] == ctx) {
            mg_lock_release(&g_gl_errors_lock);
            return;
        }
        if (!g_gl_debugged[i] && free_at == MG_COUNT(g_gl_debugged)) free_at = i;
    }
    if (free_at < MG_COUNT(g_gl_debugged)) g_gl_debugged[free_at] = ctx;
    mg_lock_release(&g_gl_errors_lock);
    if (!set) set = A(fn_debug_callback, "glDebugMessageCallback");
    if (!control) control = A(fn_debug_control, "glDebugMessageControl");
    if (!enable || !set) return;
    enable(0x92E0);                                    /* GL_DEBUG_OUTPUT */
    enable(0x8242);                                    /* GL_DEBUG_OUTPUT_SYNCHRONOUS: said on the thread that made the call */
    set(gl_debug_message, NULL);
    if (control) control(0x1100, 0x1100, 0x1100, 0, NULL, 1);    /* GL_DONT_CARE: all of them */
    if (gl_error_line_left()) mg_info("gl: ANGLE's debug output is on for context %p (the flag trace-gl-errors)", (void *)ctx);
}

static void gl_said_log(bool program, u32 name)
{
    fn_get_log get_log = A(fn_get_log, program ? "glGetProgramInfoLog" : "glGetShaderInfoLog");
    fn_get_iv get = A(fn_get_iv, program ? "glGetProgramiv" : "glGetShaderiv");
    char log[1200];
    i32 ok = 1, type = 0, length = 0;
    if (!get) return;
    get(name, program ? 0x8B82 : 0x8B81, &ok);           /* GL_LINK_STATUS, GL_COMPILE_STATUS */
    if (ok) return;
    if (!program) get(name, 0x8B4F, &type);              /* GL_SHADER_TYPE */
    log[0] = 0;
    if (get_log) get_log(name, (i32)sizeof(log) - 1, &length, log);
    log[length > 0 && length < (i32)sizeof(log) ? length : (i32)sizeof(log) - 1] = 0;
    if (gl_error_line_left())
        mg_info("gl: %s %u did not %s: %s", program ? "program" : type == 0x8B31 ? "vertex shader" : type == 0x8B30 ? "fragment shader" : "shader", (unsigned)name,
                program ? "link" : "compile", log[0] ? log : "(no log)");
}

/*
 * The flag trace-shader-time: what an app's shaders and programs cost the threads that make them -- each glCompileShader
 * timed with its compile resolved (GL_COMPILE_STATUS asked at once, as the app asks before it links: ANGLE translates the
 * GLSL to HLSL, or loads what it translated before from its cache, cacheCompiledShader), each glLinkProgram with its link
 * (GL_LINK_STATUS: d3dcompiler compiles the HLSL, or the program is found in the cache). A line at the 1st, 10th, 25th
 * and every 25th after: the counts, the milliseconds in all and the longest, and what ANGLE's cache gave so far. To
 * compare a start with the flag no-shader-cache and one without.
 */
static int g_shader_time = -1;
static mg_lock g_shader_time_lock = MG_LOCK_INIT;
static struct {
    int compiles, links;
    u64 compile_ns, link_ns, compile_max, link_max;
} g_st;

static bool shader_time_wanted(void)
{
    if (g_shader_time < 0) g_shader_time = mg_flag("trace-shader-time") ? 1 : 0;
    return g_shader_time != 0;
}

static void shader_time_add(bool link, u64 ns)
{
    int n, found = 0, missed = 0;
    mg_lock_acquire(&g_shader_time_lock);
    if (link) {
        n = ++g_st.links;
        g_st.link_ns += ns;
        if (ns > g_st.link_max) g_st.link_max = ns;
    } else {
        n = ++g_st.compiles;
        g_st.compile_ns += ns;
        if (ns > g_st.compile_max) g_st.compile_max = ns;
    }
    mg_lock_release(&g_shader_time_lock);
    if (n != 1 && n != 10 && n % 25) return;
    mg_egl_blob_counts(&found, &missed, NULL);
    mg_info("gl: shader time (the flag trace-shader-time): %d shaders compiled in %u ms (the longest %u ms), %d programs linked in "
            "%u ms (the longest %u ms); ANGLE's cache so far: %d found, %d not%s", g_st.compiles, (unsigned)(g_st.compile_ns / 1000000),
            (unsigned)(g_st.compile_max / 1000000), g_st.links, (unsigned)(g_st.link_ns / 1000000), (unsigned)(g_st.link_max / 1000000), found,
            missed, mg_flag("no-shader-cache") ? " (no-shader-cache: shaders translated each time)" : "");
}

static void w_compile_shader(u32 shader)
{
    u64 t0 = shader_time_wanted() ? mg_time_monotonic_ns() : 0;
    h_compile_shader(shader);
    if (t0) {
        fn_get_iv get = A(fn_get_iv, "glGetShaderiv");
        i32 ok = 0;
        if (get) get(shader, 0x8B81, &ok);
        shader_time_add(false, mg_time_monotonic_ns() - t0);
    }
    if (gl_errors_wanted()) gl_said_log(false, shader);
}

static void w_link_program(u32 program)
{
    u64 t0 = shader_time_wanted() ? mg_time_monotonic_ns() : 0;
    h_link_program(program);
    if (t0) {
        fn_get_iv get = A(fn_get_iv, "glGetProgramiv");
        i32 ok = 0;
        if (get) get(program, 0x8B82, &ok);
        shader_time_add(true, mg_time_monotonic_ns() - t0);
    }
    if (gl_errors_wanted()) gl_said_log(true, program);
}

/* ---------------------------------------------------------------- turns
 *
 * ANGLE's Direct3D 11 renderer belongs to a display and serves every context made on it with one state manager and its
 * device's one immediate context, and counts on the display's contexts taking turns, each made current again before it
 * draws after another (webview_display above). As gecko-w10m builds it, ANGLE locks a context's share group, not the
 * display: two threads that keep contexts of one display current and call at once run in it at once, and either draws with
 * what the other left bound. HERE WeGo compiles its shaders on one thread while it draws on another, and in Yandex Maps a
 * thread of Google Play services' made a context of its own while the map drew: both ended in glDrawElements, ANGLE marking
 * a framebuffer's attachments through a null pointer (packages 501-503).
 *
 * So every function of EGL's and OpenGL ES's that the app is given (mg_egl_resolve), and that the layer's own Java natives
 * call (mg_egl_host), goes through a thunk that takes its display's turn around the call. Until a thread makes a context of
 * a display current while another thread has one of it current, nothing is taken: one thread drawing, as most apps do,
 * pays the thunk alone. From then on every call of that display's threads holds the display's lock (a thread's calls inside
 * its own nest in its turn), and a call of a thread whose context is not the one ANGLE last had current first makes it
 * current again -- none, then its own --, which is what has ANGLE set its whole state again. The app's display and the
 * WebView's take turns each of their own. The flag no-gl-turns leaves the thunks out. On Mesa there are neither thunks
 * (turn_thunk) nor turns (turn_before): its contexts need none; the flag gl-turns has them there too.
 *
 * The layer's own code that calls ANGLE on an app's thread takes the turn too (mg_egl_external_upload), and so does a job of
 * a hardware buffers' thread (buffer_job_run); a job for a thread that holds the display's turn and waits for it runs in
 * that turn, lent, as the two never run at once.
 *
 * The turns go round. The display's lock is no queue: a thread that calls again as soon as its call ends takes it again
 * before a thread woken for it runs, and one thread drawing without a pause kept the others out for as long as it drew --
 * HERE WeGo's map's render thread, while Flutter's raster thread waited with the app's whole interface (package 681). So a
 * thread whose calls have had the display for a slice (TURN_SLICE) while another waits for it lets that one in before its
 * next call, and waits until it has had it (TURN_YIELD at the most): a slice, not a call, so that what the turns cost --
 * each context made current again -- stays a few hundred times a second. And a thread that holds the display's turn
 * through a wait that makes no call of EGL's or OpenGL ES's -- a swap's pacing, the shell taking its frame, which may wait
 * for the screen -- lets go of it meanwhile (mg_egl_turn_pause): a swap held every other thread of the display out for
 * the sixtieth of a second it slept, and for the shell's Present.
 */
#define TURN_SLICE 4000000ull
#define TURN_YIELD 4000000ull
typedef struct turn_thread turn_thread;
typedef struct gl_turn {
    mg_lock lock;
    EGLContext last;                   /* the context ANGLE last had current on this display */
    volatile i32 on;                   /* its calls take turns */
    volatile i32 threads;              /* threads with a context of this display current */
    volatile i32 loose;                /* calls under way that began before turns were on */
    volatile i32 switches;             /* times a context was made current again for its turn */
    u64 switch_ns;
    const char *whose;
    volatile i32 waiting;              /* threads waiting for the display's lock */
    volatile i32 handovers;            /* times a thread had the lock after another thread's calls */
    volatile i32 yields;               /* times a thread let a waiting one in after its slice */
    turn_thread *owner;                /* the thread whose run of calls has the display now */
    u64 run_since;                     /* when that run began */
} gl_turn;
static gl_turn g_turn_app = { MG_LOCK_INIT, NULL, 0, 0, 0, 0, 0, "the app's", 0, 0, 0, NULL, 0 };
static gl_turn g_turn_web = { MG_LOCK_INIT, NULL, 0, 0, 0, 0, 0, "the WebView's", 0, 0, 0, NULL, 0 };

#define TURN_DEPTH 64
struct turn_thread {
    int depth;                         /* calls of EGL and OpenGL ES under way on this thread, one inside another */
    gl_turn *held;                     /* the display whose lock the outermost holds */
    gl_turn *loose;                    /* the display whose loose calls the outermost is counted in */
    gl_turn *lent;                     /* a job's: the display whose turn the thread it works for holds */
    struct turn_thread *lender;        /* a job's: that thread */
    EGLDisplay dpy;                    /* what this thread has current, as ANGLE was given it */
    EGLSurface draw, read;
    EGLContext ctx;
    mg_addr lr[TURN_DEPTH];            /* the return addresses of the thunks' callers */
};
static MG_THREAD_LOCAL turn_thread t_turn;

static gl_turn *turn_of(EGLDisplay d) { return d && d == g_webview_display ? &g_turn_web : &g_turn_app; }
static EGLContext turn_own_ctx(void) { return t_turn.ctx; }

/* The calling thread's context made current again for its turn: none, then its own, and ANGLE sets its whole state again. */
static void turn_refresh(turn_thread *t, gl_turn *g)
{
    fn_make_current make = A(fn_make_current, "eglMakeCurrent");
    u64 t0 = mg_time_monotonic_ns();
    i32 n;
    mg_trace("turn: ctx %p (draw %p, read %p) made current again after %p's", t->ctx, t->draw, t->read, g->last);
    if (!make || !make(t->dpy, NULL, NULL, NULL) || !make(t->dpy, t->draw, t->read, t->ctx)) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 5) mg_warn("egl: a thread's context could not be made current again for its turn on %s display", g->whose);
    }
    g->last = t->ctx;
    g->switch_ns += mg_time_monotonic_ns() - t0;
    n = mg_atomic_add(&g->switches, 1);
    if (n == 1 || n == 10 || n == 100 || n == 1000 || n == 10000 || n == 100000)
        mg_info("egl: %d time%s a thread's context made current again for its turn on %s display, %.1f ms in all", (int)n, n == 1 ? "" : "s",
                g->whose, (double)g->switch_ns / 1e6);
}

/*
 * The display's lock, for a call of the calling thread's: when its run of calls has had the display for a slice while
 * another thread waits for it, that one first (and waited for, TURN_YIELD at the most).
 */
static void turn_lock(gl_turn *g, turn_thread *t)
{
    u64 now;
    if (g->owner == t && g->waiting > 0 && (now = mg_time_monotonic_ns()) - g->run_since >= TURN_SLICE) {
        i32 seen = g->handovers, n = mg_atomic_add(&g->yields, 1), tries;
        /* (The waiting thread was woken when the lock was let go of: it has it at once, mostly. Else this one sleeps a little.) */
        for (tries = 0; g->handovers == seen && g->waiting > 0 && mg_time_monotonic_ns() - now < TURN_YIELD; tries++) {
            if (tries < 16) mg_thread_yield();
            else mg_sleep_ns(100000ull);
        }
        if (n == 1 || n == 100 || n == 10000 || n == 1000000)
            mg_info("egl: %d time%s a thread's calls had %s display for %d ms while another thread waited, and let it in (%d handovers in all)",
                    (int)n, n == 1 ? "" : "s", g->whose, (int)(TURN_SLICE / 1000000ull), (int)g->handovers);
    }
    mg_atomic_add(&g->waiting, 1);
    mg_lock_acquire(&g->lock);
    mg_atomic_add(&g->waiting, -1);
    if (g->owner != t) {
        g->owner = t;
        g->run_since = mg_time_monotonic_ns();
        mg_atomic_add(&g->handovers, 1);
    }
}

/*
 * (Of the thread `t`, the calling thread's own: the thunks find it once for each call -- each reach of a thread-local
 * variable of the core's is a call into the host, ndk/mg_crt_bridge.c's -- and give it on.)
 */
static void turn_begin_of(turn_thread *t)
{
    gl_turn *g;
    if (t->depth++) return;
    g = turn_of(t->dpy);
    if (t->lent == g) {
        /* A job for a thread that holds this display's turn and waits for the job: in that turn. */
        if (t->ctx && g->last != t->ctx) turn_refresh(t, g);
        return;
    }
    if (!g->on) {
        mg_atomic_add(&g->loose, 1);
        t->loose = g;
        if (!g->on) return;
        /* Turns came on as this call began: it waits for its turn as the rest do. */
        mg_atomic_add(&g->loose, -1);
        t->loose = NULL;
    }
    turn_lock(g, t);
    t->held = g;
    if (t->ctx && g->last != t->ctx) turn_refresh(t, g);
}

static void turn_end_of(turn_thread *t)
{
    if (--t->depth) return;
    if (t->loose) {
        mg_atomic_add(&t->loose->loose, -1);
        t->loose = NULL;
    }
    if (t->held) {
        gl_turn *g = t->held;
        t->held = NULL;
        mg_lock_release(&g->lock);
    }
}

static void turn_begin(void) { turn_begin_of(&t_turn); }
static void turn_end(void) { turn_end_of(&t_turn); }

/*
 * Before a make-current of `ctx` on `d` (inside turn_begin): a second thread with a context of the display current turns
 * turns on, once the calls already under way that began before have ended -- not this thread's own, nor the one a job of
 * this thread's works for --, and the make-current itself is in the display's turn.
 */
static void turn_before(EGLDisplay d, EGLContext ctx)
{
    turn_thread *t = &t_turn;
    gl_turn *g = turn_of(d);
    i32 others;
    int waited;
    if (!ctx) return;
    others = g->threads - (t->ctx && turn_of(t->dpy) == g ? 1 : 0);
    /*
     * Not on Mesa. Its contexts are each the driver's own -- a Gallium context apiece, what their screen shares locked -- so
     * two threads drawing at once need no turns, and a turn's making current again had Mesa flush the context it left at
     * every handover: Asphalt 9's race at 20.8 frames a second with the turns, 26.8 without. (On Mesa the thunks are left
     * out altogether as a rule, turn_thunk; the flag gl-turns has them, and the turns, there too.)
     */
    if (others > 0 && mg_egl_is_mesa() && !mg_flag("gl-turns")) {
        static volatile i32 said;
        if (!mg_atomic_xchg(&said, 1))
            mg_info("egl: two threads have contexts of %s display current at once; on Mesa their calls take no turns", g->whose);
        return;
    }
    if (others > 0 && !mg_atomic_xchg(&g->on, 1)) {
        for (waited = 0; waited < 100; waited++) {
            if (g->loose - (t->loose == g) - (t->lender && t->lender->loose == g) <= 0) break;
            mg_sleep_ns(500000ull);
        }
        mg_info("egl: two threads have contexts of %s display current at once; their calls of EGL and OpenGL ES take turns from now on%s",
                g->whose, waited == 100 ? " (a call under way had not ended after 50 ms)" : "");
    }
    if (g->on && !t->held && t->lent != g) {
        if (t->loose) {
            mg_atomic_add(&t->loose->loose, -1);
            t->loose = NULL;
        }
        turn_lock(g, t);
        t->held = g;
    }
}

void *mg_egl_turn_pause(void)
{
    turn_thread *t = &t_turn;
    gl_turn *g = t->held;
    if (!g) return NULL;
    t->held = NULL;
    mg_lock_release(&g->lock);
    return g;
}

void mg_egl_turn_resume(void *paused)
{
    turn_thread *t = &t_turn;
    gl_turn *g = (gl_turn *)paused;
    if (!g) return;
    turn_lock(g, t);
    t->held = g;
    if (t->ctx && g->last != t->ctx) turn_refresh(t, g);
}

/* After a make-current that EGL took: what the calling thread has current now, as ANGLE was given it. */
static void turn_bound(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    turn_thread *t = &t_turn;
    if (t->ctx) mg_atomic_add(&turn_of(t->dpy)->threads, -1);
    t->dpy = ctx ? d : NULL;
    t->draw = ctx ? draw : NULL;
    t->read = ctx ? read : NULL;
    t->ctx = ctx;
    if (ctx) {
        gl_turn *g = turn_of(d);
        mg_atomic_add(&g->threads, 1);
        g->last = ctx;
    }
    binding_set(draw, read, ctx);
    doomed_sweep();
}

/*
 * A context ANGLE has ended: to let go of its objects ANGLE made it current, and then the calling thread's own again -- for a
 * thread with none, no context at all -- so the display's last is no thread's now, and the next call of whichever thread has
 * a context makes its own current again. Google Play services' probe of OpenGL ES made and ended a context every few
 * milliseconds on a thread of its own while the WebView drew Play Store's sign-in, and the WebView's next glDrawArrays read
 * ANGLE's state manager through a null pointer (StateManager11::updateState, package 569; mg_gl_tests.c, test_turns_destroy).
 */
static void turn_forget(EGLDisplay d) { turn_of(d)->last = NULL; }

/* A make-current of the layer's own, in the calling thread's turn: ANGLE last had `ctx` current on that display. */
static void turn_made_current(EGLDisplay d, EGLContext ctx) { turn_of(d)->last = ctx; }

/* After a lent job: ANGLE last had the job's context current, and this thread goes on in its turn with its own. */
static void turn_back(void)
{
    turn_thread *t = &t_turn;
    if (t->held && t->ctx && t->held->last != t->ctx) turn_refresh(t, t->held);
}

#if MG_GUEST_CODE
/*
 * The thunks: one block, written once, of the bodies and a short entry for each slot, which puts the slot's number where
 * the body looks for it and jumps there. A body keeps the arguments as they came (the registers that carry them; those on
 * the stack are left as the caller put them, the function finding them where it would), takes the turn (turn_enter: it
 * keeps the caller's return address and gives the slot's function), calls the function, gives the turn back (turn_leave:
 * it gives the return address back) and returns the function's result as the function left it.
 *
 * On 32-bit ARM the entry is movw r12, #slot and a jump; the guests' body is for Android's soft-float calls, the layer's own
 * (mg_egl_host, Windows' and Linux's hard-float calls) keeps d0-d7 for the function too, and d0 of its result.
 *
 * On the desktop's processors (docs/DESKTOP.md) the core's convention is Android's, the guests' and the layer's alike, and
 * one body serves both. The function is called with the caller's stack as it was, its return address the body's own: on x86
 * and x86-64 the body puts that in the place of the caller's (turn_enter has kept it) and jumps to the function; on ARM64 it
 * calls it with the caller's stack pointer, as 32-bit ARM's does. x86-64 keeps rdi, rsi, rdx, rcx, r8, r9, rax (the vector
 * count of a variadic call) and xmm0-xmm7 around turn_enter, and rax, rdx, xmm0 and xmm1 of the result around turn_leave,
 * the slot coming in r11 (scratch, no argument's); x86 keeps ecx and edx (the arguments are on the stack), and eax and edx
 * of the result, the slot coming in eax; ARM64 keeps x0-x8 and q0-q7, and x0, x1, q0 and q1 of the result, the slot coming
 * in x16. These turns were ARM's alone before: on the desktop two threads of Chromium's drew in ANGLE's one state manager at
 * once, and the WebView ended in its first page's glDrawArrays, ANGLE marking a framebuffer's attachments through a pointer
 * that was not one (Framebuffer11::markAttachmentsDirty) -- what packages 501-503 did on the phone before the turns.
 */
#define TURN_GUEST 2048
#define TURN_HOST 512
#if MG_HOST_ARM32
#define TURN_ENTRY 12
#define TURN_ENTRIES_AT 128
#else
#define TURN_ENTRY 24
#define TURN_ENTRIES_AT 256
#endif
static void *g_turn_target[TURN_GUEST + TURN_HOST];
static int g_turn_used[2];
static u8 *g_turn_code;
static bool g_turn_tried;
static mg_lock g_turn_slots_lock = MG_LOCK_INIT;

/*
 * The flag gl-census: what an app asks of OpenGL ES for a frame, counted -- what a game whose GL thread is busy on ANGLE
 * makes ANGLE's Direct3D 11 back end do. Every function of EGL's and OpenGL ES's the app calls, by the thunks' slots
 * (turn_enter: with the turns' thunks only, not on Mesa or with no-gl-turns); and, through wrappers of their own, of its draws
 * and vertex formats what ANGLE does work of its own on the processor for -- indices of bytes (made 16-bit), triangle fans
 * and line loops (made lists), indices and vertices in the app's memory (copied for each draw), vertex formats Direct3D has
 * not (converted), and the uploads of buffers. Every ten seconds, at a swap, each as a number a frame (docs/PERFORMANCE.md,
 * "A game on ANGLE"). Counted without locks: the counts of two threads that call at once may lose one now and then.
 */
#define CENSUS_SLOTS 2560              /* TURN_GUEST + TURN_HOST */
#define CENSUS_FORMATS 24
static int g_census = -1;
static const char *g_census_name[CENSUS_SLOTS];
static u32 g_census_calls[CENSUS_SLOTS];
static struct {
    u64 since;
    u32 frames;
    u32 elements, arrays, instanced, ranges;
    u32 idx_ubyte, idx_ushort, idx_uint, idx_client;
    u64 indices, vertices;
    u32 modes[8];                      /* GL_POINTS .. GL_TRIANGLE_FAN */
    u32 attribs, attrib_client;
    struct {
        u32 key, n;
    } formats[CENSUS_FORMATS];
    u32 formats_other;
    u32 data, sub, maps;
    u64 data_bytes, sub_bytes, map_bytes;
} CN;

static bool census_wanted(void)
{
    if (g_census < 0) g_census = mg_flag("gl-census") ? 1 : 0;
    return g_census > 0;
}

typedef void (*fn_cn_get_integer)(u32, i32 *);
static fn_cn_get_integer h_cn_get_integer;

/* The buffer bound to `binding` now (GL_ARRAY_BUFFER_BINDING, GL_ELEMENT_ARRAY_BUFFER_BINDING); -1 when it cannot be asked. */
static i32 census_bound(u32 binding)
{
    i32 v = -1;
    if (!h_cn_get_integer) h_cn_get_integer = (fn_cn_get_integer)angle("glGetIntegerv");
    if (h_cn_get_integer) h_cn_get_integer(binding, &v);
    return v;
}

static void census_mode(u32 mode)
{
    if (mode < 8) CN.modes[mode]++;
}

static void census_indices(u32 type, i32 count, const void *indices)
{
    if (type == 0x1401) CN.idx_ubyte++;
    else if (type == 0x1403) CN.idx_ushort++;
    else if (type == 0x1405) CN.idx_uint++;
    if (count > 0) CN.indices += (u64)count;
    if (census_bound(0x8895) == 0 && indices) CN.idx_client++;
}

typedef void (*fn_cn_arrays)(u32, i32, i32);
typedef void (*fn_cn_elements)(u32, i32, u32, const void *);
typedef void (*fn_cn_arrays_inst)(u32, i32, i32, i32);
typedef void (*fn_cn_elements_inst)(u32, i32, u32, const void *, i32);
typedef void (*fn_cn_range)(u32, u32, u32, i32, u32, const void *);
typedef void (*fn_cn_attrib)(u32, i32, u32, u8, i32, const void *);
typedef void (*fn_cn_attrib_i)(u32, i32, u32, i32, const void *);
typedef void (*fn_cn_buffer_data)(u32, intptr_t, const void *, u32);
typedef void (*fn_cn_buffer_sub)(u32, intptr_t, intptr_t, const void *);
typedef void *(*fn_cn_map)(u32, intptr_t, intptr_t, u32);
static fn_cn_arrays h_cn_arrays;
static fn_cn_elements h_cn_elements;
static fn_cn_arrays_inst h_cn_arrays_inst;
static fn_cn_elements_inst h_cn_elements_inst;
static fn_cn_range h_cn_range;
static fn_cn_attrib h_cn_attrib;
static fn_cn_attrib_i h_cn_attrib_i;
static fn_cn_buffer_data h_cn_buffer_data;
static fn_cn_buffer_sub h_cn_buffer_sub;
static fn_cn_map h_cn_map;

static void w_cn_arrays(u32 mode, i32 first, i32 count)
{
    CN.arrays++;
    census_mode(mode);
    if (count > 0) CN.vertices += (u64)count;
    h_cn_arrays(mode, first, count);
}

static void w_cn_elements(u32 mode, i32 count, u32 type, const void *indices)
{
    CN.elements++;
    census_mode(mode);
    census_indices(type, count, indices);
    h_cn_elements(mode, count, type, indices);
}

static void w_cn_arrays_inst(u32 mode, i32 first, i32 count, i32 instances)
{
    CN.arrays++;
    CN.instanced++;
    census_mode(mode);
    if (count > 0) CN.vertices += (u64)count;
    h_cn_arrays_inst(mode, first, count, instances);
}

static void w_cn_elements_inst(u32 mode, i32 count, u32 type, const void *indices, i32 instances)
{
    CN.elements++;
    CN.instanced++;
    census_mode(mode);
    census_indices(type, count, indices);
    h_cn_elements_inst(mode, count, type, indices, instances);
}

static void w_cn_range(u32 mode, u32 start, u32 end, i32 count, u32 type, const void *indices)
{
    CN.elements++;
    CN.ranges++;
    census_mode(mode);
    census_indices(type, count, indices);
    h_cn_range(mode, start, end, count, type, indices);
}

/* A vertex format, as type, size, normalized or integer, the stride and the offset modulo 4, and whether in the app's memory. */
static void census_format(u32 type, i32 size, int kind, i32 stride, const void *ptr)
{
    const bool client = census_bound(0x8894) == 0 && ptr;
    const u32 key = (type & 0xFFFFu) << 16 | ((u32)size & 7u) << 12 | (u32)kind << 10 | ((u32)stride & 3u) << 8 | ((u32)(mg_addr)ptr & 3u) << 6
                    | (client ? 1u : 0u) << 5;
    int i;
    CN.attribs++;
    if (client) CN.attrib_client++;
    for (i = 0; i < CENSUS_FORMATS && CN.formats[i].n && CN.formats[i].key != key; i++) {}
    if (i == CENSUS_FORMATS) {
        CN.formats_other++;
        return;
    }
    CN.formats[i].key = key;
    CN.formats[i].n++;
}

static void w_cn_attrib(u32 index, i32 size, u32 type, u8 normalized, i32 stride, const void *ptr)
{
    census_format(type, size, normalized ? 1 : 0, stride, ptr);
    h_cn_attrib(index, size, type, normalized, stride, ptr);
}

static void w_cn_attrib_i(u32 index, i32 size, u32 type, i32 stride, const void *ptr)
{
    census_format(type, size, 2, stride, ptr);
    h_cn_attrib_i(index, size, type, stride, ptr);
}

static void w_cn_buffer_data(u32 target, intptr_t size, const void *data, u32 usage)
{
    CN.data++;
    if (size > 0) CN.data_bytes += (u64)size;
    h_cn_buffer_data(target, size, data, usage);
}

static void w_cn_buffer_sub(u32 target, intptr_t offset, intptr_t size, const void *data)
{
    CN.sub++;
    if (size > 0) CN.sub_bytes += (u64)size;
    h_cn_buffer_sub(target, offset, size, data);
}

static void *w_cn_map(u32 target, intptr_t offset, intptr_t length, u32 access)
{
    CN.maps++;
    if (length > 0) CN.map_bytes += (u64)length;
    return h_cn_map(target, offset, length, access);
}

/* The function named, wrapped for gl-census; NULL for another name (or one ANGLE has not). */
static void *census_wrap(const char *name)
{
#define CN_WRAP(fname, h, type, w)              \
    if (!strcmp(name, fname)) {                 \
        if (!h) h = (type)angle(name);          \
        return h ? (void *)w : NULL;            \
    }
    CN_WRAP("glDrawArrays", h_cn_arrays, fn_cn_arrays, w_cn_arrays)
    CN_WRAP("glDrawElements", h_cn_elements, fn_cn_elements, w_cn_elements)
    CN_WRAP("glDrawArraysInstanced", h_cn_arrays_inst, fn_cn_arrays_inst, w_cn_arrays_inst)
    CN_WRAP("glDrawElementsInstanced", h_cn_elements_inst, fn_cn_elements_inst, w_cn_elements_inst)
    CN_WRAP("glDrawRangeElements", h_cn_range, fn_cn_range, w_cn_range)
    CN_WRAP("glVertexAttribPointer", h_cn_attrib, fn_cn_attrib, w_cn_attrib)
    CN_WRAP("glVertexAttribIPointer", h_cn_attrib_i, fn_cn_attrib_i, w_cn_attrib_i)
    CN_WRAP("glBufferData", h_cn_buffer_data, fn_cn_buffer_data, w_cn_buffer_data)
    CN_WRAP("glBufferSubData", h_cn_buffer_sub, fn_cn_buffer_sub, w_cn_buffer_sub)
    CN_WRAP("glMapBufferRange", h_cn_map, fn_cn_map, w_cn_map)
#undef CN_WRAP
    return NULL;
}

static const char *census_type(u32 type)
{
    switch (type) {
    case 0x1400: return "byte";
    case 0x1401: return "ubyte";
    case 0x1402: return "short";
    case 0x1403: return "ushort";
    case 0x1404: return "int";
    case 0x1405: return "uint";
    case 0x1406: return "float";
    case 0x140B: return "half";
    case 0x8D61: return "half-oes";
    case 0x140C: return "fixed";
    case 0x8368: return "uint-2-10-10-10";
    case 0x8D9F: return "int-2-10-10-10";
    default: return "other";
    }
}

/* At a swap: once ten seconds have gone by, the window's counts said, a frame's each, and started again. */
static void census_frame(void)
{
    const u64 now = mg_time_monotonic_ns();
    char line[1000];
    size_t at;
    double f;
    u32 all = 0, i, k;
    bool said[CENSUS_SLOTS];
    CN.frames++;
    if (!CN.since) {
        memset(g_census_calls, 0, sizeof(g_census_calls));
        memset(&CN, 0, sizeof(CN));
        CN.since = now;
        return;
    }
    if (now - CN.since < 10000000000ull) return;
    f = CN.frames ? (double)CN.frames : 1.0;
    for (i = 0; i < CENSUS_SLOTS; i++) all += g_census_calls[i];
    memset(said, 0, sizeof(said));
    at = (size_t)snprintf(line, sizeof(line), "gl census: %.1f s, %u frames (%.1f a second); a frame: %.0f calls of EGL and OpenGL ES, the most:",
                          (double)(now - CN.since) / 1e9, (unsigned)CN.frames, (double)CN.frames * 1e9 / (double)(now - CN.since), (double)all / f);
    for (k = 0; k < 40 && at + 60 < sizeof(line); k++) {
        int b = -1;
        for (i = 0; i < CENSUS_SLOTS; i++)
            if (!said[i] && g_census_calls[i] && (b < 0 || g_census_calls[i] > g_census_calls[b])) b = (int)i;
        if (b < 0 || (double)g_census_calls[b] / f < 0.5) break;
        said[b] = true;
        at += (size_t)snprintf(line + at, sizeof(line) - at, "%s %s%s %.1f", k ? "," : "", g_census_name[b] ? g_census_name[b] : "?",
                               b >= TURN_GUEST ? " (the layer's)" : "", (double)g_census_calls[b] / f);
    }
    mg_info("%s", line);
    mg_info("gl census: a frame's draws: %.1f of elements (%.1f of 16-bit indices, %.1f of bytes, %.1f of 32-bit; %.1f with the indices in the app's "
            "memory; %.0f indices), %.1f of arrays (%.0f vertices), %.1f instanced, %.1f of ranges; points %.1f, lines %.1f, line loops %.1f, line strips "
            "%.1f, triangles %.1f, triangle strips %.1f, triangle fans %.1f; buffers' data %.1f (%.1f KB), sub data %.1f (%.1f KB), maps %.1f (%.1f KB)",
            (double)CN.elements / f, (double)CN.idx_ushort / f, (double)CN.idx_ubyte / f, (double)CN.idx_uint / f, (double)CN.idx_client / f,
            (double)CN.indices / f, (double)CN.arrays / f, (double)CN.vertices / f, (double)CN.instanced / f, (double)CN.ranges / f,
            (double)CN.modes[0] / f, (double)CN.modes[1] / f, (double)CN.modes[2] / f, (double)CN.modes[3] / f, (double)CN.modes[4] / f,
            (double)CN.modes[5] / f, (double)CN.modes[6] / f, (double)CN.data / f, (double)CN.data_bytes / 1024.0 / f, (double)CN.sub / f,
            (double)CN.sub_bytes / 1024.0 / f, (double)CN.maps / f, (double)CN.map_bytes / 1024.0 / f);
    at = (size_t)snprintf(line, sizeof(line), "gl census: a frame's vertex formats set: %.1f (%.1f in the app's memory), as type x size, stride and offset "
                                              "modulo 4:", (double)CN.attribs / f, (double)CN.attrib_client / f);
    for (k = 0; k < CENSUS_FORMATS && at + 90 < sizeof(line); k++) {
        int b = -1;
        for (i = 0; i < CENSUS_FORMATS; i++)
            if (CN.formats[i].n && (b < 0 || CN.formats[i].n > CN.formats[b].n)) b = (int)i;
        if (b < 0) break;
        {
            const u32 key = CN.formats[b].key, kind = (key >> 10) & 3;
            at += (size_t)snprintf(line + at, sizeof(line) - at, "%s %s x%u%s s%u o%u%s %.1f", k ? "," : "", census_type(key >> 16), (key >> 12) & 7,
                                   kind == 1 ? " normalized" : kind == 2 ? " integer" : "", (key >> 8) & 3, (key >> 6) & 3, (key & 32) ? " app's memory" : "",
                                   (double)CN.formats[b].n / f);
        }
        CN.formats[b].n = 0;
    }
    if (CN.formats_other) at += (size_t)snprintf(line + at, sizeof(line) - at, ", others %.1f", (double)CN.formats_other / f);
    mg_info("%s", line);
    memset(g_census_calls, 0, sizeof(g_census_calls));
    memset(&CN, 0, sizeof(CN));
    CN.since = now;
}

static u32 g_census_swap = 0xFFFFFFFFu;     /* the slot of the app's eglSwapBuffers */

static void *turn_enter(mg_addr lr, u32 slot)
{
    turn_thread *t = &t_turn;
    if (g_census > 0) {
        g_census_calls[slot]++;
        if (slot == g_census_swap) census_frame();
    }
    if (t->depth < TURN_DEPTH) t->lr[t->depth] = lr;
    else mg_err("egl: calls of EGL and OpenGL ES %d deep, one inside another, on one thread: the deepest cannot return", t->depth);
    turn_begin_of(t);
    return g_turn_target[slot];
}

static mg_addr turn_leave(void)
{
    turn_thread *t = &t_turn;
    turn_end_of(t);
    return t->depth < TURN_DEPTH ? t->lr[t->depth] : 0;
}

#if MG_HOST_ARM32
static bool turn_code(void)
{
    static const u16 guest[] = {
        0xB40F,             /* push {r0-r3} */
        0x4670,             /* mov r0, lr */
        0x4661,             /* mov r1, r12: the slot */
        0xF8DF, 0xC018,     /* ldr.w r12, [pc, #24]: turn_enter */
        0x47E0,             /* blx r12 */
        0x4684,             /* mov r12, r0: the function */
        0xBC0F,             /* pop {r0-r3} */
        0x47E0,             /* blx r12 */
        0xB403,             /* push {r0, r1}: its result */
        0xF8DF, 0xC00C,     /* ldr.w r12, [pc, #12]: turn_leave */
        0x47E0,             /* blx r12 */
        0x4686,             /* mov lr, r0 */
        0xBC03,             /* pop {r0, r1} */
        0x4770,             /* bx lr */
    };
    static const u16 host[] = {
        0xB40F,             /* push {r0-r3} */
        0xED2D, 0x0B10,     /* vpush {d0-d7}: 80 bytes pushed, the stack still a multiple of eight */
        0x4670,             /* mov r0, lr */
        0x4661,             /* mov r1, r12 */
        0xF8DF, 0xC024,     /* ldr.w r12, [pc, #36]: turn_enter */
        0x47E0,             /* blx r12 */
        0x4684,             /* mov r12, r0 */
        0xECBD, 0x0B10,     /* vpop {d0-d7} */
        0xBC0F,             /* pop {r0-r3} */
        0x47E0,             /* blx r12 */
        0xB403,             /* push {r0, r1} */
        0xED2D, 0x0B02,     /* vpush {d0} */
        0xF8DF, 0xC010,     /* ldr.w r12, [pc, #16]: turn_leave */
        0x47E0,             /* blx r12 */
        0x4686,             /* mov lr, r0 */
        0xECBD, 0x0B02,     /* vpop {d0} */
        0xBC03,             /* pop {r0, r1} */
        0x4770,             /* bx lr */
    };
    const size_t size = (TURN_ENTRIES_AT + (TURN_GUEST + TURN_HOST) * TURN_ENTRY + MG_PAGE - 1) & ~(size_t)(MG_PAGE - 1);
    u32 words[2];
    u8 *p = (u8 *)mg_mem_alloc(size);
    int i;
    if (!p) return false;
    words[0] = (u32)(mg_addr)turn_enter;
    words[1] = (u32)(mg_addr)turn_leave;
    memcpy(p, guest, sizeof(guest));
    memcpy(p + sizeof(guest), words, sizeof(words));
    memcpy(p + 64, host, sizeof(host));
    memcpy(p + 64 + sizeof(host), words, sizeof(words));
    for (i = 0; i < TURN_GUEST + TURN_HOST; i++) {
        u8 *e = p + TURN_ENTRIES_AT + (size_t)i * TURN_ENTRY;
        u16 code[4];
        u32 body = (u32)(mg_addr)(p + (i < TURN_GUEST ? 0 : 64)) | 1;
        code[0] = (u16)(0xF240 | ((i >> 12) & 0xF) | (((i >> 11) & 1) << 10));     /* movw r12, #i */
        code[1] = (u16)((((i >> 8) & 7) << 12) | (12 << 8) | (i & 0xFF));
        code[2] = 0xF8DF;                                                            /* ldr.w pc, [pc, #0]: the body */
        code[3] = 0xF000;
        memcpy(e, code, sizeof(code));
        memcpy(e + sizeof(code), &body, sizeof(body));
    }
    if (!mg_mem_protect(p, size, MG_PROT_RX)) return false;
    mg_icache_flush(p, size);
    g_turn_code = p;
    return true;
}
#define TURN_THUMB 1
#else
#define TURN_THUMB 0
/* The body, as clang assembles it (the addresses of turn_enter and turn_leave, and on x86 of `after`, written in after). */
#if MG_ARCH_X86_64
static const u8 k_turn_body[] = {
    0x57, 0x56, 0x52, 0x51, 0x41, 0x50, 0x41, 0x51, 0x50,           /* push rdi, rsi, rdx, rcx, r8, r9, rax */
    0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,                       /* sub rsp, 128 */
    0xF3, 0x0F, 0x7F, 0x04, 0x24,                                   /* movdqu [rsp], xmm0 */
    0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x10,                             /* movdqu [rsp + 16], xmm1 ... */
    0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x20,
    0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x30,
    0xF3, 0x0F, 0x7F, 0x64, 0x24, 0x40,
    0xF3, 0x0F, 0x7F, 0x6C, 0x24, 0x50,
    0xF3, 0x0F, 0x7F, 0x74, 0x24, 0x60,
    0xF3, 0x0F, 0x7F, 0x7C, 0x24, 0x70,                             /* ... movdqu [rsp + 112], xmm7 */
    0x48, 0x8B, 0xBC, 0x24, 0xB8, 0x00, 0x00, 0x00,                 /* mov rdi, [rsp + 184]: the caller's return address */
    0x44, 0x89, 0xDE,                                               /* mov esi, r11d: the slot */
    0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                             /* movabs rax, turn_enter (at 0x4c) */
    0xFF, 0xD0,                                                     /* call rax */
    0x49, 0x89, 0xC3,                                               /* mov r11, rax: the function */
    0xF3, 0x0F, 0x6F, 0x04, 0x24,                                   /* movdqu xmm0, [rsp] ... */
    0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x10,
    0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x20,
    0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x30,
    0xF3, 0x0F, 0x6F, 0x64, 0x24, 0x40,
    0xF3, 0x0F, 0x6F, 0x6C, 0x24, 0x50,
    0xF3, 0x0F, 0x6F, 0x74, 0x24, 0x60,
    0xF3, 0x0F, 0x6F, 0x7C, 0x24, 0x70,                             /* ... movdqu xmm7, [rsp + 112] */
    0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00,                       /* add rsp, 128 */
    0x58, 0x41, 0x59, 0x41, 0x58, 0x59, 0x5A, 0x5E, 0x5F,           /* pop rax, r9, r8, rcx, rdx, rsi, rdi */
    0x4C, 0x8D, 0x15, 0x07, 0x00, 0x00, 0x00,                       /* lea r10, [rip + 7]: after */
    0x4C, 0x89, 0x14, 0x24,                                         /* mov [rsp], r10: the function returns there */
    0x41, 0xFF, 0xE3,                                               /* jmp r11 */
    /* after (0xa6): */
    0x50, 0x52,                                                     /* push rax, rdx */
    0x48, 0x83, 0xEC, 0x20,                                         /* sub rsp, 32 */
    0xF3, 0x0F, 0x7F, 0x04, 0x24,                                   /* movdqu [rsp], xmm0 */
    0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x10,                             /* movdqu [rsp + 16], xmm1 */
    0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                             /* movabs rax, turn_leave (at 0xb9) */
    0xFF, 0xD0,                                                     /* call rax */
    0x49, 0x89, 0xC3,                                               /* mov r11, rax: the caller's return address */
    0xF3, 0x0F, 0x6F, 0x04, 0x24,                                   /* movdqu xmm0, [rsp] */
    0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x10,                             /* movdqu xmm1, [rsp + 16] */
    0x48, 0x83, 0xC4, 0x20,                                         /* add rsp, 32 */
    0x5A, 0x58,                                                     /* pop rdx, rax */
    0x41, 0xFF, 0xE3,                                               /* jmp r11 */
};
enum { TURN_AT_ENTER = 0x4c, TURN_AT_LEAVE = 0xb9, TURN_AT_AFTER = 0, TURN_AFTER = 0 };
#elif MG_ARCH_X86
static const u8 k_turn_body[] = {
    0x51, 0x52,                                                     /* push ecx, edx */
    0x83, 0xEC, 0x0C,                                               /* sub esp, 12: the stack as it was, a multiple of 16 at the call */
    0x50,                                                           /* push eax: the slot */
    0xFF, 0x74, 0x24, 0x18,                                         /* push [esp + 24]: the caller's return address */
    0xB8, 0, 0, 0, 0,                                               /* mov eax, turn_enter (at 0x0b) */
    0xFF, 0xD0,                                                     /* call eax */
    0x83, 0xC4, 0x14,                                               /* add esp, 20 */
    0x5A, 0x59,                                                     /* pop edx, ecx */
    0xC7, 0x04, 0x24, 0, 0, 0, 0,                                   /* mov [esp], after (at 0x19): the function returns there */
    0xFF, 0xE0,                                                     /* jmp eax: the function */
    /* after (0x1f): */
    0x50, 0x52,                                                     /* push eax, edx */
    0x83, 0xEC, 0x08,                                               /* sub esp, 8 */
    0xB9, 0, 0, 0, 0,                                               /* mov ecx, turn_leave (at 0x25) */
    0xFF, 0xD1,                                                     /* call ecx */
    0x83, 0xC4, 0x08,                                               /* add esp, 8 */
    0x89, 0xC1,                                                     /* mov ecx, eax: the caller's return address */
    0x5A, 0x58,                                                     /* pop edx, eax */
    0xFF, 0xE1,                                                     /* jmp ecx */
};
enum { TURN_AT_ENTER = 0x0b, TURN_AT_LEAVE = 0x25, TURN_AT_AFTER = 0x19, TURN_AFTER = 0x1f };
#else
static const u32 k_turn_body[] = {
    0xA9BF7BFD, 0xA9BF07E0, 0xA9BF0FE2, 0xA9BF17E4, 0xA9BF1FE6,     /* stp x29, x30; x0, x1; x2, x3; x4, x5; x6, x7, [sp, #-16]! */
    0xA9BF43E8,                                                     /* stp x8, x16, [sp, #-16]! */
    0xADBF07E0, 0xADBF0FE2, 0xADBF17E4, 0xADBF1FE6,                 /* stp q0, q1; q2, q3; q4, q5; q6, q7, [sp, #-32]! */
    0xAA1E03E0,                                                     /* mov x0, x30: the caller's return address */
    0x2A1003E1,                                                     /* mov w1, w16: the slot */
    0x580002D1,                                                     /* ldr x17, turn_enter (at 0x88) */
    0xD63F0220,                                                     /* blr x17 */
    0xAA0003F1,                                                     /* mov x17, x0: the function */
    0xACC11FE6, 0xACC117E4, 0xACC10FE2, 0xACC107E0,                 /* ldp q6, q7; q4, q5; q2, q3; q0, q1, [sp], #32 */
    0xA8C143E8, 0xA8C11FE6, 0xA8C117E4, 0xA8C10FE2, 0xA8C107E0,     /* ldp x8, x16; x6, x7; x4, x5; x2, x3; x0, x1, [sp], #16 */
    0xA8C17BFD,                                                     /* ldp x29, x30, [sp], #16 */
    0xD63F0220,                                                     /* blr x17: the function, with the caller's stack */
    0xA9BF07E0,                                                     /* stp x0, x1, [sp, #-16]! */
    0xADBF07E0,                                                     /* stp q0, q1, [sp, #-32]! */
    0x58000111,                                                     /* ldr x17, turn_leave (at 0x90) */
    0xD63F0220,                                                     /* blr x17 */
    0xAA0003FE,                                                     /* mov x30, x0: the caller's return address */
    0xACC107E0,                                                     /* ldp q0, q1, [sp], #32 */
    0xA8C107E0,                                                     /* ldp x0, x1, [sp], #16 */
    0xD65F03C0,                                                     /* ret */
    0, 0, 0, 0,                                                     /* (0x88) turn_enter, (0x90) turn_leave */
};
enum { TURN_AT_ENTER = 0x88, TURN_AT_LEAVE = 0x90, TURN_AT_AFTER = 0, TURN_AFTER = 0 };
#endif
_Static_assert(sizeof(k_turn_body) <= TURN_ENTRIES_AT, "the thunks' body fits before their entries");
_Static_assert(CENSUS_SLOTS == TURN_GUEST + TURN_HOST, "a census count for each thunk");

static bool turn_code(void)
{
    const size_t size = (TURN_ENTRIES_AT + (TURN_GUEST + TURN_HOST) * TURN_ENTRY + MG_PAGE - 1) & ~(size_t)(MG_PAGE - 1);
    u8 *p = (u8 *)mg_mem_alloc(size);
    mg_addr enter = (mg_addr)turn_enter, leave = (mg_addr)turn_leave;
    int i;
    if (!p) return false;
    memcpy(p, k_turn_body, sizeof(k_turn_body));
    memcpy(p + TURN_AT_ENTER, &enter, sizeof(enter));
    memcpy(p + TURN_AT_LEAVE, &leave, sizeof(leave));
    if (TURN_AT_AFTER) {
        mg_addr after = (mg_addr)(p + TURN_AFTER);
        memcpy(p + TURN_AT_AFTER, &after, sizeof(after));
    }
    for (i = 0; i < TURN_GUEST + TURN_HOST; i++) {
        u8 *e = p + TURN_ENTRIES_AT + (size_t)i * TURN_ENTRY;
        memset(e, 0, TURN_ENTRY);
#if MG_ARCH_X86_64
        {
            u64 body = (u64)(mg_addr)p;
            e[0] = 0x41, e[1] = 0xBB;                               /* mov r11d, i */
            memcpy(e + 2, &i, 4);
            e[6] = 0x49, e[7] = 0xBA;                               /* movabs r10, body */
            memcpy(e + 8, &body, 8);
            e[16] = 0x41, e[17] = 0xFF, e[18] = 0xE2;               /* jmp r10 */
            memset(e + 19, 0xCC, TURN_ENTRY - 19);
        }
#elif MG_ARCH_X86
        {
            i32 rel = (i32)((mg_addr)p - (mg_addr)(e + 10));
            e[0] = 0xB8;                                            /* mov eax, i */
            memcpy(e + 1, &i, 4);
            e[5] = 0xE9;                                            /* jmp body */
            memcpy(e + 6, &rel, 4);
            memset(e + 10, 0xCC, TURN_ENTRY - 10);
        }
#else
        {
            u32 code[4];
            u64 body = (u64)(mg_addr)p;
            code[0] = 0xD2800010u | ((u32)i << 5);                  /* movz x16, #i */
            code[1] = 0x58000071u;                                  /* ldr x17, [pc + 12]: the body's address, below */
            code[2] = 0xD61F0220u;                                  /* br x17 */
            code[3] = 0xD503201Fu;                                  /* nop */
            memcpy(e, code, sizeof(code));
            memcpy(e + 16, &body, 8);
        }
#endif
    }
    if (!mg_mem_protect(p, size, MG_PROT_RX)) return false;
    mg_icache_flush(p, size);
    g_turn_code = p;
    return true;
}
#endif

/* The thunk that calls `target` (the function `name`) in its display's turn: for a guest's calls, or the layer's own (`host`). */
static void *turn_thunk(const char *name, void *target, bool host)
{
    static int off = -1;
    int base = host ? TURN_GUEST : 0, n = host ? TURN_HOST : TURN_GUEST, i;
    void *out = target;
    /*
     * Mesa's contexts are its own each, not one device's state shared as ANGLE's are: its threads need no turns, and each
     * turn cost Mesa a flush it waited for (stw_make_current), a third of Asphalt 9's GL thread. The flag gl-turns keeps
     * them there too.
     */
    if (off < 0) {
        off = mg_flag("no-gl-turns") || (mg_egl_is_mesa() && !mg_flag("gl-turns")) ? 1 : 0;
        if (off && mg_egl_is_mesa()) mg_info("egl: Mesa's contexts take no turns (the flag gl-turns would have them)");
    }
    if (!target || off) return target;
    mg_lock_acquire(&g_turn_slots_lock);
    if (!g_turn_tried) {
        g_turn_tried = true;
        if (!turn_code()) mg_err("egl: no memory for the thunks that have EGL and OpenGL ES calls take turns: they do not");
    }
    if (g_turn_code) {
        for (i = 0; i < g_turn_used[host] && g_turn_target[base + i] != target; i++) {}
        if (i == g_turn_used[host] && i < n) {
            g_turn_target[base + i] = target;
            g_turn_used[host]++;
            /* (gl-census: the slot's name, and which is the app's swap.) */
            if (census_wanted() && name) {
                g_census_name[base + i] = mg_strdup(name);
                if (!host && !strcmp(name, "eglSwapBuffers")) g_census_swap = (u32)(base + i);
            }
        }
        if (i < n) out = (void *)((mg_addr)(g_turn_code + TURN_ENTRIES_AT + (size_t)(base + i) * TURN_ENTRY) | TURN_THUMB);
        else mg_note_once("egl: more functions of EGL and OpenGL ES than the thunks that have them take turns; the next ones do not");
    }
    mg_lock_release(&g_turn_slots_lock);
    return out;
}
#else
static void *turn_thunk(const char *name, void *target, bool host)
{
    (void)name;
    (void)host;
    return target;
}
#endif

/*
 * Where a function of the layer's that a guest called returns to: in the guest's code, though it was called through a thunk
 * that has the call take its turn (CALLER() is then the thunk's own; turn_enter kept the guest's).
 */
static const void *guest_return(const void *pc)
{
#if MG_GUEST_CODE
    const turn_thread *t = &t_turn;
    const u8 *at = (const u8 *)((mg_addr)pc & ~(mg_addr)1);
    const size_t size = (TURN_ENTRIES_AT + (TURN_GUEST + TURN_HOST) * TURN_ENTRY + MG_PAGE - 1) & ~(size_t)(MG_PAGE - 1);
    /* (The turn's thunk was called through a host entry where there are such: its caller then the entry's.) */
    if (g_turn_code && at >= g_turn_code && at < g_turn_code + size && t->depth > 0 && t->depth <= TURN_DEPTH)
        return mg_host_caller((const void *)t->lr[t->depth - 1]);
#endif
    return pc;
}

/*
 * What the WebView's Chromium is told of OpenGL ES's extensions on a display of OpenGL ES 2 at most (Direct3D below feature
 * level 10_1; 9_3 on a Lumia's Adreno 3xx): no instanced arrays. Its ANGLE draws over this EGL (its OpenGL ES back end) and
 * takes GL_EXT_instanced_arrays, which ANGLE over Direct3D 11 names there, for instanced draws -- but loads the functions that
 * draw so only with OpenGL ES 3 or GL_EXT_draw_instanced (DispatchTableGL), neither of which such a display has: Skia's
 * first instanced draw went through a null pointer, and the app ended (a desktop build of the tests at 9_3, the WebView test
 * app's first page). And at 9_3 what Skia draws with instances is what does not fit: its tessellating path renderers, whose
 * vertex shaders take some 466 instruction slots where vs_4_0_level_9_3 has 256, and which D3DCompile takes seconds on a
 * Lumia 650's processor to refuse (venetium-w10m, the owner's Chromium for these phones, turns them off there). Without
 * instanced arrays Skia has neither (TessellationPathRenderer::IsSupported, AtlasPathRenderer, FillRRectOp: drawInstancedSupport)
 * and draws paths and round rectangles as it does on any OpenGL ES 2 phone. Anyone else's code is told what ANGLE says.
 */
static bool webview_code(const void *pc)
{
    mg_lib *lib = pc ? mg_ld_lib_of(pc) : NULL;
    const char *name = lib ? mg_ld_lib_name(lib) : NULL;
    return name && strstr(name, "libwebviewchromium") != NULL;
}

static const u8 *webview_extensions(const u8 *all)
{
    static const char *const k_left_out[] = { "GL_ANGLE_instanced_arrays", "GL_EXT_instanced_arrays", "GL_EXT_draw_instanced", "GL_NV_draw_instanced" };
    static char *kept[8];
    static mg_lock lock = MG_LOCK_INIT;
    static volatile i32 said;
    const char *s = (const char *)all, *end;
    char *out = (char *)malloc(strlen(s) + 1), *o = out, *found = NULL;
    size_t i, n;
    bool left = false;
    if (!out) return all;
    while (*s) {
        while (*s == ' ') s++;
        for (end = s; *end && *end != ' '; end++) {}
        n = (size_t)(end - s);
        for (i = 0; i < MG_COUNT(k_left_out) && n; i++)
            if (strlen(k_left_out[i]) == n && !memcmp(s, k_left_out[i], n)) break;
        if (n && i == MG_COUNT(k_left_out)) {
            if (o != out) *o++ = ' ';
            memcpy(o, s, n);
            o += n;
        } else if (n) {
            left = true;
        }
        s = end;
    }
    *o = 0;
    if (!left) {
        free(out);
        return all;
    }
    /* Kept for good, the same text given each time (a few, one for each set of extensions a context has had). */
    mg_lock_acquire(&lock);
    for (i = 0; i < MG_COUNT(kept) && kept[i] && !found; i++)
        if (!strcmp(kept[i], out)) found = kept[i];
    if (!found && i < MG_COUNT(kept)) found = kept[i] = out;
    mg_lock_release(&lock);
    if (found != out) free(out);
    if (!found) return all;
    if (!mg_atomic_xchg(&said, 1))
        mg_info("egl: the WebView's Chromium is not told of instanced arrays at Direct3D feature level %d_%d (OpenGL ES 2 at most): its ANGLE would "
                "draw them through no function, and at 9_3 Skia's tessellating path renderers, which draw with them, do not fit",
                g_d3d_level >> 12, (g_d3d_level >> 8) & 15);
    return (const u8 *)found;
}

/*
 * Whether the code a guest's call came from (`pc`, its return address) is told of the graphics processor as Android names
 * it (mg_gpuname.c): everyone's but Chromium's -- the WebView's and Chrome's GPU code and their ANGLE choose their ways and
 * their driver's workarounds by the host's strings -- and code of no guest library's.
 */
static bool gpu_named_for(const void *pc)
{
    mg_lib *lib = pc ? mg_ld_lib_of(pc) : NULL;
    return mg_gpu_told_to_library(lib ? mg_ld_lib_name(lib) : NULL);
}

static const u8 *w_get_string(u32 name)
{
    const u8 *s;
    if (!h_get_string) h_get_string = (const u8 *(*)(u32))angle("glGetString");
    if (!h_get_string) return NULL;
    s = h_get_string(name);
    /* (GL_RENDERER and GL_VENDOR as Android names the graphics processor, "Adreno (TM) 530" by "Qualcomm": mg_gpuname.c.) */
    if ((name == GL_RENDERER || name == GL_VENDOR) && s && gpu_named_for(guest_return(CALLER()))) return mg_gpu_told(name, s, h_get_string);
    /* (ASTC, decoded where this OpenGL has none: mg_gltex.c.) */
    if (name == GL_EXTENSIONS && s) s = mg_gltex_extensions(s);
    if (name == GL_EXTENSIONS && s && g_d3d_level && display_es_version() < 30 && webview_code(guest_return(CALLER()))) return webview_extensions(s);
    return s;
}

static void kept_sweep(void);

/*
 * The calling thread's context let go of for a lost device ("a lost device", above): Mesa's eglMakeCurrent of nothing, and
 * the layer's own record of what the thread has current. Its calls go nowhere from then on. In the thread's turn.
 */
static bool lost_take_current(EGLDisplay d)
{
    static volatile i32 said;
    fn_make_current real = A(fn_make_current, "eglMakeCurrent");
    turn_thread *t = &t_turn;
    surface *was_draw = t_draw, *was_read = t_read;
    EGLContext ctx = t->ctx;
    i32 n;
    if (!ctx || !real) return false;
    if (!d) d = t->dpy;
    if (!real(d, NULL, NULL, NULL)) {
        if (mg_atomic_add(&said, 1) <= 3) mg_warn("egl: a thread's context could not be let go of with Mesa's device lost: it goes on submitting");
        return false;
    }
    t_draw = t_read = NULL;
    surface_let_go(was_draw);
    surface_let_go(was_read);
    turn_bound(d, NULL, NULL, NULL);
    t_lost_error = true;
    n = mg_atomic_add(&said, 1);
    if (n <= 5) mg_info("egl: thread %u's context %p let go of, Mesa's device lost: its calls go nowhere from now on", (unsigned)mg_thread_self_id(), ctx);
    return true;
}

bool mg_egl_lost_take_current(void)
{
    if (!g_lost || !t_turn.ctx) return false;
    turn_begin();
    lost_take_current(NULL);
    turn_end();
    return !t_turn.ctx;
}

/*
 * The window's own surface `mine` (what the calling thread has current as draw or as read, t_draw or t_read) where `real`
 * is the surface of EGL's it stands for now; NULL for anything else. The layer's own code makes that one current in the
 * middle of the app's swap: a SurfaceView's window on Mesa goes to the shell from three pbuffers in turn, and the swap makes
 * the next one current with the app's context (mg_java_gl.c, ring_frame) through this eglMakeCurrent. That is still the
 * app's window surface current on the thread, and so it stays here. Taken for a surface of no window's, it let the app's
 * window surface go from the thread's books, and the app's next swap of it was refused as not current there
 * (window_swap): World of Tanks Blitz, which makes its surface current once on its render thread and swaps on and on, had
 * its third swap and every one after refused on Mesa, EGL_BAD_SURFACE, and showed nothing more while it went on loading
 * behind the frozen screen (0.1.0.836 to 841). The app itself never names that surface: it has only its window surface's
 * handle, and eglGetCurrentSurface gives it that (g_eglGetCurrentSurface).
 */
static surface *stood_for(surface *mine, EGLSurface real)
{
    return mine && real && window_surface(mine->handle) == mine && window_real(mine, NULL, NULL) == real ? mine : NULL;
}

#if !MG_MOBILE_GRAPHICS
static void note_mesa_d3d12_renderer(void)
{
    static volatile i32 said;
    fn_gl_get_string get;
    const u8 *renderer, *version;
    if (!g_mesa_loaded || !g_mesa_d3d12 || mg_atomic_cas(&said, 0, 0)) return;
    get = A(fn_gl_get_string, "glGetString");
    renderer = get ? get(GL_RENDERER) : NULL;
    if (!renderer || mg_atomic_xchg(&said, 1)) return;
    version = get(GL_VERSION);
    mg_info("egl: Mesa D3D12 actual GL_RENDERER: %s; GL_VERSION: %s", (const char *)renderer,
            version ? (const char *)version : "(unavailable)");
}

#endif
static EGLBoolean g_eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    static volatile i32 said;
    fn_make_current real = A(fn_make_current, "eglMakeCurrent");
    surface *wd = window_surface(draw), *wr = window_surface(read);
    EGLSurface real_draw, real_read;
    EGLBoolean ok;
    if (!wd && ctx) wd = stood_for(t_draw, draw);
    if (!wr && ctx) wr = stood_for(t_read, read);
    real_draw = wd ? window_real(wd, NULL, NULL) : draw;
    real_read = wr ? window_real(wr, NULL, NULL) : read;
    if (!real) return 0;
    if (g_lost && ctx) {
        /* Every context is lost with Mesa's device: as Android's EGL after a reset, EGL_CONTEXT_LOST ("a lost device"). */
        mg_egl_lost_take_current();
        g_error = EGL_CONTEXT_LOST;
        mg_egl_lost_refused("eglMakeCurrent of a context: EGL_CONTEXT_LOST");
        return 0;
    }
    turn_begin();
    turn_before(d, ctx);
    ok = real(d, real_draw, real_read, ctx);
    mg_trace("eglMakeCurrent(draw %p, read %p, ctx %p) -> %d", real_draw, real_read, ctx, (int)ok);
    if (ok) {
        surface *was_draw = t_draw, *was_read = t_read;
        t_draw = ctx ? wd : NULL;
        t_read = ctx ? wr : NULL;
        surface_hold(t_draw);
        surface_hold(t_read);
        surface_let_go(was_draw);
        surface_let_go(was_read);
        turn_bound(d, real_draw, real_read, ctx);
#if !MG_MOBILE_GRAPHICS
        mesa_d3d12_prepare_reset(ctx);
        if (ctx) note_mesa_d3d12_renderer();
#endif
        /* (The texture policy's tables are the share group's of the context current: mg_gltex.c's spaces.) */
        mg_gltex_made_current(ctx, live_textures(ctx));
        if (ctx && gl_errors_wanted()) gl_debug_context(ctx);
        /* (Textures whose EGL images are gone, of this context's textures, deleted now: below.) */
        if (ctx) kept_sweep();
    } else {
        refused(wd || wr ? "eglMakeCurrent of a window surface on a view's window" : "eglMakeCurrent", &said);
    }
    turn_end();
    return ok;
}

static EGLSurface g_eglGetCurrentSurface(EGLint which)
{
    fn_current_surface real = A(fn_current_surface, "eglGetCurrentSurface");
    EGLSurface h = real ? real(which) : NULL;
    surface *w = which == EGL_READ ? t_read : which == EGL_DRAW ? t_draw : NULL;
    if (h && w && window_surface(w->handle) == w && window_real(w, NULL, NULL) == h) return w->handle;
    return h;
}

static EGLBoolean g_eglSurfaceAttrib(EGLDisplay d, EGLSurface handle, EGLint attrib, EGLint value)
{
    fn_surface_attrib real = A(fn_surface_attrib, "eglSurfaceAttrib");
    return real ? real(d, real_of(handle), attrib, value) : 0;
}

/*
 * How ANGLE writes the programs' default uniforms (angle/0013): a ring of constants or a buffer for each program, the
 * device's two capabilities the ring needs, its feature level and vendor -- which ANGLE puts in the environment variable
 * MEGLER_ANGLE_UNIFORMS_WAY at its first draw, said in the log once a process, at a swap. Looked for at the first 600
 * swaps (an ANGLE without the patch never says it).
 */
static void angle_uniforms_way_said(void)
{
    static volatile i32 swaps;
    char way[300];
    if (g_mesa_loaded || swaps > 600 || mg_atomic_add(&swaps, 1) > 600) return;
    if (!mg_host_getenv("MEGLER_ANGLE_UNIFORMS_WAY", way, sizeof(way))) return;
    if (mg_atomic_xchg(&swaps, 10000) > 600) return;
    mg_info("egl: ANGLE's uniforms: %s", way);
}

/*
 * Swaps of window surfaces over 10 s, said for each window while they come: a video player drawing its frames with GL into
 * a TextureView's or SurfaceView's window shows its frame rate on the screen here (TikTok Lite's own player). At most 6
 * windows a time.
 */
static mg_lock g_swaps_lock = MG_LOCK_INIT;
static struct { const void *window; int w, h; i32 n; } g_swaps[6];
static u64 g_swaps_since_ns;

static void swaps_count(const surface *w)
{
    u64 now = mg_time_monotonic_ns();
    int i, free_at = -1;
    mg_lock_acquire(&g_swaps_lock);
    for (i = 0; i < 6; i++) {
        if (g_swaps[i].window == w->window) break;
        if (!g_swaps[i].window && free_at < 0) free_at = i;
    }
    if (i == 6 && free_at >= 0) i = free_at, g_swaps[i].window = w->window, g_swaps[i].n = 0;
    if (i < 6) g_swaps[i].n++, g_swaps[i].w = w->width, g_swaps[i].h = w->height;
    if (!g_swaps_since_ns) g_swaps_since_ns = now;
    if (now - g_swaps_since_ns >= 10000000000ull) {
        char line[400];
        size_t k = 0;
        double secs = (double)(now - g_swaps_since_ns) / 1e9;
        for (i = 0; i < 6; i++) {
            if (!g_swaps[i].window) continue;
            if (g_swaps[i].n && k < sizeof(line) - 60)
                k += (size_t)snprintf(line + k, sizeof(line) - k, "%s%dx%d %.1f a second", k ? ", " : "", g_swaps[i].w, g_swaps[i].h, g_swaps[i].n / secs);
            if (!g_swaps[i].n) g_swaps[i].window = NULL;
            g_swaps[i].n = 0;
        }
        line[k] = 0;
        g_swaps_since_ns = now;
        mg_lock_release(&g_swaps_lock);
        if (k) mg_info("egl: window swaps 10 s: %s", line);
        return;
    }
    mg_lock_release(&g_swaps_lock);
}

#if MG_MOBILE_GRAPHICS
/*
 * A swap of a window's own surface: the window shows the frame (false: its surface has gone -- EGL_BAD_NATIVE_WINDOW, what
 * Android's GLSurfaceView expects then). A swap that found the window resized leaves the app's handle standing for a new
 * surface of EGL's, which is made current here where the old one was.
 */
static EGLBoolean window_swap(EGLDisplay d, surface *w)
{
    EGLSurface before, after;
    bool shown;
    angle_uniforms_way_said();
    swaps_count(w);
#else
/* The app's window handle is unchanged when its backing pbuffer is replaced or the ring advances. */
static EGLBoolean window_bind_draw(EGLDisplay d, surface *w, EGLSurface draw, fn_current_surface current)
{
    static volatile i32 said;
    fn_make_current make = A(fn_make_current, "eglMakeCurrent");
    fn_current_ctx context = A(fn_current_ctx, "eglGetCurrentContext");
    EGLSurface read = t_read == w ? draw : current ? current(EGL_READ) : draw;
    EGLContext ctx = context ? context() : NULL;
    if (!make || !ctx) {
        g_error = EGL_BAD_MATCH;
        return 0;
    }
    if (!make(d, draw, read, ctx)) {
        g_error = EGL_BAD_SURFACE;
        refused("make the new window backing surface current", &said);
        return 0;
    }
    turn_bound(d, draw, read, ctx);
    return 1;
}

static EGLBoolean window_swap(EGLDisplay d, surface *w)
{
    fn_current_surface current = A(fn_current_surface, "eglGetCurrentSurface");
    EGLSurface before, after;
    EGLint error = 0;
    angle_uniforms_way_said();
    swaps_count(w);
#endif
    if (mg_egl_angle_lost()) {
        g_error = EGL_CONTEXT_LOST;
        return 0;
    }
    if (t_draw != w) {
        /* As EGL has it: the surface swapped must be the calling thread's current one. */
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 10) mg_warn("egl: eglSwapBuffers of a window surface on a view's window that is not current on this thread: EGL_BAD_SURFACE");
        g_error = EGL_BAD_SURFACE;
        return 0;
    }
    before = window_real(w, NULL, NULL);
#if MG_MOBILE_GRAPHICS
    shown = w->ring ? mesa_ring_swap(w->ring) : w->window->ops->egl_swap(w->native);
    after = window_real(w, &w->width, &w->height);
    if (after != before) {
        fn_make_current make = A(fn_make_current, "eglMakeCurrent");
        fn_current_surface current = A(fn_current_surface, "eglGetCurrentSurface");
        fn_current_ctx context = A(fn_current_ctx, "eglGetCurrentContext");
        EGLSurface read = t_read == w ? after : current ? current(EGL_READ) : after;
        EGLContext ctx = context ? context() : NULL;
        if (!make || !ctx || !make(d, after, read, ctx)) mg_warn("egl: the window's surface of its new size could not be made current");
        else turn_bound(d, after, read, ctx);
    }
    if (!shown) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 10)
            mg_info("egl: eglSwapBuffers of a window surface whose view's surface has gone: EGL_BAD_NATIVE_WINDOW, as on Android (the app is to make a new one)");
        g_error = EGL_BAD_NATIVE_WINDOW;
#else
    if (current && current(EGL_DRAW) != before) {
        /* A previous bind failed. Recover the binding, but drop the frame drawn into the old pbuffer. */
        if (window_bind_draw(d, w, before, current)) g_error = EGL_BAD_SURFACE;
        return 0;
    }
    if (w->ring) {
        if (!mesa_ring_swap(w->ring)) error = g_error == EGL_SUCCESS ? EGL_BAD_NATIVE_WINDOW : g_error;
    } else {
        error = w->window->ops->egl_swap(w->native);
    }
    if (g_lost) {
        mg_egl_lost_take_current();
        g_error = EGL_CONTEXT_LOST;
        return 0;
    }
    after = window_real(w, &w->width, &w->height);
    if (after != before && !window_bind_draw(d, w, after, current)) return 0;
    if (error) {
        g_error = error;
#endif
        return 0;
    }
    return 1;
}

/*
 * Mesa's frames (mesa_load). Mesa has no surface over the shell's Direct3D texture (ANGLE's EGL_D3D_TEXTURE_ANGLE), so
 * an app's window surface is an off-screen buffer of Mesa's, and each swap reads it back and hands it to the shell as
 * pixels (megler_window_host.present_pixels): B, G, R, A, the top row first, where OpenGL's rows are the bottom first.
 */
typedef void (*fn_read_pixels)(i32 x, i32 y, i32 width, i32 height, u32 format, u32 type, void *pixels);
typedef void (*fn_pixel_store)(u32 pname, i32 param);
#define GL_RGBA_ 0x1908
#define GL_BGRA_EXT_ 0x80E1
#define GL_IMPLEMENTATION_COLOR_READ_TYPE_ 0x8B9A
#define GL_IMPLEMENTATION_COLOR_READ_FORMAT_ 0x8B9B
#define GL_READ_BUFFER_ 0x0C02
#define GL_BACK_ 0x0405
#define GL_FRAMEBUFFER_COMPLETE_ 0x8CD5
#define GL_PACK_INVERT_MESA_ 0x8758
#define GL_PACK_REVERSE_ROW_ORDER_ANGLE_ 0x93A4
#define GL_UNSIGNED_BYTE_ 0x1401
#define GL_PACK_ALIGNMENT_ 0x0D05
#define GL_PACK_ROW_LENGTH_ 0x0D02
#define GL_PACK_SKIP_ROWS_ 0x0D03
#define GL_PACK_SKIP_PIXELS_ 0x0D04
#define GL_FRAMEBUFFER_BINDING_ 0x8CA6
#define GL_FRAMEBUFFER_ 0x8D40
#define GL_PIXEL_PACK_BUFFER_ 0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING_ 0x88ED
#define GL_READ_FRAMEBUFFER_BINDING_ 0x8CAA
#define GL_READ_FRAMEBUFFER_ 0x8CA8
typedef void (*fn_bind_buffer)(u32 target, u32 buffer);
typedef void (*fn_bind_framebuffer)(u32 target, u32 framebuffer);
bool mg_egl_readback_bgra(bool es2, const char *extensions, void (*get)(u32, i32 *))
{
    i32 format = 0, type = 0;
    if (!get || !has_ext(extensions, "GL_EXT_read_format_bgra") ||
        (!es2 && !has_ext(extensions, "GL_OES_read_format"))) return false;
    get(GL_IMPLEMENTATION_COLOR_READ_FORMAT_, &format);
    get(GL_IMPLEMENTATION_COLOR_READ_TYPE_, &type);
    return format == GL_BGRA_EXT_ && type == GL_UNSIGNED_BYTE_;
}

mg_egl_pack_caps mg_egl_pack_capabilities(bool es3, const char *extensions)
{
    mg_egl_pack_caps caps;
    caps.subimage = es3 || has_ext(extensions, "GL_NV_pack_subimage");
    caps.buffers = es3 || has_ext(extensions, "GL_NV_pixel_buffer_object");
    caps.invert_mesa = has_ext(extensions, "GL_MESA_pack_invert");
    caps.reverse_angle = has_ext(extensions, "GL_ANGLE_pack_reverse_row_order");
    return caps;
}

bool mg_egl_readback_pack_begin(mg_egl_readback_pack *saved, mg_egl_pack_caps caps,
                                void (*get)(u32, i32 *), void (*store)(u32, i32), void (*bind)(u32, u32))
{
    const bool subimage = caps.subimage, buffers = caps.buffers;
    if (!get || !store || (buffers && !bind)) return false;

    memset(saved, 0, sizeof(*saved));
    saved->alignment = 4;
    if (buffers) {
        get(GL_PIXEL_PACK_BUFFER_BINDING_, &saved->buffer);
        if (saved->buffer) bind(GL_PIXEL_PACK_BUFFER_, 0);
    }
    if (subimage) {
        get(GL_PACK_ROW_LENGTH_, &saved->row_length);
        get(GL_PACK_SKIP_ROWS_, &saved->skip_rows);
        get(GL_PACK_SKIP_PIXELS_, &saved->skip_pixels);
        if (saved->row_length) store(GL_PACK_ROW_LENGTH_, 0);
        if (saved->skip_rows) store(GL_PACK_SKIP_ROWS_, 0);
        if (saved->skip_pixels) store(GL_PACK_SKIP_PIXELS_, 0);
    }
    if (caps.invert_mesa) {
        get(GL_PACK_INVERT_MESA_, &saved->invert_mesa);
        if (saved->invert_mesa) store(GL_PACK_INVERT_MESA_, 0);
    }
    if (caps.reverse_angle) {
        get(GL_PACK_REVERSE_ROW_ORDER_ANGLE_, &saved->reverse_angle);
        if (saved->reverse_angle) store(GL_PACK_REVERSE_ROW_ORDER_ANGLE_, 0);
    }
    get(GL_PACK_ALIGNMENT_, &saved->alignment);
    if (saved->alignment != 4) store(GL_PACK_ALIGNMENT_, 4);
    return true;
}

void mg_egl_readback_pack_finish(const mg_egl_readback_pack *saved, void (*store)(u32, i32), void (*bind)(u32, u32))
{
    if (saved->alignment != 4) store(GL_PACK_ALIGNMENT_, saved->alignment);
    if (saved->reverse_angle) store(GL_PACK_REVERSE_ROW_ORDER_ANGLE_, saved->reverse_angle);
    if (saved->invert_mesa) store(GL_PACK_INVERT_MESA_, saved->invert_mesa);
    if (saved->row_length) store(GL_PACK_ROW_LENGTH_, saved->row_length);
    if (saved->skip_rows) store(GL_PACK_SKIP_ROWS_, saved->skip_rows);
    if (saved->skip_pixels) store(GL_PACK_SKIP_PIXELS_, saved->skip_pixels);
    if (saved->buffer) bind(GL_PIXEL_PACK_BUFFER_, (u32)saved->buffer);
}

bool mg_egl_es2_pack_buffers(const char *extensions)
{
    return has_ext(extensions, "GL_NV_pixel_buffer_object") &&
           has_ext(extensions, "GL_EXT_map_buffer_range") &&
           has_ext(extensions, "GL_OES_mapbuffer");
}

#if MG_MOBILE_GRAPHICS
static mg_lock g_readback_lock = MG_LOCK_INIT;
static u8 *g_readback, *g_readback_rgba;
static size_t g_readback_size;
#ifdef MG_WP81
/* Use the guaranteed ES2 RGBA/UNSIGNED_BYTE pair on Phone ANGLE. */
static int g_read_bgra = 0;
#else
static int g_read_bgra = -1;
#endif   /* glReadPixels gives B, G, R, A here (GL_EXT_read_format_bgra): 1, 0, -1 not asked */

static void mesa_present(int width, int height)
{
    const megler_run_config *run = mg_run_config();
    fn_read_pixels read = A(fn_read_pixels, "glReadPixels");
    fn_pixel_store store = A(fn_pixel_store, "glPixelStorei");
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_bind_buffer bind_buffer = A(fn_bind_buffer, "glBindBuffer");
    fn_bind_framebuffer bind_fb = A(fn_bind_framebuffer, "glBindFramebuffer");
    size_t row = (size_t)width * 4, size = row * (size_t)height;
    int pack = 0, pbo = 0, fb = 0, y;
    if (!read || !store || !get || width <= 0 || height <= 0 || !run->window.present_pixels) {
#ifdef MG_WP81
        mg_note_once("egl: readback failed, %dx%d, read %d store %d get %d output %d", width, height,
                     !!read, !!store, !!get, !!run->window.present_pixels);
#endif
        return;
    }
    mg_lock_acquire(&g_readback_lock);
    if (size > g_readback_size) {
        free(g_readback);
        free(g_readback_rgba);
        g_readback = (u8 *)malloc(size);
        g_readback_rgba = (u8 *)malloc(size);
        g_readback_size = g_readback && g_readback_rgba ? size : 0;
    }
    if (g_readback_size) {
        /* The app's own state is put back as it was: its pack alignment, a pack buffer it has bound, the framebuffer it reads. */
        get(GL_PACK_ALIGNMENT_, &pack);
#if defined(MG_WP81)
        /* ES 2 has one framebuffer binding, and may expose pack buffers via NV. */
        typedef const u8 *(*fn_version)(u32);
        fn_version version = A(fn_version, "glGetString");
        const char *es = version ? (const char *)version(0x1F02) : NULL;
        bool es3 = es && strstr(es, "OpenGL ES 3");
        if (es3 || (version && has_ext((const char *)version(0x1F03), "GL_NV_pixel_buffer_object")))
            get(GL_PIXEL_PACK_BUFFER_BINDING_, &pbo);
        get(es3 ? GL_READ_FRAMEBUFFER_BINDING_ : 0x8CA6, &fb);
        u32 target = es3 ? GL_READ_FRAMEBUFFER_ : 0x8D40;
#else
        u32 target = GL_READ_FRAMEBUFFER_;
        get(GL_PIXEL_PACK_BUFFER_BINDING_, &pbo);
        get(GL_READ_FRAMEBUFFER_BINDING_, &fb);
#endif
        if (pbo && bind_buffer) bind_buffer(GL_PIXEL_PACK_BUFFER_, 0);
        if (fb && bind_fb) bind_fb(target, 0);
        store(GL_PACK_ALIGNMENT_, 4);
        if (g_read_bgra < 0) {
            typedef const u8 *(*fn_get_string_)(u32);
            fn_get_string_ string = A(fn_get_string_, "glGetString");
            const u8 *ext = string ? string(0x1F03) : NULL;
            g_read_bgra = ext && strstr((const char *)ext, "GL_EXT_read_format_bgra") ? 1 : 0;
        }
        read(0, 0, width, height, g_read_bgra ? 0x80E1 : GL_RGBA_, GL_UNSIGNED_BYTE_, g_readback_rgba);
        store(GL_PACK_ALIGNMENT_, pack ? pack : 4);
        if (pbo && bind_buffer) bind_buffer(GL_PIXEL_PACK_BUFFER_, (u32)pbo);
        if (fb && bind_fb) bind_fb(target, (u32)fb);
        for (y = 0; y < height; y++) {
            const u8 *from = g_readback_rgba + (size_t)(height - 1 - y) * row;
            u8 *to = g_readback + (size_t)y * row;
            int x;
            if (g_read_bgra) {
                /* Already B, G, R, A (GL_EXT_read_format_bgra): the rows turned over, and made opaque a word at a time. */
                u32 *w = (u32 *)to;
                memcpy(to, from, row);
                for (x = 0; x < width; x++) w[x] |= 0xff000000u;
                continue;
            }
            for (x = 0; x < width; x++, from += 4, to += 4) {
                to[0] = from[2];
                to[1] = from[1];
                to[2] = from[0];
                to[3] = 0xff;
            }
        }
        run->window.present_pixels(run->window.user, g_readback, width, height, (int)row);
    }
    mg_lock_release(&g_readback_lock);
#else
static mg_lock g_readback_lock = MG_LOCK_INIT;
static u8 *g_readback, *g_readback_rgba;
static size_t g_readback_size;

/* The caller holds g_readback_lock through reading, restoring the EGL bindings and delivering the pixels. */
static bool mesa_read_current(int width, int height)
{
    fn_read_pixels read = A(fn_read_pixels, "glReadPixels");
    fn_pixel_store store = A(fn_pixel_store, "glPixelStorei");
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_bind_buffer bind_buffer = A(fn_bind_buffer, "glBindBuffer");
    fn_bind_framebuffer bind_fb = A(fn_bind_framebuffer, "glBindFramebuffer");
    fn_gl_get_string string = A(fn_gl_get_string, "glGetString");
    fn_gl_uint read_buffer = A(fn_gl_uint, "glReadBuffer");
    typedef u32 (*fn_check_fb)(u32);
    fn_check_fb check_fb = A(fn_check_fb, "glCheckFramebufferStatus");
    const char *version, *ext;
    size_t row, size;
    mg_egl_readback_pack pack;
    i32 fb = 0, read_source = GL_BACK_;
    bool es2, es3, fbo, bgra = false;
    u32 fb_target;
    if (width <= 0 || width > INT_MAX / 4 || height <= 0) {
        g_error = EGL_BAD_SURFACE;
        return false;
    }
    row = (size_t)width * 4;
    if ((size_t)height > SIZE_MAX / row) {
        g_error = EGL_BAD_ALLOC;
        return false;
    }
    size = row * (size_t)height;
    version = string ? (const char *)string(GL_VERSION) : NULL;
    if (!version || !read || !store || !get) {
        g_error = EGL_BAD_CONTEXT;
        return false;
    }
    es2 = strncmp(version, "OpenGL ES ", 10) == 0 && version[10] >= '2' && version[10] <= '9';
    es3 = es2 && version[10] >= '3';
    ext = (const char *)string(GL_EXTENSIONS);
    fbo = es2 || has_ext(ext, "GL_OES_framebuffer_object");
    if (fbo && !es2) {
        bind_fb = A(fn_bind_framebuffer, "glBindFramebufferOES");
        check_fb = A(fn_check_fb, "glCheckFramebufferStatusOES");
    }
    fb_target = es3 ? GL_READ_FRAMEBUFFER_ : GL_FRAMEBUFFER_;
    if ((fbo && (!bind_fb || !check_fb)) || (es3 && !read_buffer)) {
        g_error = EGL_BAD_MATCH;
        return false;
    }
    if (size > g_readback_size) {
        u8 *pixels = (u8 *)malloc(size), *raw = (u8 *)malloc(size);
        if (!pixels || !raw) {
            free(pixels);
            free(raw);
            g_error = EGL_BAD_ALLOC;
            return false;
        }
        free(g_readback);
        free(g_readback_rgba);
        g_readback = pixels;
        g_readback_rgba = raw;
        g_readback_size = size;
    }
    {
        if (fbo) {
            get(es3 ? GL_READ_FRAMEBUFFER_BINDING_ : GL_FRAMEBUFFER_BINDING_, &fb);
            if (fb) bind_fb(fb_target, 0);
            if (check_fb(fb_target) != GL_FRAMEBUFFER_COMPLETE_) {
                if (fb) bind_fb(fb_target, (u32)fb);
                g_error = EGL_BAD_SURFACE;
                return false;
            }
        }
        if (!mg_egl_readback_pack_begin(&pack, mg_egl_pack_capabilities(es3, ext), get, store, bind_buffer)) {
            if (fb) bind_fb(fb_target, (u32)fb);
            g_error = EGL_BAD_MATCH;
            return false;
        }
        /* The app can leave the default framebuffer's read source as GL_NONE. */
        if (es3) {
            get(GL_READ_BUFFER_, &read_source);
            if (read_source != GL_BACK_) read_buffer(GL_BACK_);
        }
        bgra = mg_egl_readback_bgra(es2, ext, get);
        read(0, 0, width, height, bgra ? GL_BGRA_EXT_ : GL_RGBA_, GL_UNSIGNED_BYTE_, g_readback_rgba);
        mg_egl_readback_pack_finish(&pack, store, bind_buffer);
        if (es3 && read_source != GL_BACK_) read_buffer((u32)read_source);
        if (fb) bind_fb(fb_target, (u32)fb);
        mg_egl_poll_mesa_reset();
        if (g_lost) {
            g_error = EGL_CONTEXT_LOST;
            return false;
        }
        mg_host_frame_bgra(g_readback, g_readback_rgba, width, height, bgra);
    }
    return true;
}

/* A surface's default framebuffer reads from EGL_READ, even when swapping EGL_DRAW. */
i32 mg_egl_readback_surface_begin(void *display, void *draw, mg_egl_readback_surface *saved)
{
    static volatile i32 said;
    fn_current_surface current = A(fn_current_surface, "eglGetCurrentSurface");
    fn_current_ctx context;
    fn_make_current make;
    EGLSurface read;
    EGLContext ctx;
    memset(saved, 0, sizeof(*saved));
    mg_egl_poll_mesa_reset();
    if (g_lost) return EGL_CONTEXT_LOST;
    if (!current || !draw || current(EGL_DRAW) != draw) return EGL_BAD_SURFACE;
    read = current(EGL_READ);
    if (read == draw) return 0;
    context = A(fn_current_ctx, "eglGetCurrentContext");
    make = A(fn_make_current, "eglMakeCurrent");
    ctx = context ? context() : NULL;
    if (!make || !ctx) return EGL_BAD_MATCH;
    if (!make(display, draw, draw, ctx)) {
        g_error = EGL_BAD_SURFACE;
        refused("bind the window as the read surface", &said);
        return g_error;
    }
    saved->ctx = ctx;
    saved->read = read;
    return 0;
}

i32 mg_egl_readback_surface_end(void *display, void *draw, const mg_egl_readback_surface *saved)
{
    static volatile i32 said;
    fn_make_current make;
    if (g_lost) return EGL_CONTEXT_LOST;
    if (!saved->ctx) return 0;
    make = A(fn_make_current, "eglMakeCurrent");
    if (make && make(display, draw, saved->read, saved->ctx)) return 0;
    g_error = EGL_BAD_SURFACE;
    refused("restore the application's read surface", &said);
    turn_bound(display, draw, draw, saved->ctx);
    return g_error;
}

static bool mesa_present(EGLDisplay d, EGLSurface frame, int width, int height)
{
    const megler_run_config *run = mg_run_config();
    mg_egl_readback_surface saved;
    i32 error;
    bool ready;
    void *paused = NULL;
    if (!run->window.present_pixels) return true;
    error = mg_egl_readback_surface_begin(d, frame, &saved);
    if (error) {
        g_error = error;
        return false;
    }

    mg_lock_acquire(&g_readback_lock);
    ready = mesa_read_current(width, height);
    error = mg_egl_readback_surface_end(d, frame, &saved);
    if (error) {
        g_error = error;
        ready = false;
    }
    if (ready) {
        /* The shell consumes the pixels synchronously, but can wait for the screen. */
        paused = mg_egl_turn_pause();
        run->window.present_pixels(run->window.user, g_readback, width, height, width * 4);
    }
    mg_lock_release(&g_readback_lock);
    mg_egl_turn_resume(paused);
    return ready;
#endif
}

/*
 * A NativeActivity's window on Mesa without the read-back: three pbuffers whose Direct3D textures Mesa shares
 * (EGL_ANGLE_surface_d3d_texture_2d_share_handle), behind the app's one handle as a window's own surface is (window_real);
 * at each swap the frame just drawn is fenced (EGL_KHR_fence_sync), the one before is handed to the shell by its texture once
 * its fence has passed (megler_gfx_host.window_frame: it is drawn there into the swap chain, R8G8B8A8 into B8G8R8A8, turned
 * over), and the app goes on in the next pbuffer (window_swap makes it current). A frame later on the screen than a read-back,
 * and neither glReadPixels' wait nor its copies: the screen's picture never comes through memory. Where the shell or EGL cannot
 * -- no window_frame, no shared textures or fences, the flag mesa-window-readback -- one pbuffer is read back at each swap, as
 * before (mesa_present); where the shell refuses a frame, from then on.
 */
typedef u32 (*fn_query_pointer)(EGLDisplay, EGLSurface, EGLint, void **);
typedef void *(*fn_create_sync)(EGLDisplay, EGLenum, const EGLint *);
typedef EGLint (*fn_client_wait)(EGLDisplay, void *, EGLint, u64);
typedef EGLBoolean (*fn_destroy_sync)(EGLDisplay, void *);
#define EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE_ 0x3200
#if MG_MOBILE_GRAPHICS
#define EGL_SYNC_FENCE_KHR_ 0x30F9
#define EGL_SYNC_FLUSH_COMMANDS_BIT_KHR_ 1
#else
#define EGL_CONDITION_SATISFIED_KHR 0x30F6
#define EGL_SYNC_FENCE_KHR 0x30F9
#endif

static void mesa_ring_free(mesa_ring *r)
{
    fn_destroy_surface destroy = A(fn_destroy_surface, "eglDestroySurface");
    fn_destroy_sync destroy_sync = A(fn_destroy_sync, "eglDestroySyncKHR");
    int i;
    if (!r) return;
    for (i = 0; i < 3; i++) {
        if (r->fence[i] && destroy_sync) destroy_sync(r->d, r->fence[i]);
        if (r->pb[i] && destroy) destroy(r->d, r->pb[i]);
    }
    free(r);
}

static mesa_ring *mesa_ring_make(EGLDisplay d, EGLConfig config, int width, int height)
{
    const megler_run_config *run = mg_run_config();
    fn_query_string qs = A(fn_query_string, "eglQueryString");
    fn_query_pointer query = A(fn_query_pointer, "eglQuerySurfacePointerANGLE");
    const char *ext = qs ? qs(d, EGL_EXTENSIONS) : NULL;
    const char *why = NULL;
    EGLint size[] = { EGL_WIDTH, 0, EGL_HEIGHT, 0, EGL_NONE };
    mesa_ring *r;
    int i;
    if (width <= 0 || height <= 0) return NULL;
#if MG_MOBILE_GRAPHICS
    if (mg_flag("mesa-window-readback")) why = "the flag mesa-window-readback";
#else
    if (g_mesa_d3d12) why = "D3D12-to-D3D11 texture sharing is not implemented";
    else if (mg_flag("mesa-window-readback")) why = "the flag mesa-window-readback";
#endif
    else if (!run->gfx.window_frame) why = "the shell does not take them (no window_frame)";
    else if (!query || !ext || !has_ext(ext, "EGL_ANGLE_surface_d3d_texture_2d_share_handle")) why = "EGL shares no textures";
    else if (!has_ext(ext, "EGL_KHR_fence_sync") || !A(fn_create_sync, "eglCreateSyncKHR") || !A(fn_client_wait, "eglClientWaitSyncKHR"))
        why = "no EGL_KHR_fence_sync";
    if (why) {
        mg_info("egl: a %dx%d window surface on Mesa: its frames are read back and handed over as pixels (%s)", width, height, why);
        return NULL;
    }
    r = (mesa_ring *)calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->d = d;
    r->width = width;
    r->height = height;
    r->prev = -1;
    r->shell = true;
    size[1] = width;
    size[3] = height;
    for (i = 0; i < 3; i++) {
        void *handle = NULL;
        r->pb[i] = g_eglCreatePbufferSurface(d, config, size);
        if (!r->pb[i] || !query(d, r->pb[i], EGL_D3D_TEXTURE_2D_SHARE_HANDLE_ANGLE_, &handle) || !handle) {
            mg_warn("egl: a %dx%d window surface on Mesa: pbuffer %d of 3 %s: its frames are read back", width, height, i + 1,
                    r->pb[i] ? "has no shared texture" : "could not be made");
            mesa_ring_free(r);
            return NULL;
        }
        r->share[i] = handle;
    }
    return r;
}

#if MG_MOBILE_GRAPHICS
/* A swap of a ring's surface, with the app's context current on its pbuffer: true always (EGL's swap succeeds). */
#else
/* Swap with the app's context current on the ring's current pbuffer. */
#endif
static bool mesa_ring_swap(mesa_ring *r)
{
    const megler_run_config *run = mg_run_config();
    fn_gl_void flush = A(fn_gl_void, "glFlush");
    fn_create_sync create_sync = A(fn_create_sync, "eglCreateSyncKHR");
    fn_client_wait client_wait = A(fn_client_wait, "eglClientWaitSyncKHR");
    fn_destroy_sync destroy_sync = A(fn_destroy_sync, "eglDestroySyncKHR");
    int cur = r->cur, prev = r->prev, i;
#if MG_MOBILE_GRAPHICS
    bool taken;
    void *paused;
    if (!r->shell) {
        mesa_present(r->width, r->height);
        mg_run_count_frame();
        return true;
    }
    if (flush) flush();
    r->fence[cur] = create_sync ? create_sync(r->d, EGL_SYNC_FENCE_KHR_, NULL) : NULL;
    if (prev >= 0) {
        if (r->fence[prev]) {
            /* (A second at the most; it has passed as a rule: the frame was flushed a swap ago.) */
            if (client_wait) client_wait(r->d, r->fence[prev], EGL_SYNC_FLUSH_COMMANDS_BIT_KHR_, 1000000000ull);
            if (destroy_sync) destroy_sync(r->d, r->fence[prev]);
            r->fence[prev] = NULL;
        }
        /* (Not in the display's turn: the shell draws on its own device, and may wait for the screen.) */
        paused = mg_egl_turn_pause();
        taken = run->gfx.window_frame(run->gfx.user, r->share[prev], r->width, r->height);
        mg_egl_turn_resume(paused);
        if (!taken) {
            mg_warn("egl: the shell did not take a frame of the window from Mesa's shared texture: from now on its frames are read back");
            r->shell = false;
            for (i = 0; i < 3; i++)
                if (r->fence[i] && destroy_sync) {
                    destroy_sync(r->d, r->fence[i]);
                    r->fence[i] = NULL;
                }
            /* (This frame, in the current pbuffer, which the app goes on drawing into.) */
            mesa_present(r->width, r->height);
            mg_run_count_frame();
            return true;
        }
        if (r->frames++ == 0) mg_info("egl: the window's first frame from Mesa went to the shell by its shared texture");
        mg_run_count_frame();
    }
    r->prev = cur;
    r->cur = (cur + 1) % 3;
#else
    const char *why = NULL;
    void *paused;
    bool taken;
    if (!r->shell) goto readback;

    if (!flush || !create_sync || !client_wait || !destroy_sync) {
        why = "fence functions are unavailable";
        goto fallback;
    }
    r->fence[cur] = create_sync(r->d, EGL_SYNC_FENCE_KHR, NULL);
    if (!r->fence[cur]) {
        why = "the frame fence could not be created";
        goto fallback;
    }
    flush();
    if (prev >= 0) {
        /* The producer flushed this fence on the previous swap. */
        if (!r->fence[prev] ||
            client_wait(r->d, r->fence[prev], 0, 1000000000ull) != EGL_CONDITION_SATISFIED_KHR) {
            why = "the previous frame fence did not signal";
            goto fallback;
        }
        destroy_sync(r->d, r->fence[prev]);
        r->fence[prev] = NULL;
        /* The shell draws on its own device and may wait for the screen. */
        paused = mg_egl_turn_pause();
        taken = run->gfx.window_frame(run->gfx.user, r->share[prev], r->width, r->height);
        mg_egl_turn_resume(paused);
        if (!taken) {
            why = "the shell did not take the shared texture";
            goto fallback;
        }
        if (r->frames++ == 0) mg_info("egl: the window's first frame from Mesa went to the shell by its shared texture");
        mg_run_count_frame();
    }
    r->prev = cur;
    r->cur = (cur + 1) % 3;
    return true;

fallback:
    mg_warn("egl: Mesa window switched from shared textures to readback: %s", why);
    r->shell = false;
    for (i = 0; i < 3; i++) {
        if (r->fence[i] && destroy_sync) {
            destroy_sync(r->d, r->fence[i]);
            r->fence[i] = NULL;
        }
    }
readback:
    if (!mesa_present(r->d, r->pb[cur], r->width, r->height)) return false;
    mg_run_count_frame();
#endif
    return true;
}

static EGLBoolean g_eglSwapBuffers(EGLDisplay d, EGLSurface handle)
{
    surface *w = window_surface(handle), *s;
    mg_trace("eglSwapBuffers(%p)", (void *)handle);
    if (g_lost) {
        /* Nothing flushed or shown: the context is lost with Mesa's device, and let go of ("a lost device"). */
        mg_egl_lost_take_current();
        g_error = EGL_CONTEXT_LOST;
        mg_egl_lost_refused("eglSwapBuffers: EGL_CONTEXT_LOST");
        return 0;
    }
    if (w) return window_swap(d, w);
#if MG_MOBILE_GRAPHICS
    s = surface_of(handle);
    if (!s) {
        fn_swap real = A(fn_swap, "eglSwapBuffers");
        return real ? real(d, handle) : 0;
    }
    if (s->from_host) {
        const megler_run_config *run = mg_run_config();
        fn_gl_void flush = A(fn_gl_void, "glFlush");
        if (flush) flush();
        if (run->window.present) run->window.present(run->window.user);
#if defined(MG_WP81)
    } else if (s->window) {
        /* Phone ANGLE has no EGL_D3D_TEXTURE_ANGLE. Present the pbuffer. */
#else
    } else if (s->window && mg_egl_is_mesa()) {
#endif
        mesa_present(s->width, s->height);
#else
    mg_lock_acquire(&g_host_target_lock);
    s = surface_of(handle);
    if (s && s->from_host) {
        const megler_run_config *run = mg_run_config();
        fn_gl_void flush = A(fn_gl_void, "glFlush");
        u32 removed = mg_egl_device_removed();
        if (!removed) {
            if (flush) flush();
            if (g_host_target_owner == s && run->window.present) run->window.present(run->window.user);
            removed = mg_egl_device_removed();
        }
        mg_lock_release(&g_host_target_lock);
        if (removed) {
            static volatile i32 said;
            if (!mg_atomic_xchg(&said, 1)) mg_warn("egl: ANGLE's window device was lost around presentation (0x%x)", (unsigned)removed);
            g_error = EGL_CONTEXT_LOST;
            return 0;
        }
    } else {
        mg_lock_release(&g_host_target_lock);
        if (!s) {
            static volatile i32 said;
            fn_swap real = A(fn_swap, "eglSwapBuffers");
            EGLBoolean swapped = real ? real(d, handle) : 0;
            if (!swapped && real && g_mesa_loaded && g_mesa_d3d12) {
                refused("Mesa D3D12 eglSwapBuffers", &said);
                if (g_lost) mg_egl_lost_take_current();
            }
            return swapped;
        }
        const megler_window_host *host = &mg_run_config()->window;
        /* Offscreen windows still need readback when the host could not supply a native target. */
        const bool pixels = mg_egl_is_mesa() || host->present_pixels;
        if (s->window && pixels && !mesa_present(d, handle, s->width, s->height)) {
            if (g_lost) mg_egl_lost_take_current();
            return 0;
        }
#endif
    }
    mg_run_count_frame();
    return 1;
}

static EGLBoolean g_eglSwapInterval(EGLDisplay d, EGLint interval) { (void)d; (void)interval; return 1; }

static void *g_eglGetProcAddress(const char *name) { return mg_egl_resolve(name); }

/* --------------------------------------------------------- hardware buffers
 *
 * Android's EGL makes images of hardware buffers (EGL_ANDROID_image_native_buffer, ndk/mg_ahb.c): what Chromium's GPU
 * service draws a page's canvases and WebGL into. ANGLE has no such buffers, so a buffer's image is an image of a texture
 * of ANGLE's made for it in a context of the layer's own (EGL_KHR_gl_texture_2D_image), on a thread of the layer's own that
 * keeps that context current: G_BUFFERS, and G_BUFFERS_WEBVIEW for the WebView's display, where Chromium's images are
 * made (a buffer's texture is on the display its first image was asked for on, and an image of it on the other is
 * refused). The extensions are named where ANGLE has images of textures; an image of a buffer is asked for with no context
 * (EGL_NO_CONTEXT), which is the spec's.
 *
 * An image of a buffer holds the buffer until the app destroys it (mg_ahb_hold), as Android's EGL holds the GraphicBuffer:
 * the buffer's texture goes when the app has let go of the buffer and of every image of it, the images first. Deleted while
 * an image of it lived, it was copied by ANGLE for the image (EGLImageD3D::copyToLocalRendertarget), which needs as much
 * memory again and fails where Direct3D has no room; ANGLE frees the texture all the same and leaves the image's source
 * pointing at it (Texture::onDestroy does not look at what the copy said), and destroying the image then reads freed
 * memory. Chrome 158 ended so on the HP Elite x3 (0.1.0.792): egl::Image::onDestroy reading 0xe5e5e5e5 under
 * eglDestroyImageKHR, a minute after Direct3D had refused a texture of 1440x2476 for want of addresses.
 */
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#define EGL_GL_TEXTURE_2D_KHR 0x30B1
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#define EGL_BAD_PARAMETER 0x300C

typedef void *(*fn_create_image)(EGLDisplay, EGLContext, EGLenum, void *, const EGLint *);

static mg_lock g_ext_lock = MG_LOCK_INIT;
static const char *g_ext_from;         /* ANGLE's string, as it was when g_ext was made of it */
static char *g_ext;
/* Hardware buffers' textures on each of the layer's displays (the app's, the WebView's): the thread, the layer's own context current on it, a framebuffer. */
typedef struct buffers {
    service *thread;
    EGLContext ctx;
    u32 fbo;
    EGLSurface surface;                /* what ctx is current on between jobs: nothing, or a pbuffer of 1x1 */
    EGLConfig config;                  /* the configuration ctx was made with; NULL for none (EGL_KHR_no_config_context) */
    u32 program;                       /* surface control's layers drawn with it (mg_egl_ahb_compose); 0 before, ~0 when it failed */
} buffers;
static buffers g_buffers[2] = { { &G_BUFFERS, NULL, 0, NULL, NULL, 0 }, { &G_BUFFERS_WEBVIEW, NULL, 0, NULL, NULL, 0 } };

/* Whether an extension is named in a list of them. */
static bool has_ext(const char *list, const char *name)
{
    size_t n = strlen(name);
    const char *at = list;
    while (list && (at = strstr(at, name)) != NULL) {
        if ((at == list || at[-1] == ' ') && (at[n] == ' ' || at[n] == 0)) return true;
        at += n;
    }
    return false;
}

/*
 * ANGLE's extensions and the layer's own: fence syncs (below), and the two of hardware buffers where ANGLE has what they
 * are made of.
 */
static const char *layer_extensions(const char *angle)
{
    static const char fences[] = " EGL_KHR_fence_sync EGL_KHR_wait_sync EGL_ANDROID_native_fence_sync";
    static const char buffers[] = " EGL_ANDROID_get_native_client_buffer EGL_ANDROID_image_native_buffer";
    const char *out;
    bool images;
    if (!angle) return angle;
    images = has_ext(angle, "EGL_KHR_image_base") && has_ext(angle, "EGL_KHR_gl_texture_2D_image");
    mg_lock_acquire(&g_ext_lock);
    if (g_ext_from != angle || !g_ext) {
        char *ext = (char *)mg_alloc(strlen(angle) + sizeof(fences) + sizeof(buffers));
        strcpy(ext, angle);
        if (!has_ext(angle, "EGL_KHR_fence_sync")) strcat(ext, fences);
        if (images) strcat(ext, buffers);
        /* (One made before may still be read by whoever asked for it then: it is kept.) */
        g_ext = ext;
        g_ext_from = angle;
    }
    out = g_ext;
    mg_lock_release(&g_ext_lock);
    return out;
}

/*
 * The client extensions (eglQueryString of EGL_NO_DISPLAY) an app is told: ANGLE's without the ways to ask ANGLE itself for
 * a display of a renderer or a device of its choosing -- EGL_ANGLE_platform_angle_d3d, _opengl, _null, _vulkan and the other
 * EGL_ANGLE_platform_angle_*, EGL_ANGLE_device_creation*, EGL_EXT_platform_device -- which no Android device's EGL names. A
 * display got so is ANGLE's own, none of the layer's (eglInitialize refuses it). Chromium's older GL code (gl_surface_egl.cc)
 * asks for ANGLE's Direct3D 11 display, then Direct3D 9, wherever the client extensions name EGL_ANGLE_platform_angle_d3d, and
 * eglGetDisplay's only where they name none: CCTV News' UC WebView core (libwebviewuc.so) found neither ("eglInitialize
 * D3D11 failed with error EGL_BAD_DISPLAY"), its GPU thread ended with gpu::InitializeGLThreadSafe() failed, and the app
 * with it (0.1.0.880). EGL_ANGLE_platform_angle itself stays, as Android 10 on names it.
 */
static mg_lock g_client_ext_lock = MG_LOCK_INIT;
static const char *g_client_ext_from;
static char *g_client_ext;

static bool client_extension_hidden(const char *name, size_t n)
{
    static const char *const prefixes[] = { "EGL_ANGLE_platform_angle_", "EGL_ANGLE_device_creation", "EGL_EXT_platform_device" };
    size_t i;
    for (i = 0; i < MG_COUNT(prefixes); i++) {
        size_t k = strlen(prefixes[i]);
        if (n >= k && !strncmp(name, prefixes[i], k)) return true;
    }
    return false;
}

static const char *client_extensions(const char *angle)
{
    const char *out;
    if (!angle) return angle;
    mg_lock_acquire(&g_client_ext_lock);
    if (g_client_ext_from != angle || !g_client_ext) {
        char *ext = (char *)mg_alloc(strlen(angle) + 1), *w = ext;
        const char *p = angle;
        while (*p) {
            const char *e;
            while (*p == ' ') p++;
            for (e = p; *e && *e != ' '; e++) {}
            if (e > p && !client_extension_hidden(p, (size_t)(e - p))) {
                if (w != ext) *w++ = ' ';
                memcpy(w, p, (size_t)(e - p));
                w += e - p;
            }
            p = e;
        }
        *w = 0;
        /* (One made before may still be read by whoever asked for it then: it is kept.) */
        g_client_ext = ext;
        g_client_ext_from = angle;
    }
    out = g_client_ext;
    mg_lock_release(&g_client_ext_lock);
    return out;
}

/* On a display's G_BUFFERS: the layer's own context there, current from the first job on. */
static bool buffer_context(int which)
{
    static const EGLint es2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    fn_create_context create = A(fn_create_context, "eglCreateContext");
    fn_make_current make = A(fn_make_current, "eglMakeCurrent");
    EGLDisplay d = which ? webview_display() : display();
    EGLContext ctx;
    EGLSurface surface = NULL;
    if (g_buffers[which].ctx) return true;
    if (!d || !create || !make) return false;
    ctx = create(d, NULL, NULL, es2);
    if (ctx) turn_before(d, ctx);
    if (!ctx || !make(d, NULL, NULL, ctx)) {
        /* Without contexts that need no configuration, or none current without a surface: a configuration's, over a pbuffer. */
        static const EGLint want[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_NONE };
        static const EGLint one[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        fn_choose_config choose = A(fn_choose_config, "eglChooseConfig");
        fn_pbuffer pbuffer = A(fn_pbuffer, "eglCreatePbufferSurface");
        fn_destroy_context destroy = A(fn_destroy_context, "eglDestroyContext");
        EGLConfig config = NULL;
        EGLint n = 0;
        if (ctx && destroy) destroy(d, ctx);
        ctx = NULL;
        if (choose && pbuffer && choose(d, want, &config, 1, &n) && n > 0) {
            ctx = create(d, config, NULL, es2);
            surface = ctx ? pbuffer(d, config, one) : NULL;
        }
        if (ctx) turn_before(d, ctx);
        if (!ctx || !surface || !make(d, surface, surface, ctx)) {
            mg_err("egl: no context of the layer's own for hardware buffers' textures%s; no image of one can be made", which ? " on the WebView's display" : "");
            return false;
        }
        g_buffers[which].config = config;
    }
    turn_bound(d, surface, surface, ctx);
    g_buffers[which].surface = surface;
    g_buffers[which].ctx = ctx;
    return true;
}

enum { J_IMAGE, J_READ, J_UPLOAD, J_FORGET };
typedef struct buffer_job {
    mg_ahb *b;
    int what;
    void *image;
    bool ok;
    turn_thread *lender;               /* the thread that asked, which waits for it */
} buffer_job;

static void buffer_job_work(buffer_job *j);

/* A job in its display's turn: the turn of the thread that asked, when that one holds it (turn_begin). */
static void buffer_job_run(void *p)
{
    buffer_job *j = (buffer_job *)p;
    turn_thread *t = &t_turn;
    EGLDisplay d = j->b->display ? webview_display() : display();
    if (!t->ctx) t->dpy = d;
    t->lender = j->lender;
    t->lent = j->lender && j->lender->held == turn_of(d) ? j->lender->held : NULL;
    turn_begin();
    buffer_job_work(j);
    turn_end();
    t->lent = NULL;
    t->lender = NULL;
}

typedef void (*fn_image)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
typedef void (*fn_sub_image)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);

/* Only level zero of these private textures is ever sampled. Allocating a
 * mip chain wastes memory and can make ANGLE export the wrong backing
 * texture for power-of-two frames on Direct3D feature level 9_3. */
static void upload_single_level(fn_image image, fn_sub_image sub_image, u32 format, u32 type, i32 w, i32 h, const void *pixels)
{
    enum { TEXTURE_2D = 0x0DE1, RGBA = 0x1908, RGBA8 = 0x8058, RGB8 = 0x8051, RGB565 = 0x8D62, UNSIGNED_BYTE = 0x1401 };
    typedef void (*fn_storage)(u32, i32, u32, i32, i32);
    fn_storage storage = A(fn_storage, "glTexStorage2DEXT");
    if (!storage) {
        image(TEXTURE_2D, 0, (i32)format, w, h, 0, format, type, pixels);
        return;
    }
    u32 internal = format == RGBA ? RGBA8 : type == UNSIGNED_BYTE ? RGB8 : RGB565;
    storage(TEXTURE_2D, 1, internal, w, h);
    if (pixels) sub_image(TEXTURE_2D, 0, 0, 0, w, h, format, type, pixels);
}

static void buffer_job_work(buffer_job *j)
{
    enum {
        TEXTURE_2D = 0x0DE1, LINEAR = 0x2601, CLAMP_TO_EDGE = 0x812F, MIN_FILTER = 0x2801, MAG_FILTER = 0x2800, WRAP_S = 0x2802,
        WRAP_T = 0x2803, UNPACK_ALIGNMENT = 0x0CF5, PACK_ALIGNMENT = 0x0D05, FRAMEBUFFER = 0x8D40, COLOR_ATTACHMENT0 = 0x8CE0,
        RGBA = 0x1908, UNSIGNED_BYTE = 0x1401, UNSIGNED_SHORT_5_6_5 = 0x8363
    };
    typedef void (*fn_gen)(i32, u32 *);
    typedef void (*fn_bind)(u32, u32);
    typedef void (*fn_param)(u32, u32, i32);
    typedef void (*fn_storei)(u32, i32);
    typedef void (*fn_read)(i32, i32, i32, i32, u32, u32, void *);
    typedef void (*fn_fbo_texture)(u32, u32, u32, u32, i32);
    static const EGLint preserved[] = { EGL_IMAGE_PRESERVED_KHR, 1, EGL_NONE };
    mg_ahb *b = j->b;
    buffers *own = &g_buffers[b->display];
    fn_gen gen = A(fn_gen, "glGenTextures"), del = A(fn_gen, "glDeleteTextures"), gen_fbo = A(fn_gen, "glGenFramebuffers");
    fn_bind bind = A(fn_bind, "glBindTexture"), bind_fbo = A(fn_bind, "glBindFramebuffer");
    fn_param param = A(fn_param, "glTexParameteri");
    fn_storei storei = A(fn_storei, "glPixelStorei");
    fn_image tex_image = A(fn_image, "glTexImage2D");
    fn_sub_image sub_image = A(fn_sub_image, "glTexSubImage2D");
    fn_read read = A(fn_read, "glReadPixels");
    fn_fbo_texture fbo_texture = A(fn_fbo_texture, "glFramebufferTexture2D");
    fn_gl_void flush = A(fn_gl_void, "glFlush");
    fn_create_image create_image = A(fn_create_image, "eglCreateImageKHR");
    u32 format, type, w = b->width, h = b->height;
    if (!gen || !bind || !param || !storei || !tex_image || !sub_image || !flush || !buffer_context(b->display) || !mg_ahb_gl_format(b, &format, &type)) return;
    switch (j->what) {
    case J_IMAGE:
        if (!create_image) return;
        if (!b->texture) {
            gen(1, &b->texture);
            bind(TEXTURE_2D, b->texture);
            param(TEXTURE_2D, MIN_FILTER, LINEAR);
            param(TEXTURE_2D, MAG_FILTER, LINEAR);
            param(TEXTURE_2D, WRAP_S, CLAMP_TO_EDGE);
            param(TEXTURE_2D, WRAP_T, CLAMP_TO_EDGE);
            storei(UNPACK_ALIGNMENT, 1);
            upload_single_level(tex_image, sub_image, format, type, (i32)w, (i32)h, b->pixels);
            b->cpu_newer = false;
        } else if (b->cpu_newer && b->pixels) {
            bind(TEXTURE_2D, b->texture);
            storei(UNPACK_ALIGNMENT, 1);
            sub_image(TEXTURE_2D, 0, 0, 0, (i32)w, (i32)h, format, type, b->pixels);
            b->cpu_newer = false;
        }
        j->image = create_image(b->display ? g_webview_display : g_display, own->ctx, EGL_GL_TEXTURE_2D_KHR, (void *)(mg_addr)b->texture, preserved);
        flush();
        j->ok = j->image != NULL;
        break;
    case J_READ:
        if (!b->texture || !b->pixels || !read || !bind_fbo || !fbo_texture || (!own->fbo && !gen_fbo)) return;
        if (!own->fbo) gen_fbo(1, &own->fbo);
        bind_fbo(FRAMEBUFFER, own->fbo);
        fbo_texture(FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, b->texture, 0);
        storei(PACK_ALIGNMENT, 1);
        if (format == RGBA) {
            read(0, 0, (i32)w, (i32)h, RGBA, UNSIGNED_BYTE, b->pixels);
        } else {
            /* What every OpenGL ES reads, R, G, B, A bytes, packed into the buffer's own format. */
            u8 *rgba = (u8 *)malloc((size_t)w * h * 4);
            size_t i, n = (size_t)w * h;
            if (rgba) {
                read(0, 0, (i32)w, (i32)h, RGBA, UNSIGNED_BYTE, rgba);
                for (i = 0; i < n; i++) {
                    const u8 *s = rgba + i * 4;
                    if (type == UNSIGNED_SHORT_5_6_5) {
                        u16 v = (u16)(((s[0] >> 3) << 11) | ((s[1] >> 2) << 5) | (s[2] >> 3));
                        b->pixels[i * 2] = (u8)v;
                        b->pixels[i * 2 + 1] = (u8)(v >> 8);
                    } else {
                        memcpy(b->pixels + i * 3, s, 3);
                    }
                }
                free(rgba);
            }
        }
        fbo_texture(FRAMEBUFFER, COLOR_ATTACHMENT0, TEXTURE_2D, 0, 0);
        bind_fbo(FRAMEBUFFER, 0);
        j->ok = true;
        break;
    case J_UPLOAD:
        if (!b->texture || !b->pixels) return;
        bind(TEXTURE_2D, b->texture);
        storei(UNPACK_ALIGNMENT, 1);
        sub_image(TEXTURE_2D, 0, 0, 0, (i32)w, (i32)h, format, type, b->pixels);
        flush();
        j->ok = true;
        break;
    case J_FORGET:
        /* (No image of it the app has left: each held the buffer. A texture of the app's made of one keeps it alive in ANGLE, which copies it then.) */
        if (b->texture && del) del(1, &b->texture);
        b->texture = 0;
        flush();
        j->ok = true;
        break;
    }
}

static bool buffer_job_do(mg_ahb *b, int what, void **image)
{
    buffer_job j;
    memset(&j, 0, sizeof(j));
    j.b = b;
    j.what = what;
    j.lender = &t_turn;
    run_on(g_buffers[b->display].thread, buffer_job_run, &j);
    turn_back();
    if (image) *image = j.image;
    return j.ok;
}

void *mg_egl_ahb_image(mg_ahb *b, void *d)
{
    void *image = NULL;
    int which = which_display(d);
    mg_lock_acquire(&b->lock);
    if (b->texture && b->display != which) {
        mg_note_once("egl: an image of a hardware buffer was asked for on one of the layer's displays while its texture is on the other: refused");
    } else {
        b->display = (u8)which;
        buffer_job_do(b, J_IMAGE, &image);
    }
    mg_lock_release(&b->lock);
    return image;
}
bool mg_egl_ahb_read(mg_ahb *b) { return buffer_job_do(b, J_READ, NULL); }
bool mg_egl_ahb_upload(mg_ahb *b) { return buffer_job_do(b, J_UPLOAD, NULL); }
void mg_egl_ahb_forget(mg_ahb *b) { buffer_job_do(b, J_FORGET, NULL); }

/* The images of buffers the app has (above): each with the buffer it holds. */
typedef struct buffer_image {
    EGLDisplay d;
    void *image;
    mg_ahb *b;
} buffer_image;
static buffer_image *g_buffer_images;
static u32 g_nbuffer_images, g_buffer_images_cap;
static mg_lock g_buffer_images_lock = MG_LOCK_INIT;

static void buffer_image_add(EGLDisplay d, void *image, mg_ahb *b)
{
    mg_ahb_hold(b);
    mg_lock_acquire(&g_buffer_images_lock);
    if (g_nbuffer_images == g_buffer_images_cap) {
        g_buffer_images_cap = g_buffer_images_cap ? g_buffer_images_cap * 2 : 32;
        g_buffer_images = (buffer_image *)mg_realloc(g_buffer_images, sizeof(*g_buffer_images) * g_buffer_images_cap);
    }
    g_buffer_images[g_nbuffer_images].d = d;
    g_buffer_images[g_nbuffer_images].image = image;
    g_buffer_images[g_nbuffer_images].b = b;
    g_nbuffer_images++;
    mg_lock_release(&g_buffer_images_lock);
}

/* The buffer an image of the app's held, its entry gone; NULL for an image of anything else. */
static mg_ahb *buffer_image_take(EGLDisplay d, void *image)
{
    mg_ahb *b = NULL;
    u32 i;
    if (!g_nbuffer_images) return NULL;
    mg_lock_acquire(&g_buffer_images_lock);
    for (i = 0; i < g_nbuffer_images; i++)
        if (g_buffer_images[i].image == image && g_buffer_images[i].d == d) {
            b = g_buffer_images[i].b;
            g_buffer_images[i] = g_buffer_images[--g_nbuffer_images];
            break;
        }
    mg_lock_release(&g_buffer_images_lock);
    return b;
}

int mg_egl_buffer_images(void) { return (int)g_nbuffer_images; }

/* ------------------------------------------- surface control's layers on the graphics processor
 *
 * A window's layers of surface control (ndk/mg_ndk.c) composed as SurfaceFlinger composes them: each hardware buffer's
 * texture drawn into a texture of the window's, nothing of it read back. The buffers' textures are this layer's own, in the
 * hardware buffers' context on the app's display (above), which draws them here: into a pbuffer of the window's size, made
 * through eglCreatePbufferSurface as an app's is, so ANGLE's device holds its keyed mutex, and handed on from there as a
 * window surface's frame is (the caller's `hand`: drivers/mg_java_ndk.c gives it to the shell, mg_java_gl_share_frame, which
 * copies it on the graphics processor). Cleared to opaque black, each layer drawn opaque over what is under it, as the copy
 * through memory has them (a layer's alpha is not blended there either, and the window's frame is opaque). A buffer's rows are
 * top first (row 0 its top, as Chromium draws a buffer for SurfaceFlinger and as the read-back takes it), the pbuffer's bottom
 * first, as OpenGL's frames are: the place's top goes to the pbuffer's top. Nearest pixels where the copy scales, filtered here.
 *
 * The draw runs where the buffers' jobs run, in the display's turn; Chromium's drawing into the buffers, on its own threads in
 * contexts of its own, came before on the display's one Direct3D device, so what is drawn here is what Chromium drew, and what
 * it draws into a buffer next comes after.
 */
#define EGL_GREEN_SIZE_ 0x3023
#define EGL_BLUE_SIZE_ 0x3022
#define EGL_ALPHA_SIZE_ 0x3021

typedef struct compose_job {
    mg_egl_compose_target *target;
    const mg_nwindow_layer *layers;
    int n, width, height;
    bool (*hand)(void *display, void *pbuffer, bool fresh, void *user);
    void *user;
    bool end, ok;
    turn_thread *lender;
} compose_job;

/* The buffers' context's program for the layers: a quad's corners in clip space and their texture coordinates; made once. 0: none. */
static u32 compose_program(buffers *own)
{
    enum { VERTEX_SHADER = 0x8B31, FRAGMENT_SHADER = 0x8B30, COMPILE_STATUS = 0x8B81, LINK_STATUS = 0x8B82 };
    typedef u32 (*fn_create_shader)(u32);
    typedef void (*fn_source)(u32, i32, const char *const *, const i32 *);
    typedef void (*fn_name)(u32);
    typedef void (*fn_get_iv)(u32, u32, i32 *);
    typedef u32 (*fn_create_program)(void);
    typedef void (*fn_attach)(u32, u32);
    typedef void (*fn_bind_attrib)(u32, u32, const char *);
    typedef i32 (*fn_uniform_location)(u32, const char *);
    typedef void (*fn_uniform1i)(i32, i32);
    static const char *const vs = "attribute vec2 p;\nattribute vec2 t;\nvarying vec2 v;\n"
                                  "void main() {\n    v = t;\n    gl_Position = vec4(p, 0.0, 1.0);\n}\n";
    static const char *const fs = "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n"
                                  "uniform sampler2D s;\nvarying vec2 v;\n"
                                  "void main() {\n    gl_FragColor = vec4(texture2D(s, v).rgb, 1.0);\n}\n";
    fn_create_shader create_shader = A(fn_create_shader, "glCreateShader");
    fn_source source = A(fn_source, "glShaderSource");
    fn_name compile = A(fn_name, "glCompileShader"), delete_shader = A(fn_name, "glDeleteShader"), link = A(fn_name, "glLinkProgram");
    fn_name use = A(fn_name, "glUseProgram"), delete_program = A(fn_name, "glDeleteProgram");
    fn_get_iv shader_iv = A(fn_get_iv, "glGetShaderiv"), program_iv = A(fn_get_iv, "glGetProgramiv");
    fn_create_program create_program = A(fn_create_program, "glCreateProgram");
    fn_attach attach = A(fn_attach, "glAttachShader");
    fn_bind_attrib bind_attrib = A(fn_bind_attrib, "glBindAttribLocation");
    fn_uniform_location location = A(fn_uniform_location, "glGetUniformLocation");
    fn_uniform1i uniform1i = A(fn_uniform1i, "glUniform1i");
    u32 shaders[2] = { 0, 0 }, program = 0;
    i32 ok = 0, i;
    if (own->program) return own->program == ~0u ? 0 : own->program;
    own->program = ~0u;
    if (!create_shader || !source || !compile || !delete_shader || !link || !use || !delete_program || !shader_iv || !program_iv ||
        !create_program || !attach || !bind_attrib || !location || !uniform1i)
        return 0;
    for (i = 0; i < 2; i++) {
        const char *text = i ? fs : vs;
        shaders[i] = create_shader(i ? FRAGMENT_SHADER : VERTEX_SHADER);
        source(shaders[i], 1, &text, NULL);
        compile(shaders[i]);
        ok = 0;
        shader_iv(shaders[i], COMPILE_STATUS, &ok);
        if (!ok) break;
    }
    if (ok) {
        program = create_program();
        attach(program, shaders[0]);
        attach(program, shaders[1]);
        bind_attrib(program, 0, "p");
        bind_attrib(program, 1, "t");
        link(program);
        ok = 0;
        program_iv(program, LINK_STATUS, &ok);
    }
    for (i = 0; i < 2; i++)
        if (shaders[i]) delete_shader(shaders[i]);
    if (!ok) {
        if (program) delete_program(program);
        mg_warn("egl: the program surface control's layers are drawn with did not compile or link: windows' layers are copied in memory");
        return 0;
    }
    use(program);
    uniform1i(location(program, "s"), 0);
    own->program = program;
    return program;
}

static void compose_work(compose_job *j)
{
    enum { TEXTURE_2D = 0x0DE1, COLOR_BUFFER_BIT = 0x4000, FLOAT = 0x1406, TRIANGLE_STRIP = 5 };
    typedef void (*fn_bind)(u32, u32);
    typedef void (*fn_viewport)(i32, i32, i32, i32);
    typedef void (*fn_clear_color)(float, float, float, float);
    typedef void (*fn_clear)(u32);
    typedef void (*fn_enable_array)(u32);
    typedef void (*fn_attrib_pointer)(u32, i32, u32, u8, i32, const void *);
    typedef void (*fn_draw)(u32, i32, i32);
    typedef void (*fn_use)(u32);
    static const EGLint want[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE_, 8,
                                   EGL_BLUE_SIZE_, 8, EGL_ALPHA_SIZE_, 8, EGL_NONE };
    buffers *own = &g_buffers[0];
    mg_egl_compose_target *t = j->target;
    EGLDisplay d = display();
    fn_make_current make = A(fn_make_current, "eglMakeCurrent");
    fn_destroy_surface destroy = A(fn_destroy_surface, "eglDestroySurface");
    fn_choose_config choose = A(fn_choose_config, "eglChooseConfig");
    fn_bind bind = A(fn_bind, "glBindTexture"), bind_buffer = A(fn_bind, "glBindBuffer");
    fn_viewport viewport = A(fn_viewport, "glViewport");
    fn_clear_color clear_color = A(fn_clear_color, "glClearColor");
    fn_clear clear = A(fn_clear, "glClear");
    fn_enable_array enable_array = A(fn_enable_array, "glEnableVertexAttribArray");
    fn_attrib_pointer attrib_pointer = A(fn_attrib_pointer, "glVertexAttribPointer");
    fn_draw draw = A(fn_draw, "glDrawArrays");
    fn_use use = A(fn_use, "glUseProgram");
    u32 program;
    bool fresh = false;
    int i;
    if (j->end) {
        if (t->pbuffer && d && destroy) destroy(d, t->pbuffer);
        t->pbuffer = NULL;
        t->width = t->height = 0;
        j->ok = true;
        return;
    }
    if (!d || !make || !destroy || !choose || !bind || !bind_buffer || !viewport || !clear_color || !clear || !enable_array || !attrib_pointer ||
        !draw || !use || !buffer_context(0))
        return;
    /* Every buffer's texture made here, on the app's display, and as new as its pixels: else the frame is copied in memory. */
    for (i = 0; i < j->n; i++) {
        const mg_ahb *b = mg_ahb_of(j->layers[i].buffer);
        if (!b || !b->texture || b->display != 0 || b->cpu_newer) return;
    }
    if (t->pbuffer && (t->width != j->width || t->height != j->height)) {
        destroy(d, t->pbuffer);
        t->pbuffer = NULL;
    }
    if (!t->pbuffer) {
        const EGLint size[] = { EGL_WIDTH, j->width, EGL_HEIGHT, j->height, EGL_NONE };
        EGLConfig config = own->config;
        EGLint n = 0;
        if (!config && (!choose(d, want, &config, 1, &n) || n < 1)) config = NULL;
        t->pbuffer = config ? g_eglCreatePbufferSurface(d, config, size) : NULL;
        if (!t->pbuffer) {
            mg_note_once("egl: no %dx%d pbuffer to compose surface control's layers in on the graphics processor: they are copied in memory", j->width, j->height);
            return;
        }
        t->width = j->width;
        t->height = j->height;
        fresh = true;
    }
    if (!make(d, t->pbuffer, t->pbuffer, own->ctx)) {
        mg_note_once("egl: the hardware buffers' context could not be made current on the pbuffer of surface control's layers: they are copied in memory");
        return;
    }
    turn_bound(d, t->pbuffer, t->pbuffer, own->ctx);
    program = compose_program(own);
    if (program) {
        const float w = (float)j->width, h = (float)j->height;
        use(program);
        bind_buffer(0x8892 /* GL_ARRAY_BUFFER */, 0);
        viewport(0, 0, j->width, j->height);
        clear_color(0.0f, 0.0f, 0.0f, 1.0f);
        clear(COLOR_BUFFER_BIT);
        enable_array(0);
        enable_array(1);
        for (i = 0; i < j->n; i++) {
            const mg_nwindow_layer *l = &j->layers[i];
            const mg_ahb *b = mg_ahb_of(l->buffer);
            const float bw = (float)b->width, bh = (float)b->height;
            /* Clip space's y is up: the place's top row at 1 - 2 top / h. The texture's t is down its rows, row 0 the buffer's top. */
            const float x0 = 2.0f * (float)l->dst[0] / w - 1.0f, x1 = 2.0f * (float)l->dst[2] / w - 1.0f;
            const float y0 = 1.0f - 2.0f * (float)l->dst[1] / h, y1 = 1.0f - 2.0f * (float)l->dst[3] / h;
            const float u0 = (float)l->src[0] / bw, u1 = (float)l->src[2] / bw, v0 = (float)l->src[1] / bh, v1 = (float)l->src[3] / bh;
            const float quad[16] = { x0, y1, u0, v1, x1, y1, u1, v1, x0, y0, u0, v0, x1, y0, u1, v0 };
            bind(TEXTURE_2D, b->texture);
            attrib_pointer(0, 2, FLOAT, 0, 16, quad);
            attrib_pointer(1, 2, FLOAT, 0, 16, quad + 2);
            draw(TRIANGLE_STRIP, 0, 4);
        }
        bind(TEXTURE_2D, 0);
        j->ok = j->hand ? j->hand(d, t->pbuffer, fresh, j->user) : true;
    }
    make(d, own->surface, own->surface, own->ctx);
    turn_bound(d, own->surface, own->surface, own->ctx);
}

static void compose_job_run(void *p)
{
    compose_job *j = (compose_job *)p;
    turn_thread *t = &t_turn;
    EGLDisplay d = display();
    if (!t->ctx) t->dpy = d;
    t->lender = j->lender;
    t->lent = j->lender && j->lender->held == turn_of(d) ? j->lender->held : NULL;
    turn_begin();
    compose_work(j);
    turn_end();
    t->lent = NULL;
    t->lender = NULL;
}

bool mg_egl_ahb_compose(mg_egl_compose_target *target, int width, int height, const mg_nwindow_layer *layers, int n,
                        bool (*hand)(void *display, void *pbuffer, bool fresh, void *user), void *user)
{
    compose_job j;
    if (!target || width <= 0 || height <= 0 || n < 0 || (n && !layers) || mg_egl_is_mesa() || !display()) return false;
    memset(&j, 0, sizeof(j));
    j.target = target;
    j.layers = layers;
    j.n = n;
    j.width = width;
    j.height = height;
    j.hand = hand;
    j.user = user;
    j.lender = &t_turn;
    run_on(g_buffers[0].thread, compose_job_run, &j);
    turn_back();
    return j.ok;
}

void mg_egl_ahb_compose_end(mg_egl_compose_target *target)
{
    compose_job j;
    if (!target || !target->pbuffer) return;
    memset(&j, 0, sizeof(j));
    j.target = target;
    j.end = true;
    j.lender = &t_turn;
    run_on(g_buffers[0].thread, compose_job_run, &j);
    turn_back();
}

/* ------------------------------------------------- whether ANGLE draws OpenGL ES 1
 *
 * On a display of OpenGL ES 2 at most, before the first version-1 context is made (es1_on_es2): a version-1 context of the
 * layer's own on a 4x4 pbuffer, a green square drawn over it once with GL10's calls -- a vertex array, a colour, the
 * matrices -- and one of its pixels read back. On the layer's service thread, which has no context of its own, in the turn
 * of the thread that asked when that one holds the display's (as a hardware buffer's job is: buffer_job_run), so that no
 * other thread's drawing runs in ANGLE meanwhile. A single draw: ANGLE as gecko-w10m builds it refuses that one and ends
 * the app only at the next.
 */
typedef struct es1_try {
    EGLDisplay d;
    turn_thread *lender;
    u32 error;                         /* glGetError after the draw */
    u8 pixel[4];
    const char *failed;                /* the step that failed before the draw, if one did */
    bool drew;
} es1_try;

static void es1_try_work(es1_try *j)
{
    enum {
        COLOR_BUFFER_BIT = 0x4000, PROJECTION = 0x1701, MODELVIEW = 0x1700, VERTEX_ARRAY = 0x8074, FLOAT = 0x1406, TRIANGLE_STRIP = 5,
        RGBA = 0x1908, UNSIGNED_BYTE = 0x1401, SURFACE_TYPE = EGL_SURFACE_TYPE, GREEN_SIZE = 0x3023, BLUE_SIZE = 0x3022,
        ALPHA_SIZE = 0x3021
    };
    typedef void (*fn_float4)(float, float, float, float);
    typedef void (*fn_enum)(u32);
    typedef void (*fn_none)(void);
    typedef void (*fn_rect)(i32, i32, i32, i32);
    typedef void (*fn_vertex_pointer)(i32, u32, i32, const void *);
    typedef void (*fn_draw_arrays)(u32, i32, i32);
    typedef u32 (*fn_error)(void);
    typedef void (*fn_read)(i32, i32, i32, i32, u32, u32, void *);
    static const EGLint want[] = { SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, GREEN_SIZE, 8, BLUE_SIZE, 8, ALPHA_SIZE, 8, EGL_NONE };
    static const EGLint es1[] = { EGL_CONTEXT_CLIENT_VERSION, 1, EGL_NONE };
    static const EGLint size[] = { EGL_WIDTH, 4, EGL_HEIGHT, 4, EGL_NONE };
    static const float square[] = { -1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f };
    fn_choose_config choose = A(fn_choose_config, "eglChooseConfig");
    fn_create_context create = A(fn_create_context, "eglCreateContext");
    fn_float4 clear_color = A(fn_float4, "glClearColor"), color = A(fn_float4, "glColor4f");
    fn_enum clear = A(fn_enum, "glClear"), matrix_mode = A(fn_enum, "glMatrixMode");
    fn_enum enable_client = A(fn_enum, "glEnableClientState"), disable_client = A(fn_enum, "glDisableClientState");
    fn_none identity = A(fn_none, "glLoadIdentity");
    fn_rect viewport = A(fn_rect, "glViewport");
    fn_vertex_pointer vertex_pointer = A(fn_vertex_pointer, "glVertexPointer");
    fn_draw_arrays draw = A(fn_draw_arrays, "glDrawArrays");
    fn_error get_error = A(fn_error, "glGetError");
    fn_read read = A(fn_read, "glReadPixels");
    EGLConfig config = NULL;
    EGLContext ctx = NULL;
    EGLSurface pb = NULL;
    EGLint n = 0;
    if (!choose || !create || !clear_color || !color || !clear || !matrix_mode || !enable_client || !disable_client || !identity || !viewport
        || !vertex_pointer || !draw || !get_error || !read) {
        j->failed = "a function of EGL's or OpenGL ES 1's is missing";
        return;
    }
    if (!choose(j->d, want, &config, 1, &n) || n < 1) j->failed = "no 8888 configuration for a pbuffer";
    else if (!(ctx = create(j->d, config, NULL, es1))) j->failed = "no context of version 1";
    else if (!(pb = g_eglCreatePbufferSurface(j->d, config, size))) j->failed = "no pbuffer";
    else if (!g_eglMakeCurrent(j->d, pb, pb, ctx)) j->failed = "the context could not be made current";
    else {
        turn_begin();
        viewport(0, 0, 4, 4);
        clear_color(0.0f, 0.0f, 0.0f, 0.0f);
        clear(COLOR_BUFFER_BIT);
        matrix_mode(PROJECTION);
        identity();
        matrix_mode(MODELVIEW);
        identity();
        enable_client(VERTEX_ARRAY);
        vertex_pointer(2, FLOAT, 0, square);
        color(0.0f, 1.0f, 0.0f, 1.0f);
        draw(TRIANGLE_STRIP, 0, 4);
        j->error = get_error();
        read(1, 1, 1, 1, RGBA, UNSIGNED_BYTE, j->pixel);
        disable_client(VERTEX_ARRAY);
        while (get_error()) {}
        turn_end();
        g_eglMakeCurrent(j->d, NULL, NULL, NULL);
        j->drew = j->error == 0 && j->pixel[0] < 16 && j->pixel[1] > 239 && j->pixel[2] < 16;
    }
    if (pb) g_eglDestroySurface(j->d, pb);
    if (ctx) g_eglDestroyContext(j->d, ctx);
}

static void es1_try_job(void *p)
{
    es1_try *j = (es1_try *)p;
    turn_thread *t = &t_turn;
    if (!t->ctx) t->dpy = j->d;
    t->lender = j->lender;
    t->lent = j->lender && j->lender->held == turn_of(j->d) ? j->lender->held : NULL;
    turn_begin();
    es1_try_work(j);
    turn_end();
    t->lent = NULL;
    t->lender = NULL;
}

static bool es1_drawn_here(EGLDisplay d)
{
    es1_try j;
    u64 t0 = mg_time_monotonic_ns();
    memset(&j, 0, sizeof(j));
    j.d = d;
    j.lender = &t_turn;
    on_service_thread(es1_try_job, &j);
    turn_back();
    if (j.drew)
        mg_info("egl: OpenGL ES 1 on this graphics processor (Direct3D feature level %d_%d, OpenGL ES 2 at most): ANGLE draws it, with "
                "OpenGL ES 2's shaders (a version-1 context tried on a pbuffer drew, %.1f ms); the app's version-1 contexts are made as asked",
                g_d3d_level >> 12, (g_d3d_level >> 8) & 15, (double)(mg_time_monotonic_ns() - t0) / 1e6);
    else
        mg_warn("egl: OpenGL ES 1 on this graphics processor (Direct3D feature level %d_%d, OpenGL ES 2 at most): ANGLE does not draw it "
                "(a version-1 context tried on a pbuffer: %s, error 0x%x, pixel %02x%02x%02x%02x)", g_d3d_level >> 12, (g_d3d_level >> 8) & 15,
                j.failed ? j.failed : "its draw was refused or drew nothing", (unsigned)j.error, j.pixel[0], j.pixel[1], j.pixel[2], j.pixel[3]);
    return j.drew;
}

static void *g_eglGetNativeClientBufferANDROID(const void *buffer)
{
    mg_ahb *b = mg_ahb_of(buffer);
    if (!b) {
        g_error = EGL_BAD_PARAMETER;
        return NULL;
    }
    return (u8 *)b + MG_AHB_ANWB_OFFSET;
}

/* ------------------------------------------ images of textures ANGLE cannot copy
 *
 * A texture that is an EGL image's source may be deleted while the image lives: the image keeps what it shows. Android's
 * drivers keep the texture's memory for it; ANGLE copies the texture into a render target of the image's own as the texture
 * goes ("orphaning": EGLImageD3D::copyToLocalRendertarget). A texture Direct3D cannot draw into has no render target to copy
 * from: a block-compressed one, as the RGB ETC textures are that the layer gives ANGLE as BC1 (mg_gltex.c), RGBA8 ETC2 as
 * DXT5, and an app's own S3TC ones. The copy fails -- Direct3D refuses the view asked of it, a "C++ exception" in d3d11.dll
 * in the log, from TextureStorage11_2D::getRenderTarget -- and ANGLE deletes the texture all the same (Texture::onDestroy does
 * not look at what orphaning said): the image is left with its source in freed memory, and destroying it reads there. Chrome
 * 158 has a tab's thumbnail, an ETC1 picture (620x908, as ETC2's RGB8), in such a texture and makes an EGL image of it; it
 * deleted the texture, the copy failed, and a third of a second later it ended in eglDestroyImageKHR, ANGLE's
 * egl::Image::onDestroy reading 0xe5e5e5e5, the freed memory's fill (package 775, seconds into its first page). And the copy
 * of any texture fails where Direct3D has no room for it, as it had none on 0.1.0.792 (HP Elite x3) for a texture of
 * 1440x2476 a minute before Chrome ended there the same way: the copy is a texture of the image's own, as big as the source.
 *
 * So every image of a texture (EGL_GL_TEXTURE_2D_KHR) is kept here with its texture and the textures' share group
 * (live_add), and whether its level is block-compressed (asked of ANGLE as the image is made, with the texture bound for a
 * moment, GL_ANGLE_get_tex_level_parameter; else what mg_gltex.c made of it). When the app deletes that texture while the
 * image lives (glDeleteTextures in a context of that group, through mg_gltex.c), it is unbound from that context's units and
 * its framebuffer and left to the image, as Android's drivers keep it: ANGLE deletes it once the image is destroyed -- at
 * once, when the thread that destroys it has a context of that group current; else at the next make-current of one, or the
 * next glDeleteTextures in one. Its name is the app's no more, though ANGLE gives it to nothing else meanwhile. Nothing is
 * copied, and nothing is left freed. And no image of a block-compressed texture is made a target
 * (glEGLImageTargetTexture2DOES and the like): ANGLE over Direct3D cannot reach its render target either, and the target, made
 * before that failed, held the image alive past eglDestroyImageKHR, to a deletion of its texture as above. Such a call is
 * refused as ANGLE refuses an image it does not know (GL_INVALID_VALUE), and the target is left as it was.
 *
 * The last context of the group destroyed while such an image lives would take the texture with it, through the same copy:
 * Chrome destroys a context it has lost (on 0.1.0.792 it lost its GPU contexts on that refused texture) while images of its
 * textures live on. Such a context is kept (g_held), not current anywhere and the app's no more, and destroyed once the last
 * image of its textures is: ANGLE deletes the group's textures then, with no image of them left to copy them for.
 */
#define EGL_GL_TEXTURE_LEVEL_KHR 0x30BC

typedef struct kept_source {
    EGLDisplay d;
    void *image;                       /* NULL: a free entry */
    u32 textures;                      /* the textures its source is among (live_textures) */
    u32 texture;                       /* its source */
    bool compressed;                   /* block-compressed: no target is made of the image */
    bool deleted;                      /* deleted by the app: ANGLE deletes it once no image of it is left */
} kept_source;
typedef struct kept_later {
    u32 textures, texture;
} kept_later;
static kept_source *g_kept;                                     /* g_kept_cap entries */
static kept_later *g_kept_later;                                /* their images gone: deleted in a context of theirs */
static u32 g_kept_cap, g_kept_later_cap;
static volatile i32 g_nkept, g_nkept_later;                     /* read without the lock: 0, nothing to do */
static struct { EGLDisplay d; EGLContext ctx; u32 textures; } g_held[16];   /* contexts kept for their textures' images */
static volatile i32 g_nheld;
static mg_lock g_kept_lock = MG_LOCK_INIT;

/* Whether a level of a 2D texture of the textures current here is block-compressed, which Direct3D cannot draw into. */
static bool level_compressed(u32 texture, EGLint level)
{
    enum { TEXTURE_2D = 0x0DE1, TEXTURE_BINDING_2D = 0x8069, TEXTURE_COMPRESSED = 0x86A1 };
    typedef void (*fn_bind)(u32, u32);
    typedef void (*fn_level_param)(u32, i32, u32, i32 *);
    fn_gl_get_string get_string = A(fn_gl_get_string, "glGetString");
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_bind bind = A(fn_bind, "glBindTexture");
    fn_level_param level_param = A(fn_level_param, "glGetTexLevelParameterivANGLE");
    const char *ext = get_string ? (const char *)get_string(GL_EXTENSIONS) : NULL;
    int was = 0, compressed = 0;
    /* (Asked only where the context has the extension, so that the app's context is left with no error of the layer's.) */
    if (get && bind && level_param && has_ext(ext, "GL_ANGLE_get_tex_level_parameter")) {
        get(TEXTURE_BINDING_2D, &was);
        bind(TEXTURE_2D, texture);
        level_param(TEXTURE_2D, level, TEXTURE_COMPRESSED, &compressed);
        bind(TEXTURE_2D, (u32)was);
        return compressed != 0;
    }
    return mg_gltex_block_compressed(texture);
}

/* Whether a context of the textures is kept for their images (g_held). Under g_kept_lock. */
static bool held_has(u32 textures)
{
    i32 i;
    for (i = 0; i < g_nheld; i++)
        if (g_held[i].textures == textures) return true;
    return false;
}

/* An image of a texture made: kept with its texture (above). In the turn of the calling thread. */
static void kept_image_gone(EGLDisplay d, void *image);
static void kept_image_made(EGLDisplay d, EGLContext ctx, u32 texture, const EGLint *attribs, void *image)
{
    EGLint level = 0;
    u32 textures, i;
    bool compressed;
    if (mg_egl_is_mesa()) return;
    /* (An entry of the same handle is of an image destroyed some way not seen here: ANGLE gives a destroyed image's handle again.) */
    kept_image_gone(d, image);
    for (; attribs && attribs[0] != EGL_NONE; attribs += 2)
        if (attribs[0] == EGL_GL_TEXTURE_LEVEL_KHR) level = attribs[1];
    textures = live_textures(ctx);
    if (!textures) return;
    /* (Asked of ANGLE where the texture is among those current here; else as mg_gltex.c gave it to ANGLE.) */
    compressed = textures == live_textures(t_turn.ctx) ? level_compressed(texture, level) : mg_gltex_block_compressed(texture);
    mg_lock_acquire(&g_kept_lock);
    for (i = 0; i < g_kept_cap && g_kept[i].image; i++) {}
    if (i == g_kept_cap) {
        u32 cap = g_kept_cap ? g_kept_cap * 2 : 64;
        g_kept = (kept_source *)mg_realloc(g_kept, sizeof(*g_kept) * cap);
        memset(g_kept + g_kept_cap, 0, sizeof(*g_kept) * (cap - g_kept_cap));
        g_kept_cap = cap;
    }
    g_kept[i].d = d;
    g_kept[i].image = image;
    g_kept[i].textures = textures;
    g_kept[i].texture = texture;
    g_kept[i].compressed = compressed;
    g_kept[i].deleted = false;
    mg_atomic_add(&g_nkept, 1);
    mg_lock_release(&g_kept_lock);
    if (compressed)
        mg_note_once("egl: an EGL image of a block-compressed texture, which ANGLE cannot copy for the image: the texture is deleted once the image is");
    else
        mg_note_once("egl: an EGL image of a texture: the texture, deleted while the image lives, is kept for it and deleted once the image is, as "
                     "Android's drivers keep it");
}

/* A context kept for its textures' images ended now: put off while a thread has it current, as any destroyed context is. */
static void held_end(EGLDisplay d, EGLContext ctx)
{
    fn_destroy_context real = A(fn_destroy_context, "eglDestroyContext");
    if (doom(d, ctx, true)) return;
    if (real && real(d, ctx)) turn_forget(d);
}

/*
 * An image destroyed (or found gone): its entry let go of, and its texture, deleted by the app, left for a context of its
 * textures; and when it was the last image of those textures and a context of them was kept for it, that context ended.
 */
static void kept_image_gone(EGLDisplay d, void *image)
{
    EGLDisplay end_d = NULL;
    EGLContext end = NULL;
    u32 i, j;
    if (!g_nkept || !image) return;
    mg_lock_acquire(&g_kept_lock);
    for (i = 0; i < g_kept_cap; i++) {
        kept_source e = g_kept[i];
        bool other = false, more = false;
        if (e.image != image || e.d != d) continue;
        g_kept[i].image = NULL;
        mg_atomic_add(&g_nkept, -1);
        for (j = 0; j < g_kept_cap; j++) {
            if (!g_kept[j].image || g_kept[j].textures != e.textures) continue;
            more = true;
            if (g_kept[j].texture == e.texture) other = true;
        }
        /* (A kept context's textures go with it: none of them waits for a context of theirs.) */
        if (e.deleted && !other && !held_has(e.textures)) {
            if ((u32)g_nkept_later == g_kept_later_cap) {
                g_kept_later_cap = g_kept_later_cap ? g_kept_later_cap * 2 : 64;
                g_kept_later = (kept_later *)mg_realloc(g_kept_later, sizeof(*g_kept_later) * g_kept_later_cap);
            }
            g_kept_later[g_nkept_later].textures = e.textures;
            g_kept_later[g_nkept_later].texture = e.texture;
            mg_atomic_add(&g_nkept_later, 1);
        }
        for (j = 0; !more && !end && j < (u32)g_nheld; j++)
            if (g_held[j].textures == e.textures) {
                end_d = g_held[j].d;
                end = g_held[j].ctx;
                g_held[j] = g_held[g_nheld - 1];
                mg_atomic_add(&g_nheld, -1);
            }
    }
    mg_lock_release(&g_kept_lock);
    if (end) held_end(end_d, end);
}

/* With a context current here, in its turn: the textures of its textures whose images are gone, deleted by ANGLE now. */
static void kept_sweep(void)
{
    typedef void (*fn_delete)(i32, const u32 *);
    fn_delete del;
    u32 some[16], *names = some, textures;
    i32 i, n = 0;
    if (!g_nkept_later || !(textures = live_textures(t_turn.ctx))) return;
    mg_lock_acquire(&g_kept_lock);
    if (g_nkept_later > (i32)MG_COUNT(some)) names = (u32 *)mg_alloc(sizeof(u32) * (size_t)g_nkept_later);
    for (i = 0; i < g_nkept_later;) {
        if (g_kept_later[i].textures == textures) {
            names[n++] = g_kept_later[i].texture;
            g_kept_later[i] = g_kept_later[g_nkept_later - 1];
            mg_atomic_add(&g_nkept_later, -1);
        } else {
            i++;
        }
    }
    mg_lock_release(&g_kept_lock);
    del = A(fn_delete, "glDeleteTextures");
    if (n && del) del(n, names);
    if (names != some) free(names);
}

/*
 * A texture deleted by the app, kept for its image: unbound from every unit of the context current here, and taken off its
 * draw framebuffer's attachments, as deleting it would.
 */
static void kept_unbind(u32 texture)
{
    enum {
        TEXTURE_2D = 0x0DE1, TEXTURE_BINDING_2D = 0x8069, ACTIVE_TEXTURE = 0x84E0, TEXTURE0 = 0x84C0, MAX_COMBINED_UNITS = 0x8B4D,
        FRAMEBUFFER = 0x8D40, FRAMEBUFFER_BINDING = 0x8CA6, COLOR_ATTACHMENT0 = 0x8CE0, DEPTH_ATTACHMENT = 0x8D00,
        STENCIL_ATTACHMENT = 0x8D20, ATTACHMENT_TYPE = 0x8CD0, ATTACHMENT_NAME = 0x8CD1, TEXTURE = 0x1702
    };
    static const u32 attachments[] = { COLOR_ATTACHMENT0, DEPTH_ATTACHMENT, STENCIL_ATTACHMENT };
    typedef void (*fn_bind)(u32, u32);
    typedef void (*fn_active)(u32);
    typedef void (*fn_attachment)(u32, u32, u32, i32 *);
    typedef void (*fn_fbo_texture)(u32, u32, u32, u32, i32);
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_bind bind = A(fn_bind, "glBindTexture");
    fn_active active = A(fn_active, "glActiveTexture");
    fn_attachment attachment = A(fn_attachment, "glGetFramebufferAttachmentParameteriv");
    fn_fbo_texture fbo_texture = A(fn_fbo_texture, "glFramebufferTexture2D");
    int units = 0, was = TEXTURE0, bound, u, fb = 0;
    size_t a;
    if (!get || !bind || !active) return;
    get(MAX_COMBINED_UNITS, &units);
    get(ACTIVE_TEXTURE, &was);
    for (u = 0; u < units && u < 96; u++) {
        bound = 0;
        active(TEXTURE0 + (u32)u);
        get(TEXTURE_BINDING_2D, &bound);
        if ((u32)bound == texture) bind(TEXTURE_2D, 0);
    }
    active((u32)was);
    /* (A framebuffer of the app's own: the default one has no such attachments to ask of.) */
    get(FRAMEBUFFER_BINDING, &fb);
    for (a = 0; fb && attachment && fbo_texture && a < MG_COUNT(attachments); a++) {
        i32 type = 0, name = 0;
        attachment(FRAMEBUFFER, attachments[a], ATTACHMENT_TYPE, &type);
        if (type != TEXTURE) continue;
        attachment(FRAMEBUFFER, attachments[a], ATTACHMENT_NAME, &name);
        if ((u32)name == texture) fbo_texture(FRAMEBUFFER, attachments[a], TEXTURE_2D, 0, 0);
    }
}

/*
 * A context destroyed, `textures` its textures (live_textures), not current here: when no live context has those textures any
 * more, ANGLE deletes them with it, and those left for a context of theirs need none now. While an image of one of them
 * lives the context is kept instead, to be destroyed with the last such image (above): true then.
 */
static bool kept_context_ends(EGLDisplay d, EGLContext ctx, u32 textures)
{
    u32 i;
    int left = 0;
    bool kept = false;
    if (!textures || (!g_nkept && !g_nkept_later)) return false;
    mg_lock_acquire(&g_live_lock);
    for (i = 0; i < MG_COUNT(g_live); i++)
        if (g_live[i].ctx && g_live[i].textures == textures) textures = 0;
    mg_lock_release(&g_live_lock);
    if (!textures) return false;
    mg_lock_acquire(&g_kept_lock);
    for (i = 0; i < (u32)g_nkept_later;) {
        if (g_kept_later[i].textures == textures) {
            g_kept_later[i] = g_kept_later[g_nkept_later - 1];
            mg_atomic_add(&g_nkept_later, -1);
        } else {
            i++;
        }
    }
    for (i = 0; i < g_kept_cap; i++)
        if (g_kept[i].image && g_kept[i].textures == textures) left++;
    if (left && g_nheld < (i32)MG_COUNT(g_held)) {
        g_held[g_nheld].d = d;
        g_held[g_nheld].ctx = ctx;
        g_held[g_nheld].textures = textures;
        mg_atomic_add(&g_nheld, 1);
        kept = true;
    }
    mg_lock_release(&g_kept_lock);
    if (kept)
        mg_note_once("egl: the last context of textures that EGL images are made of was destroyed before the images: kept, and destroyed with the "
                     "last of them");
    else if (left)
        mg_note_once("egl: the last context of textures that EGL images are made of was destroyed before the images, with %d such contexts kept "
                     "already: ANGLE deletes those textures with it", (int)MG_COUNT(g_held));
    return kept;
}

bool mg_egl_sources_kept(void) { return g_nkept || g_nkept_later; }

i32 mg_egl_sources_deleting(i32 n, const u32 *names, u32 *out)
{
    u32 textures = live_textures(t_turn.ctx), j;
    i32 i, m = 0;
    bool compressed = false;
    for (i = 0; i < n; i++) {
        bool keep = false;
        mg_lock_acquire(&g_kept_lock);
        for (j = 0; textures && names[i] && j < g_kept_cap; j++)
            if (g_kept[j].image && g_kept[j].textures == textures && g_kept[j].texture == names[i] && !g_kept[j].deleted) {
                g_kept[j].deleted = true;
                if (g_kept[j].compressed) compressed = true;
                keep = true;
            }
        mg_lock_release(&g_kept_lock);
        if (keep) kept_unbind(names[i]);
        else out[m++] = names[i];
    }
    if (compressed) mg_note_once("egl: a block-compressed texture that an EGL image is made of was deleted while the image lives: deleted once the image is destroyed");
    else if (m < n) mg_note_once("egl: a texture that an EGL image is made of was deleted while the image lives: deleted once the image is destroyed");
    kept_sweep();
    return m;
}

int mg_egl_sources_count(int *later)
{
    if (later) *later = g_nkept_later;
    return g_nkept;
}

int mg_egl_contexts_held(void) { return g_nheld; }

/* Whether an image is one of a block-compressed texture, of the display current here: made a target, refused. */
static bool kept_image(void *image)
{
    u32 i;
    bool found = false;
    if (!g_nkept || !image) return false;
    mg_lock_acquire(&g_kept_lock);
    for (i = 0; i < g_kept_cap; i++)
        if (g_kept[i].image == image && g_kept[i].d == t_turn.dpy && g_kept[i].compressed) found = true;
    mg_lock_release(&g_kept_lock);
    if (found) mg_note_once("egl: an EGL image of a block-compressed texture made a target: refused (GL_INVALID_VALUE), as ANGLE over Direct3D cannot draw from it");
    return found;
}

typedef void (*fn_image_target)(u32, void *);
typedef void (*fn_image_target_attribs)(u32, void *, const i32 *);
static fn_image_target h_image_target_2d, h_image_target_renderbuffer;
static fn_image_target_attribs h_image_target_storage;
static void w_image_target_2d(u32 target, void *image)
{
    if (h_image_target_2d) h_image_target_2d(target, kept_image(image) ? NULL : image);
}
static void w_image_target_renderbuffer(u32 target, void *image)
{
    if (h_image_target_renderbuffer) h_image_target_renderbuffer(target, kept_image(image) ? NULL : image);
}
static void w_image_target_storage(u32 target, void *image, const i32 *attribs)
{
    if (h_image_target_storage) h_image_target_storage(target, kept_image(image) ? NULL : image, attribs);
}

/* Another OpenGL ES given (mg_egl_set_provider, the tests): nothing of the last one's kept (its kept contexts are its own). */
static void kept_forget(void)
{
    mg_lock_acquire(&g_kept_lock);
    if (g_kept) memset(g_kept, 0, sizeof(*g_kept) * g_kept_cap);
    g_nkept = g_nkept_later = g_nheld = 0;
    h_image_target_2d = h_image_target_renderbuffer = NULL;
    h_image_target_storage = NULL;
    mg_lock_release(&g_kept_lock);
}

/* The functions of OpenGL ES that make a target of an EGL image: wrapped (above); `host` itself for any other. */
static void *image_target_wrap(const char *name, void *host)
{
    static const struct { const char *name; void *wrapper; void **host; } k[] = {
        { "glEGLImageTargetTexture2DOES", (void *)w_image_target_2d, (void **)&h_image_target_2d },
        { "glEGLImageTargetRenderbufferStorageOES", (void *)w_image_target_renderbuffer, (void **)&h_image_target_renderbuffer },
        { "glEGLImageTargetTexStorageEXT", (void *)w_image_target_storage, (void **)&h_image_target_storage },
    };
    size_t i;
    if (!host) return NULL;
    for (i = 0; i < MG_COUNT(k); i++)
        if (!strcmp(k[i].name, name)) {
            if (!*k[i].host) *k[i].host = host;
            return *k[i].host == host ? k[i].wrapper : host;
        }
    return host;
}

typedef EGLBoolean (*fn_destroy_image)(EGLDisplay, void *);

static EGLBoolean g_eglDestroyImageKHR(EGLDisplay d, void *image)
{
    fn_destroy_image real = A(fn_destroy_image, "eglDestroyImageKHR");
    EGLBoolean ok = real ? real(d, image) : 0;
    if (ok && g_nkept) {
        kept_image_gone(d, image);
        kept_sweep();
    }
    /* (An image of a hardware buffer lets go of the buffer once ANGLE has destroyed it: its texture may go now.) */
    if (ok) mg_ahb_let_go(buffer_image_take(d, image));
    return ok;
}

/*
 * An image of a texture ANGLE refused: said with what ANGLE looks at -- whether the name is a texture of the textures current
 * here, its level's size and format, and the images of textures kept -- the first ten, then the 100th, the 1000th...; the
 * error stays the app's to read. Chromium's WebView on the phone had its images of textures refused with EGL_BAD_PARAMETER
 * hundreds of times a second a minute after its start and drew nothing more, a page left white (issue #72), and the log
 * said nothing of which texture, or why.
 */
static volatile i32 g_texture_images_refused;
static void texture_image_refused(EGLContext ctx, u32 texture, const EGLint *attribs)
{
    enum { TEXTURE_2D = 0x0DE1, TEXTURE_BINDING_2D = 0x8069, TEXTURE_WIDTH = 0x1000, TEXTURE_HEIGHT = 0x1001, TEXTURE_INTERNAL_FORMAT = 0x1003 };
    typedef void (*fn_bind)(u32, u32);
    typedef void (*fn_level_param)(u32, i32, u32, i32 *);
    typedef u8 (*fn_is_texture)(u32);
    typedef EGLint (*fn_error)(void);
    fn_error err = A(fn_error, "eglGetError");
    fn_gl_get_string get_string = A(fn_gl_get_string, "glGetString");
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_bind bind = A(fn_bind, "glBindTexture");
    fn_level_param level_param = A(fn_level_param, "glGetTexLevelParameterivANGLE");
    fn_is_texture is_texture = A(fn_is_texture, "glIsTexture");
    const EGLint e = err ? err() : 0;
    const i32 n = mg_atomic_add(&g_texture_images_refused, 1) + 1;
    EGLint level = 0;
    int was = 0, width = -1, height = -1, format = -1, known = -1, later = 0;
    char detail[96] = "not queried";
    int kept;
    const char *here = "not current here";
    /* (Read from ANGLE, where reading clears it: the app's to read again.) */
    if (e && e != EGL_SUCCESS) g_error = e;
    if (n > 10 && n != 100 && n != 1000 && n != 10000 && n % 100000) return;
    for (; attribs && attribs[0] != EGL_NONE; attribs += 2)
        if (attribs[0] == EGL_GL_TEXTURE_LEVEL_KHR) level = attribs[1];
    if (ctx && live_textures(ctx) && live_textures(ctx) == live_textures(t_turn.ctx)) {
        const char *ext = get_string ? (const char *)get_string(GL_EXTENSIONS) : NULL;
        here = "current here";
        if (is_texture) known = is_texture(texture) ? 1 : 0;
        /* (Bound for a moment only where it is a texture already: binding a name that is none would make it one.) */
        if (known == 1 && get && bind && level_param && has_ext(ext, "GL_ANGLE_get_tex_level_parameter")) {
            get(TEXTURE_BINDING_2D, &was);
            bind(TEXTURE_2D, texture);
            level_param(TEXTURE_2D, level, TEXTURE_WIDTH, &width);
            level_param(TEXTURE_2D, level, TEXTURE_HEIGHT, &height);
            level_param(TEXTURE_2D, level, TEXTURE_INTERNAL_FORMAT, &format);
            bind(TEXTURE_2D, (u32)was);
            if (width >= 0 && height >= 0 && format != -1)
                snprintf(detail, sizeof(detail), "%dx%d of format 0x%x", width, height, (unsigned)format);
        }
    }
    kept = mg_egl_sources_count(&later);
    mg_warn("egl: an EGL image of texture %u level %d was refused (EGL error 0x%x), %d times now: the textures %s, the name %s, the level %s"
            "; %d images of textures live, %d deleted textures waiting for theirs to go",
            (unsigned)texture, (int)level, (unsigned)e, (int)n, here, known < 0 ? "not asked" : known ? "a texture" : "NOT a texture", detail,
            kept, later);
}

static void *g_eglCreateImageKHR(EGLDisplay d, EGLContext ctx, EGLenum target, void *buffer, const EGLint *attribs)
{
    fn_create_image real = A(fn_create_image, "eglCreateImageKHR");
    void *image;
    if (target == EGL_NATIVE_BUFFER_ANDROID) {
        mg_ahb *b = mg_ahb_of_client_buffer(buffer);
        if (!ours(d)) {
            g_error = EGL_BAD_DISPLAY;
            return NULL;
        }
        if (!b) {
            g_error = EGL_BAD_PARAMETER;
            return NULL;
        }
        image = mg_egl_ahb_image(b, d);
        if (!image) g_error = EGL_BAD_ALLOC;
        else buffer_image_add(d, image, b);
        return image;
    }
    if (real && target == EGL_GL_TEXTURE_2D_KHR && ctx && t_turn.ctx && d && d == t_turn.dpy)
        mg_gltex_prepare_image(live_textures(ctx), (u32)(mg_addr)buffer);
    image = real ? real(d, ctx, target, buffer, attribs) : NULL;
    if (image && target == EGL_GL_TEXTURE_2D_KHR) kept_image_made(d, ctx, (u32)(mg_addr)buffer, attribs, image);
    if (!image && target == EGL_GL_TEXTURE_2D_KHR) texture_image_refused(ctx, (u32)(mg_addr)buffer, attribs);
    return image;
}

/* ------------------------------------------------------------- fence syncs
 *
 * EGL_KHR_fence_sync, EGL_KHR_wait_sync and EGL_ANDROID_native_fence_sync, which ANGLE over Direct3D 11 does not have.
 * The ANGLE inside Chromium's WebView makes fences of both kinds through the system's EGL once a page's canvas is in a
 * hardware buffer (Chromium ends each access to one with a native fence), and called through nothing when none were
 * named. Here every context of a display puts its commands on that display's one Direct3D 11 device in the order they
 * come (the WebView's display has a device of its own, and Chromium's fences are its own), so a fence needs nothing for
 * the graphics processor to wait on: making one flushes the current context's commands, and the CPU's wait for it
 * (eglClientWaitSyncKHR, or asking its status) is glFinish on the context current then -- which, on that one device,
 * waits for everything put there before. A wait of the graphics processor (eglWaitSyncKHR) is nothing.
 * A native fence's file descriptor given to make one is closed, its fence taken as signalled. One given out
 * (eglDupNativeFenceFDANDROID) is a sync file, as Android's kernel makes one, signalled already: by the same reasoning there
 * is nothing left on the graphics processor that whoever waits on it could see unfinished. It is readable at once (poll,
 * sync_wait); SYNC_IOC_FILE_INFO says it signalled, with one fence and the time its EGL fence was made; SYNC_IOC_MERGE of it
 * and another makes a third; the old interface's ioctls are not there (ENOTTY), as on a kernel since 4.9, and libsync goes
 * to the new one. Until 0.1.0.792 none was given out (EGL_NO_NATIVE_FENCE_FD_ANDROID) while the extension was named, and
 * Chrome 158, which ends each access to a hardware buffer and each frame it hands its SurfaceControl with a native fence,
 * said "eglDupNativeFenceFDANDROID duplication failure" and "Gpu fence handle is null" 1242 times in two minutes. Not naming
 * the extension would not have spared that: Chrome's SurfaceControl needs no more than the platform's say-so, and asks
 * for a native fence all the same; and Android's EGL has it on every device that has SurfaceControl. Other kinds of sync
 * (EGL_KHR_reusable_sync) are ANGLE's.
 */
#define EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR 0x30F0
#define EGL_SYNC_STATUS_KHR 0x30F1
#define EGL_SIGNALED_KHR 0x30F2
#if MG_MOBILE_GRAPHICS
#define EGL_CONDITION_SATISFIED_KHR 0x30F6
#define EGL_SYNC_TYPE_KHR 0x30F7
#define EGL_SYNC_CONDITION_KHR 0x30F8
#define EGL_SYNC_FENCE_KHR 0x30F9
#else
#define EGL_SYNC_TYPE_KHR 0x30F7
#define EGL_SYNC_CONDITION_KHR 0x30F8
#endif
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#define EGL_SYNC_NATIVE_FENCE_SIGNALED_ANDROID 0x3146
#define EGL_NO_NATIVE_FENCE_FD_ANDROID (-1)

typedef struct fence {
    struct fence *next;
    EGLenum type;
    u64 made_ns;                       /* when it was made (CLOCK_MONOTONIC): when its sync files say it signalled */
} fence;

typedef EGLint (*fn_client_wait_sync)(EGLDisplay, void *, EGLint, u64);
typedef EGLBoolean (*fn_get_sync_attrib)(EGLDisplay, void *, EGLint, EGLint *);
typedef EGLint (*fn_wait_sync)(EGLDisplay, void *, EGLint);
typedef EGLContext (*fn_current_context)(void);

static mg_lock g_fence_lock = MG_LOCK_INIT;
static fence *g_fences;

static bool is_fence(void *sync)
{
    fence *f;
    mg_lock_acquire(&g_fence_lock);
    for (f = g_fences; f && (void *)f != sync; f = f->next) { }
    mg_lock_release(&g_fence_lock);
    return f != NULL;
}

/* glFlush or glFinish on the context current on this thread, if there is one. */
static void fence_gl(const char *name)
{
    fn_current_context current = A(fn_current_context, "eglGetCurrentContext");
    fn_gl_void gl = A(fn_gl_void, name);
    if (current && current() && gl) gl();
}

/*
 * Whether the host's EGL has fences of its own (EGL_KHR_fence_sync: Mesa's has, ANGLE's as gecko-w10m builds it has not).
 * Then a fence is its: waited for, it waits for the commands before it alone. Ours stands in where there are none, and a
 * wait on it is a glFinish -- every command of the context, the frame just drawn with them: the window ring's swap
 * (mg_java_gl.c) waiting for the frame before through it waited for its own, some 13 ms a frame of Asphalt 9's race.
 */
static bool host_fences(EGLDisplay d)
{
    static int has = -1;
    if (has < 0) {
        typedef const char *(*fn_query_string)(EGLDisplay, EGLint);
        fn_query_string query = A(fn_query_string, "eglQueryString");
        const char *ext = query ? query(d, 0x3055 /* EGL_EXTENSIONS */) : NULL;
        has = ext && strstr(ext, "EGL_KHR_fence_sync") && A(fn_create_sync, "eglCreateSyncKHR") ? 1 : 0;
        mg_info("egl: %s", has ? "the host's EGL has fences of its own (EGL_KHR_fence_sync): an app's are its"
                               : "the host's EGL has no fences: an app's stand in, a wait on one finishing every command");
    }
    return has == 1;
}

static void *g_eglCreateSyncKHR(EGLDisplay d, EGLenum type, const EGLint *attribs)
{
    fn_create_sync real = A(fn_create_sync, "eglCreateSyncKHR");
    fence *f;
    int i;
    if (type != EGL_SYNC_FENCE_KHR && type != EGL_SYNC_NATIVE_FENCE_ANDROID) return real ? real(d, type, attribs) : NULL;
    if (type == EGL_SYNC_FENCE_KHR && ours(d) && host_fences(d)) return real(d, type, attribs);
    if (!ours(d)) {
        g_error = EGL_BAD_DISPLAY;
        return NULL;
    }
    for (i = 0; attribs && attribs[i] != EGL_NONE; i += 2) {
        if (type == EGL_SYNC_NATIVE_FENCE_ANDROID && attribs[i] == EGL_SYNC_NATIVE_FENCE_FD_ANDROID) {
            /* A fence of someone else's to stand for: taken as signalled, and its descriptor is EGL's to close. */
            if (attribs[i + 1] >= 0) mg_fd_close(attribs[i + 1]);
            continue;
        }
        g_error = EGL_BAD_ATTRIBUTE;
        return NULL;
    }
    fence_gl("glFlush");
    f = (fence *)mg_alloc(sizeof(*f));
    f->type = type;
    f->made_ns = mg_time_monotonic_ns();
    mg_lock_acquire(&g_fence_lock);
    f->next = g_fences;
    g_fences = f;
    mg_lock_release(&g_fence_lock);
    return f;
}

static EGLBoolean g_eglDestroySyncKHR(EGLDisplay d, void *sync)
{
    fn_destroy_sync real = A(fn_destroy_sync, "eglDestroySyncKHR");
    fence **at;
    mg_lock_acquire(&g_fence_lock);
    for (at = &g_fences; *at && (void *)*at != sync; at = &(*at)->next) { }
    if (*at) {
        fence *f = *at;
        *at = f->next;
        mg_lock_release(&g_fence_lock);
        free(f);
        return 1;
    }
    mg_lock_release(&g_fence_lock);
    return real ? real(d, sync) : 0;
}

static EGLint g_eglClientWaitSyncKHR(EGLDisplay d, void *sync, EGLint flags, u64 timeout)
{
    fn_client_wait_sync real = A(fn_client_wait_sync, "eglClientWaitSyncKHR");
    if (!is_fence(sync)) return real ? real(d, sync, flags, timeout) : 0;
    fence_gl("glFinish");
    return EGL_CONDITION_SATISFIED_KHR;
}

static EGLBoolean g_eglGetSyncAttribKHR(EGLDisplay d, void *sync, EGLint attribute, EGLint *value)
{
    fn_get_sync_attrib real = A(fn_get_sync_attrib, "eglGetSyncAttribKHR");
    fence *f;
    EGLenum type = 0;
    mg_lock_acquire(&g_fence_lock);
    for (f = g_fences; f && (void *)f != sync; f = f->next) { }
    if (f) type = f->type;
    mg_lock_release(&g_fence_lock);
    if (!f) return real ? real(d, sync, attribute, value) : 0;
    if (!value) {
        g_error = EGL_BAD_PARAMETER;
        return 0;
    }
    switch (attribute) {
    case EGL_SYNC_TYPE_KHR: *value = (EGLint)type; return 1;
    case EGL_SYNC_STATUS_KHR: fence_gl("glFinish"); *value = EGL_SIGNALED_KHR; return 1;
    case EGL_SYNC_CONDITION_KHR:
        *value = type == EGL_SYNC_NATIVE_FENCE_ANDROID ? EGL_SYNC_NATIVE_FENCE_SIGNALED_ANDROID : EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR;
        return 1;
    default: g_error = EGL_BAD_ATTRIBUTE; return 0;
    }
}

static EGLint g_eglWaitSyncKHR(EGLDisplay d, void *sync, EGLint flags)
{
    fn_wait_sync real = A(fn_wait_sync, "eglWaitSyncKHR");
    if (!is_fence(sync)) return real ? real(d, sync, flags) : 0;
    return 1;
}

/*
 * A sync file signalled at `signalled_ns` (above): Linux's struct sync_file_info (56 bytes) and sync_fence_info (80), and
 * the ioctls of <linux/sync_file.h>.
 */
#define SYNC_IOC_MERGE 0xC0303E03u
#define SYNC_IOC_FILE_INFO 0xC0383E04u
#define G_O_CLOEXEC 0x80000

typedef struct sync_file {
    u64 signalled_ns;
} sync_file;

typedef struct g_sync_file_info {
    char name[32];
    i32 status;
    u32 flags, num_fences, pad;
    u64 sync_fence_info;
} g_sync_file_info;

typedef struct g_sync_fence_info {
    char obj_name[32], driver_name[32];
    i32 status;
    u32 flags;
    u64 timestamp_ns;
} g_sync_fence_info;

typedef struct g_sync_merge_data {
    char name[32];
    i32 fd2, fence;
    u32 flags, pad;
} g_sync_merge_data;

static int sync_file_make(u64 signalled_ns);

static int sync_file_poll(void *obj, int events)
{
    (void)obj;
    return events & MG_POLLIN;
}

static void sync_file_close(void *obj) { free(obj); }

static int sync_file_ioctl(void *obj, unsigned request, void *arg);
static const mg_fd_ops k_sync_file_ops = { NULL, NULL, sync_file_poll, NULL, NULL, sync_file_close, sync_file_ioctl, 0, false };

static int sync_file_ioctl(void *obj, unsigned request, void *arg)
{
    const sync_file *f = (const sync_file *)obj;
    if (request == SYNC_IOC_FILE_INFO) {
        g_sync_file_info *info = (g_sync_file_info *)arg;
        if (!info) {
            mg_set_errno(GE_FAULT);
            return -1;
        }
        if (info->flags || info->pad) {
            mg_set_errno(GE_INVAL);
            return -1;
        }
        /* (Asked with no room for the fences, it says how many there are; with room for fewer than there are, EINVAL.) */
        if (info->num_fences) {
            g_sync_fence_info *fi = (g_sync_fence_info *)(mg_addr)info->sync_fence_info;
            if (!fi) {
                mg_set_errno(GE_FAULT);
                return -1;
            }
            memset(fi, 0, sizeof(*fi));
            strcpy(fi->obj_name, "megler");
            strcpy(fi->driver_name, "megler_egl");
            fi->status = 1;
            fi->timestamp_ns = f->signalled_ns;
        }
        memset(info->name, 0, sizeof(info->name));
        strcpy(info->name, "egl_native_fence");
        info->status = 1;
        info->num_fences = 1;
        return 0;
    }
    if (request == SYNC_IOC_MERGE) {
        g_sync_merge_data *m = (g_sync_merge_data *)arg;
        const sync_file *other;
        int fd;
        if (!m) {
            mg_set_errno(GE_FAULT);
            return -1;
        }
        other = (const sync_file *)mg_fd_ext(m->fd2, &k_sync_file_ops);
        if (m->flags || m->pad || !other) {
            mg_set_errno(GE_INVAL);
            return -1;
        }
        fd = sync_file_make(other->signalled_ns > f->signalled_ns ? other->signalled_ns : f->signalled_ns);
        if (fd < 0) return -1;
        m->fence = fd;
        return 0;
    }
    mg_set_errno(GE_NOTTY);
    return -1;
}

static int sync_file_make(u64 signalled_ns)
{
    sync_file *f = (sync_file *)mg_alloc(sizeof(*f));
    int fd;
    f->signalled_ns = signalled_ns;
    fd = mg_fd_register_with(&k_sync_file_ops, f, G_O_CLOEXEC);
    if (fd < 0) free(f);
    return fd;
}

static EGLint g_eglDupNativeFenceFDANDROID(EGLDisplay d, void *sync)
{
    fence *f;
    EGLenum type = 0;
    u64 made = 0;
    int fd;
    (void)d;
    mg_lock_acquire(&g_fence_lock);
    for (f = g_fences; f && (void *)f != sync; f = f->next) { }
    if (f) {
        type = f->type;
        made = f->made_ns;
    }
    mg_lock_release(&g_fence_lock);
    /* (Only a native fence has a file descriptor to give, EGL_ANDROID_native_fence_sync says.) */
    if (!f || type != EGL_SYNC_NATIVE_FENCE_ANDROID) {
        g_error = EGL_BAD_PARAMETER;
        return EGL_NO_NATIVE_FENCE_FD_ANDROID;
    }
    fd = sync_file_make(made);
    if (fd < 0) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) < 3) mg_warn("egl: no descriptor left for a native fence's sync file");
        g_error = EGL_BAD_ALLOC;
        return EGL_NO_NATIVE_FENCE_FD_ANDROID;
    }
    return fd;
}


/* ----------------------------------------------- GLES functions with floats
 *
 * 32-bit ARM's (Android's softfp): one adapter per function: it receives each
 * float as the 32 bits the guest put in an integer register and calls ANGLE
 * with real floats. The letters name the parameters in order -- i for anything
 * integer-sized, f for a float. Elsewhere the guest passes floats as floats,
 * as the core does (on x86_64 and x86 every function has an adapter of
 * mg_gl_adapters.c's for the calling convention, floats among the rest).
 */
#if MG_GUEST_SOFTFP
#define AD_f(n) static void (*h_##n)(float); static void w_##n(u32 a) { h_##n(mg_f(a)); }
#define AD_ff(n) static void (*h_##n)(float, float); static void w_##n(u32 a, u32 b) { h_##n(mg_f(a), mg_f(b)); }
#define AD_fff(n) static void (*h_##n)(float, float, float); static void w_##n(u32 a, u32 b, u32 c) { h_##n(mg_f(a), mg_f(b), mg_f(c)); }
#define AD_ffff(n) static void (*h_##n)(float, float, float, float); static void w_##n(u32 a, u32 b, u32 c, u32 d) { h_##n(mg_f(a), mg_f(b), mg_f(c), mg_f(d)); }
#define AD_fffff(n) static void (*h_##n)(float, float, float, float, float); static void w_##n(u32 a, u32 b, u32 c, u32 d, u32 e) { h_##n(mg_f(a), mg_f(b), mg_f(c), mg_f(d), mg_f(e)); }
#define AD_ffffff(n) static void (*h_##n)(float, float, float, float, float, float); static void w_##n(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f) { h_##n(mg_f(a), mg_f(b), mg_f(c), mg_f(d), mg_f(e), mg_f(f)); }
#define AD_fi(n) static void (*h_##n)(float, int); static void w_##n(u32 a, int b) { h_##n(mg_f(a), b); }
#define AD_if(n) static void (*h_##n)(int, float); static void w_##n(int a, u32 b) { h_##n(a, mg_f(b)); }
#define AD_iff(n) static void (*h_##n)(int, float, float); static void w_##n(int a, u32 b, u32 c) { h_##n(a, mg_f(b), mg_f(c)); }
#define AD_ifff(n) static void (*h_##n)(int, float, float, float); static void w_##n(int a, u32 b, u32 c, u32 d) { h_##n(a, mg_f(b), mg_f(c), mg_f(d)); }
#define AD_iffff(n) static void (*h_##n)(int, float, float, float, float); static void w_##n(int a, u32 b, u32 c, u32 d, u32 e) { h_##n(a, mg_f(b), mg_f(c), mg_f(d), mg_f(e)); }
#define AD_iif(n) static void (*h_##n)(int, int, float); static void w_##n(int a, int b, u32 c) { h_##n(a, b, mg_f(c)); }
#define AD_iiff(n) static void (*h_##n)(int, int, float, float); static void w_##n(int a, int b, u32 c, u32 d) { h_##n(a, b, mg_f(c), mg_f(d)); }
#define AD_iifff(n) static void (*h_##n)(int, int, float, float, float); static void w_##n(int a, int b, u32 c, u32 d, u32 e) { h_##n(a, b, mg_f(c), mg_f(d), mg_f(e)); }
#define AD_iiffff(n) static void (*h_##n)(int, int, float, float, float, float); static void w_##n(int a, int b, u32 c, u32 d, u32 e, u32 f) { h_##n(a, b, mg_f(c), mg_f(d), mg_f(e), mg_f(f)); }
#define AD_iifi(n) static void (*h_##n)(int, int, float, int); static void w_##n(int a, int b, u32 c, int d) { h_##n(a, b, mg_f(c), d); }

#define GL_FLOAT_FUNCTIONS(X)                                                                                                    \
    X(ffff, glBlendColor) X(ffff, glClearColor) X(f, glClearDepthf) X(ff, glDepthRangef) X(f, glLineWidth) X(ff, glPolygonOffset) \
    X(fi, glSampleCoverage) X(iif, glTexParameterf) X(if, glUniform1f) X(iff, glUniform2f) X(ifff, glUniform3f)                    \
    X(iffff, glUniform4f) X(if, glVertexAttrib1f) X(iff, glVertexAttrib2f) X(ifff, glVertexAttrib3f) X(iffff, glVertexAttrib4f)    \
    X(iifi, glClearBufferfi) X(iif, glSamplerParameterf) X(iif, glProgramUniform1f) X(iiff, glProgramUniform2f)                    \
    X(iifff, glProgramUniform3f) X(iiffff, glProgramUniform4f) X(f, glMinSampleShading)                                            \
    X(if, glAlphaFunc) X(ffff, glColor4f) X(if, glFogf) X(ffffff, glFrustumf) X(if, glLightModelf) X(iif, glLightf)                 \
    X(iif, glMaterialf) X(iffff, glMultiTexCoord4f) X(fff, glNormal3f) X(ffffff, glOrthof) X(if, glPointParameterf)                \
    X(f, glPointSize) X(ffff, glRotatef) X(fff, glScalef) X(iif, glTexEnvf) X(fff, glTranslatef) X(fffff, glDrawTexfOES)            \
    X(iif, glTexGenfOES) X(f, glClearDepthfOES) X(ff, glDepthRangefOES) X(ffffff, glFrustumfOES) X(ffffff, glOrthofOES)

#define X(kind, name) AD_##kind(name)
GL_FLOAT_FUNCTIONS(X)
#undef X

typedef struct adapter {
    const char *name;
    void *wrapper;
    void **host;
} adapter;

#define X(kind, name) { #name, (void *)w_##name, (void **)&h_##name },
static const adapter g_adapters[] = { GL_FLOAT_FUNCTIONS(X) };
#undef X
#endif

/*
 * The app's own EGL calls, each of which leaves its thread's error as it ends (EGL 1.4, 3.1: eglGetError says "the error
 * of the last called EGL function in the current thread"; a call that succeeds leaves EGL_SUCCESS). An error this layer
 * took from ANGLE as it refused a call (refused, context_refused: reading it is what clears it in ANGLE) or made itself
 * was the app's until it next asked, however many calls later: Unity 6 asks for an OpenGL ES 3.2 context, is refused
 * (EGL_BAD_MATCH: this display makes 3.0), asks for 3.0 and gets it, and later asks eglGetError after an eglGetConfigAttrib
 * that answered -- and logged that call refused, "[EGL] eglGetConfigAttrib(): EGL_BAD_MATCH", twice (Muv-Luv Girls Garden
 * X on the Lumia 950 XL). So each of these entries starts its call with EGL_SUCCESS, and an error of the call's own is the
 * app's until its next one, as on Android. The layer's own calls of the g_ functions leave the error to the caller.
 * (eglGetDisplay, which looks at whose code called it, starts its own; eglGetError and eglGetProcAddress are no calls that
 * change it.)
 */
#define FRESH(ret, name, params, args)  \
    static ret e_##name params            \
    {                                     \
        g_error = EGL_SUCCESS;            \
        return g_##name args;             \
    }
FRESH(EGLBoolean, eglInitialize, (EGLDisplay d, EGLint *major, EGLint *minor), (d, major, minor))
/* (And EGL_VENDOR as Android's EGL says it on every device, "Android", for everyone's code but Chromium's: mg_gpuname.c.) */
static const char *e_eglQueryString(EGLDisplay d, EGLint name)
{
    const void *pc = CALLER();
    const char *s;
    g_error = EGL_SUCCESS;
    s = g_eglQueryString(d, name);
    return name == EGL_VENDOR && s && ours(d) && gpu_named_for(guest_return(pc)) ? mg_gpu_told_egl_vendor(s) : s;
}
FRESH(void *, eglGetNativeClientBufferANDROID, (const void *buffer), (buffer))
FRESH(void *, eglCreateImageKHR, (EGLDisplay d, EGLContext ctx, EGLenum target, void *buffer, const EGLint *attribs), (d, ctx, target, buffer, attribs))
FRESH(EGLBoolean, eglDestroyImageKHR, (EGLDisplay d, void *image), (d, image))
FRESH(void *, eglCreateSyncKHR, (EGLDisplay d, EGLenum type, const EGLint *attribs), (d, type, attribs))
FRESH(EGLBoolean, eglDestroySyncKHR, (EGLDisplay d, void *sync), (d, sync))
FRESH(EGLint, eglClientWaitSyncKHR, (EGLDisplay d, void *sync, EGLint flags, u64 timeout), (d, sync, flags, timeout))
FRESH(EGLBoolean, eglGetSyncAttribKHR, (EGLDisplay d, void *sync, EGLint attribute, EGLint *value), (d, sync, attribute, value))
FRESH(EGLint, eglWaitSyncKHR, (EGLDisplay d, void *sync, EGLint flags), (d, sync, flags))
FRESH(EGLint, eglDupNativeFenceFDANDROID, (EGLDisplay d, void *sync), (d, sync))
FRESH(EGLBoolean, eglTerminate, (EGLDisplay d), (d))
FRESH(EGLBoolean, eglChooseConfig, (EGLDisplay d, const EGLint *attribs, EGLConfig *configs, EGLint size, EGLint *num), (d, attribs, configs, size, num))
FRESH(EGLBoolean, eglGetConfigAttrib, (EGLDisplay d, EGLConfig c, EGLint attrib, EGLint *value), (d, c, attrib, value))
FRESH(EGLSurface, eglCreateWindowSurface, (EGLDisplay d, EGLConfig config, mg_nwindow *window, const EGLint *attribs), (d, config, window, attribs))
FRESH(EGLSurface, eglCreatePbufferSurface, (EGLDisplay d, EGLConfig config, const EGLint *attribs), (d, config, attribs))
FRESH(EGLContext, eglCreateContext, (EGLDisplay d, EGLConfig config, EGLContext share, const EGLint *attribs), (d, config, share, attribs))
FRESH(EGLBoolean, eglDestroySurface, (EGLDisplay d, EGLSurface handle), (d, handle))
FRESH(EGLBoolean, eglDestroyContext, (EGLDisplay d, EGLContext ctx), (d, ctx))
FRESH(EGLBoolean, eglQuerySurface, (EGLDisplay d, EGLSurface handle, EGLint attrib, EGLint *value), (d, handle, attrib, value))
FRESH(EGLBoolean, eglSwapBuffers, (EGLDisplay d, EGLSurface handle), (d, handle))
FRESH(EGLBoolean, eglMakeCurrent, (EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext ctx), (d, draw, read, ctx))
FRESH(EGLSurface, eglGetCurrentSurface, (EGLint which), (which))
FRESH(EGLBoolean, eglSurfaceAttrib, (EGLDisplay d, EGLSurface handle, EGLint attrib, EGLint value), (d, handle, attrib, value))
FRESH(EGLBoolean, eglSwapInterval, (EGLDisplay d, EGLint interval), (d, interval))
FRESH(EGLBoolean, eglQueryContext, (EGLDisplay d, EGLContext ctx, EGLint attrib, EGLint *value), (d, ctx, attrib, value))
#undef FRESH

static const mg_sym g_egl_overrides[] = {
    MG_WRAP("eglGetError", g_eglGetError),
    MG_WRAP("eglGetDisplay", g_eglGetDisplay),
    MG_WRAP("eglInitialize", e_eglInitialize),
    MG_WRAP("eglQueryString", e_eglQueryString),
    MG_WRAP("eglGetNativeClientBufferANDROID", e_eglGetNativeClientBufferANDROID),
    MG_WRAP("eglCreateImageKHR", e_eglCreateImageKHR),
    MG_WRAP("eglDestroyImageKHR", e_eglDestroyImageKHR),
    MG_WRAP("eglCreateSyncKHR", e_eglCreateSyncKHR),
    MG_WRAP("eglDestroySyncKHR", e_eglDestroySyncKHR),
    MG_WRAP("eglClientWaitSyncKHR", e_eglClientWaitSyncKHR),
    MG_WRAP("eglGetSyncAttribKHR", e_eglGetSyncAttribKHR),
    MG_WRAP("eglWaitSyncKHR", e_eglWaitSyncKHR),
    MG_WRAP("eglDupNativeFenceFDANDROID", e_eglDupNativeFenceFDANDROID),
    MG_WRAP("eglTerminate", e_eglTerminate),
    MG_WRAP("eglChooseConfig", e_eglChooseConfig),
    MG_WRAP("eglGetConfigAttrib", e_eglGetConfigAttrib),
    MG_WRAP("eglCreateWindowSurface", e_eglCreateWindowSurface),
    MG_WRAP("eglCreatePbufferSurface", e_eglCreatePbufferSurface),
    MG_WRAP("eglCreateContext", e_eglCreateContext),
    MG_WRAP("eglDestroySurface", e_eglDestroySurface),
    MG_WRAP("eglDestroyContext", e_eglDestroyContext),
    MG_WRAP("eglQuerySurface", e_eglQuerySurface),
    MG_WRAP("eglSwapBuffers", e_eglSwapBuffers),
    MG_WRAP("eglMakeCurrent", e_eglMakeCurrent),
    MG_WRAP("eglGetCurrentSurface", e_eglGetCurrentSurface),
    MG_WRAP("eglSurfaceAttrib", e_eglSurfaceAttrib),
    MG_WRAP("eglSwapInterval", e_eglSwapInterval),
    MG_WRAP("eglQueryContext", e_eglQueryContext),
    MG_WRAP("eglGetProcAddress", g_eglGetProcAddress),
    MG_END
};

bool mg_egl_is_gl_name(const char *name)
{
    return (name[0] == 'g' && name[1] == 'l' && name[2] >= 'A' && name[2] <= 'Z') || (name[0] == 'e' && name[1] == 'g' && name[2] == 'l' && name[3] >= 'A' && name[3] <= 'Z');
}

/*
 * OpenGL ES 3.2's functions where ANGLE's context is of 3.0 or 3.1 (ANGLE over Direct3D 11 makes no 3.2): ANGLE has an
 * entry point for each under its core name, and refuses every call of it with GL_INVALID_OPERATION ("OpenGL ES 3.2
 * required") -- the draw not done -- while the same function under its extension's name works wherever the extension is
 * named. An app that finds GL_EXT_draw_elements_base_vertex named and asks eglGetProcAddress for glDrawElementsBaseVertex
 * gets a function that works on Android's drivers. So it is given the extension's: World of Tanks Blitz draws its
 * landscape's patches with glDrawElementsInstancedBaseVertex (its loader asks for 3.2's names alone), and on ANGLE every
 * one was refused -- the ground black, with the sky showing between its other draws (HP Elite x3, 0.1.0.836 to 840).
 * Not on Mesa, whose names of either kind are one function.
 */
static const struct {
    const char *core, *alias;
} k_es32_aliases[] = {
    { "glDrawElementsBaseVertex", "glDrawElementsBaseVertexEXT" },
    { "glDrawRangeElementsBaseVertex", "glDrawRangeElementsBaseVertexEXT" },
    { "glDrawElementsInstancedBaseVertex", "glDrawElementsInstancedBaseVertexEXT" },
    { "glMultiDrawElementsBaseVertex", "glMultiDrawElementsBaseVertexEXT" },
    { "glBlendBarrier", "glBlendBarrierKHR" },
    { "glCopyImageSubData", "glCopyImageSubDataEXT" },
    { "glDebugMessageControl", "glDebugMessageControlKHR" },
    { "glDebugMessageInsert", "glDebugMessageInsertKHR" },
    { "glDebugMessageCallback", "glDebugMessageCallbackKHR" },
    { "glGetDebugMessageLog", "glGetDebugMessageLogKHR" },
    { "glPushDebugGroup", "glPushDebugGroupKHR" },
    { "glPopDebugGroup", "glPopDebugGroupKHR" },
    { "glObjectLabel", "glObjectLabelKHR" },
    { "glGetObjectLabel", "glGetObjectLabelKHR" },
    { "glObjectPtrLabel", "glObjectPtrLabelKHR" },
    { "glGetObjectPtrLabel", "glGetObjectPtrLabelKHR" },
    { "glGetPointerv", "glGetPointervKHR" },
    { "glEnablei", "glEnableiEXT" },
    { "glDisablei", "glDisableiEXT" },
    { "glBlendEquationi", "glBlendEquationiEXT" },
    { "glBlendEquationSeparatei", "glBlendEquationSeparateiEXT" },
    { "glBlendFunci", "glBlendFunciEXT" },
    { "glBlendFuncSeparatei", "glBlendFuncSeparateiEXT" },
    { "glColorMaski", "glColorMaskiEXT" },
    { "glIsEnabledi", "glIsEnablediEXT" },
    { "glFramebufferTexture", "glFramebufferTextureEXT" },
    { "glPrimitiveBoundingBox", "glPrimitiveBoundingBoxEXT" },
    { "glGetGraphicsResetStatus", "glGetGraphicsResetStatusKHR" },
    { "glReadnPixels", "glReadnPixelsKHR" },
    { "glGetnUniformfv", "glGetnUniformfvKHR" },
    { "glGetnUniformiv", "glGetnUniformivKHR" },
    { "glGetnUniformuiv", "glGetnUniformuivKHR" },
    { "glMinSampleShading", "glMinSampleShadingOES" },
    { "glPatchParameteri", "glPatchParameteriEXT" },
    { "glTexParameterIiv", "glTexParameterIivEXT" },
    { "glTexParameterIuiv", "glTexParameterIuivEXT" },
    { "glGetTexParameterIiv", "glGetTexParameterIivEXT" },
    { "glGetTexParameterIuiv", "glGetTexParameterIuivEXT" },
    { "glSamplerParameterIiv", "glSamplerParameterIivEXT" },
    { "glSamplerParameterIuiv", "glSamplerParameterIuivEXT" },
    { "glGetSamplerParameterIiv", "glGetSamplerParameterIivEXT" },
    { "glGetSamplerParameterIuiv", "glGetSamplerParameterIuivEXT" },
    { "glTexBuffer", "glTexBufferEXT" },
    { "glTexBufferRange", "glTexBufferRangeEXT" },
    { "glTexStorage3DMultisample", "glTexStorage3DMultisampleOES" },
};

/* The name an app's call of `name` goes to ANGLE under: its extension's, where it is one of 3.2's and ANGLE has that. */
const char *mg_egl_as_angle_has_it(const char *name)
{
    static volatile i32 said[MG_COUNT(k_es32_aliases)];
    size_t i;
    if (mg_egl_is_mesa()) return name;
    for (i = 0; i < MG_COUNT(k_es32_aliases); i++) {
        if (strcmp(k_es32_aliases[i].core, name)) continue;
        if (!angle(k_es32_aliases[i].alias)) return name;
        /* Said once a name: whether an app asks for 3.2's names at all is in the log. */
        if (!mg_atomic_xchg(&said[i], 1))
            mg_info("egl: OpenGL ES 3.2's %s is given as %s (ANGLE refuses 3.2's own names in a context below 3.2)", name, k_es32_aliases[i].alias);
        return k_es32_aliases[i].alias;
    }
    return name;
}

/*
 * The flag dump-shaders: every shader's source an app gives (glShaderSource) written once into the data folder's
 * shaders\<FNV-1a hash>.glsl, and a line for each source given and each shader attached to a program, at most 4000 --
 * what a game draws with, to draw it again elsewhere (World of Tanks Blitz's landscape, black on the HP Elite x3's ANGLE).
 */
typedef void (*fn_shader_source)(u32, i32, const char *const *, const i32 *);
typedef void (*fn_attach_shader)(u32, u32);
static fn_shader_source h_shader_source;
static fn_attach_shader h_attach_shader;
static int g_dump_shaders = -1;
static volatile i32 g_dump_lines;
/* (The flag no-program-binary, and how many binaries it refused: below, program_binary.) */
static int g_no_program_binary = -1;
static volatile i32 g_binary_refused, g_binary_foreign;
/* (The flag trace-textures' lines of parameters, and trace-draws, below: read again with dump-shaders.) */
static int g_trace_params = -1;
static volatile i32 g_param_lines;
static int g_trace_draws = -1, g_dump_draws = -1, g_vtf_fetch = -1;
static volatile i32 g_draw_lines;
static u16 g_draws_seen[8192];

void mg_egl_dump_shaders_again(void)
{
    g_dump_shaders = -1;
    g_dump_lines = 0;
    g_no_program_binary = -1;
    g_binary_refused = 0;
    g_binary_foreign = 0;
    g_trace_params = -1;
    g_param_lines = 0;
    g_trace_draws = -1;
    g_dump_draws = -1;
    g_vtf_fetch = -1;
    g_draw_lines = 0;
    memset(g_draws_seen, 0, sizeof(g_draws_seen));
}

/*
 * And with the flag trace-textures (beside mg_gltex.c's lines of the textures made): every parameter an app sets on a
 * sampler object (glSamplerParameteri), and those of a texture's that change how it reads -- its comparison, swizzle,
 * levels and level of detail (glTexParameteri) -- with the texture bound or the sampler, at most 3000 lines. A sampler a
 * game shares between its textures may carry a comparison, which OpenGL ES applies to depth textures alone and ANGLE
 * gives Direct3D's sampler whatever the texture.
 */
typedef void (*fn_param_i)(u32, u32, i32);
static fn_param_i h_tex_parameteri, h_sampler_parameteri;

static bool trace_params_wanted(void)
{
    if (g_trace_params < 0) g_trace_params = mg_flag("trace-textures") ? 1 : 0;
    return g_trace_params > 0;
}

static const char *param_name(u32 pname)
{
    switch (pname) {
    case 0x2800: return "MAG_FILTER";
    case 0x2801: return "MIN_FILTER";
    case 0x2802: return "WRAP_S";
    case 0x2803: return "WRAP_T";
    case 0x8072: return "WRAP_R";
    case 0x813A: return "MIN_LOD";
    case 0x813B: return "MAX_LOD";
    case 0x813C: return "BASE_LEVEL";
    case 0x813D: return "MAX_LEVEL";
    case 0x884C: return "COMPARE_MODE";
    case 0x884D: return "COMPARE_FUNC";
    case 0x84FE: return "MAX_ANISOTROPY";
    case 0x8E42: return "SWIZZLE_R";
    case 0x8E43: return "SWIZZLE_G";
    case 0x8E44: return "SWIZZLE_B";
    case 0x8E45: return "SWIZZLE_A";
    case 0x90EA: return "DEPTH_STENCIL_TEXTURE_MODE";
    case 0x8A48: return "SRGB_DECODE";
    default: return NULL;
    }
}

static void w_sampler_parameteri(u32 sampler, u32 pname, i32 value)
{
    const char *what = param_name(pname);
    h_sampler_parameteri(sampler, pname, value);
    if (mg_atomic_add(&g_param_lines, 1) < 3000)
        mg_info("textures: trace: glSamplerParameteri sampler %u %s (0x%x) 0x%x", (unsigned)sampler, what ? what : "?", (unsigned)pname, (unsigned)value);
}

static void w_tex_parameteri(u32 target, u32 pname, i32 value)
{
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    i32 bound = 0;
    h_tex_parameteri(target, pname, value);
    /* (The common ones -- filters, wraps -- left out: a texture's own reading is what is looked for.) */
    if (pname <= 0x2803 || pname == 0x8072 || pname == 0x84FE) return;
    if (get) get(target == 0x8C1A ? 0x8C1D : target == 0x8513 ? 0x8514 : target == 0x806F ? 0x806A : 0x8069, &bound);
    if (mg_atomic_add(&g_param_lines, 1) < 3000)
        mg_info("textures: trace: glTexParameteri #%d (0x%x) %s (0x%x) 0x%x", (int)bound, (unsigned)target, param_name(pname) ? param_name(pname) : "?",
                (unsigned)pname, (unsigned)value);
}

/*
 * The flag trace-draws: at a program's 1st, 100th and 1000th draw, what it draws with -- each uniform's value
 * (glGetUniformfv, glGetUniformiv, every element of an array) and, for each sampler, the texture on its unit: its name, its
 * levels (sizes and internal formats, through GL_ANGLE_get_tex_level_parameter), filters, wraps, base and max level; the
 * draw call's own arguments, each vertex attribute the program reads (its array's size, type, stride, divisor, buffer and
 * offset, or its constant value), the framebuffer drawn into and its attachments, the viewport and scissor, and the
 * depth, stencil, blending, culling and colour-mask state; and whether any of its samples passed (an occlusion query,
 * where the app has none begun) -- at most 3000 lines. What a draw that comes out black with no error was given (World of Tanks Blitz's hangar ground on the
 * HP Elite x3's ANGLE). The layer's own queries are all ones the context answers without an error.
 */
typedef void (*fn_td_arrays)(u32, i32, i32);
typedef void (*fn_td_elements)(u32, i32, u32, const void *);
typedef void (*fn_td_arrays_inst)(u32, i32, i32, i32);
typedef void (*fn_td_elements_inst)(u32, i32, u32, const void *, i32);
typedef void (*fn_td_range)(u32, u32, u32, i32, u32, const void *);
static fn_td_arrays h_td_arrays;
static fn_td_elements h_td_elements;
static fn_td_arrays_inst h_td_arrays_inst[3];
static fn_td_elements_inst h_td_elements_inst[3];
static fn_td_range h_td_range;
static bool trace_draws_wanted(void)
{
    if (g_trace_draws < 0) g_trace_draws = mg_flag("trace-draws") ? 1 : 0;
    return g_trace_draws > 0;
}

/* A uniform's type as ESSL names it, how many numbers an element of it has, whether they are integers, and a sampler's target. */
static const char *td_type(u32 type, int *numbers, bool *ints, u32 *target)
{
    static const struct { u32 type; const char *name; u8 numbers, ints; u32 target; } k[] = {
        { 0x1406, "float", 1, 0, 0 }, { 0x8B50, "vec2", 2, 0, 0 }, { 0x8B51, "vec3", 3, 0, 0 }, { 0x8B52, "vec4", 4, 0, 0 },
        { 0x1404, "int", 1, 1, 0 }, { 0x8B53, "ivec2", 2, 1, 0 }, { 0x8B54, "ivec3", 3, 1, 0 }, { 0x8B55, "ivec4", 4, 1, 0 },
        { 0x1405, "uint", 0, 1, 0 }, { 0x8DC6, "uvec2", 0, 1, 0 }, { 0x8DC7, "uvec3", 0, 1, 0 }, { 0x8DC8, "uvec4", 0, 1, 0 },
        { 0x8B56, "bool", 1, 1, 0 }, { 0x8B57, "bvec2", 2, 1, 0 }, { 0x8B58, "bvec3", 3, 1, 0 }, { 0x8B59, "bvec4", 4, 1, 0 },
        { 0x8B5A, "mat2", 4, 0, 0 }, { 0x8B5B, "mat3", 9, 0, 0 }, { 0x8B5C, "mat4", 16, 0, 0 },
        { 0x8B5E, "sampler2D", 1, 1, 0x0DE1 }, { 0x8B60, "samplerCube", 1, 1, 0x8513 }, { 0x8B5F, "sampler3D", 1, 1, 0x806F },
        { 0x8B62, "sampler2DShadow", 1, 1, 0x0DE1 }, { 0x8DC1, "sampler2DArray", 1, 1, 0x8C1A }, { 0x8DC4, "sampler2DArrayShadow", 1, 1, 0x8C1A },
        { 0x8DC5, "samplerCubeShadow", 1, 1, 0x8513 }, { 0x8DCA, "isampler2D", 1, 1, 0x0DE1 }, { 0x8DD2, "usampler2D", 1, 1, 0x0DE1 },
        { 0x8DCF, "isampler2DArray", 1, 1, 0x8C1A }, { 0x8DD7, "usampler2DArray", 1, 1, 0x8C1A }, { 0x8DCB, "isampler3D", 1, 1, 0x806F },
        { 0x8DD3, "usampler3D", 1, 1, 0x806F }, { 0x8D66, "samplerExternalOES", 1, 1, 0x8D65 },
    };
    size_t i;
    for (i = 0; i < MG_COUNT(k); i++)
        if (k[i].type == type) {
            *numbers = k[i].numbers;
            *ints = k[i].ints != 0;
            *target = k[i].target;
            return k[i].name;
        }
    *numbers = 0;
    *ints = false;
    *target = 0;
    return "?";
}

static bool td_say(void)
{
    return mg_atomic_add(&g_draw_lines, 1) < 3000;
}

/* The texture on a sampler's unit, said: its name, levels, filters, wraps, base and max level. */
static void td_texture(u32 program, const char *uname, const char *tname, int unit, u32 target)
{
    typedef void (*fn_active)(u32);
    typedef void (*fn_tex_param)(u32, u32, i32 *);
    typedef void (*fn_level_param)(u32, i32, u32, i32 *);
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_gl_get_string get_string = A(fn_gl_get_string, "glGetString");
    fn_active active = A(fn_active, "glActiveTexture");
    fn_tex_param tex_param = A(fn_tex_param, "glGetTexParameteriv");
    fn_level_param level_param = A(fn_level_param, "glGetTexLevelParameterivANGLE");
    const char *ext = get_string ? (const char *)get_string(GL_EXTENSIONS) : NULL;
    u32 binding = target == 0x8513 ? 0x8514 : target == 0x806F ? 0x806A : target == 0x8C1A ? 0x8C1D : target == 0x8D65 ? 0x8D67 : 0x8069;
    i32 was = 0, tex = 0, minf = 0, magf = 0, ws = 0, wt = 0, base = 0, max = 0, l, w0 = 0, h0 = 0, f0 = 0, levels = 0;
    char lv[160] = "levels not asked (no GL_ANGLE_get_tex_level_parameter)";
    if (!get || !active || unit < 0 || unit > 31) return;
    get(0x84E0, &was);
    active(0x84C0 + (u32)unit);
    get(binding, &tex);
    if (tex && tex_param) {
        tex_param(target, 0x2801, &minf);
        tex_param(target, 0x2800, &magf);
        tex_param(target, 0x2802, &ws);
        tex_param(target, 0x2803, &wt);
        tex_param(target, 0x813C, &base);
        tex_param(target, 0x813D, &max);
    }
    if (tex && level_param && target != 0x8D65 && has_ext(ext, "GL_ANGLE_get_tex_level_parameter")) {
        u32 face = target == 0x8513 ? 0x8515 : target;
        int odd = -1;
        for (l = 0; l < 16; l++) {
            i32 w = 0, h = 0, f = 0;
            level_param(face, l, 0x1000, &w);
            if (!w) break;
            level_param(face, l, 0x1001, &h);
            level_param(face, l, 0x1003, &f);
            if (!l) {
                w0 = w;
                h0 = h;
                f0 = f;
            } else if (odd < 0 && (f != f0 || w != (w0 >> l ? w0 >> l : 1) || h != (h0 >> l ? h0 >> l : 1))) {
                odd = l;
            }
            levels++;
        }
        if (!levels) snprintf(lv, sizeof(lv), "no level 0");
        else if (odd < 0) snprintf(lv, sizeof(lv), "%d levels from %dx%d, 0x%x", (int)levels, (int)w0, (int)h0, (unsigned)f0);
        else snprintf(lv, sizeof(lv), "%d levels from %dx%d, 0x%x; level %d is not of that format or the size it should be", (int)levels, (int)w0, (int)h0,
                      (unsigned)f0, odd);
    }
    active((u32)was);
    if (!td_say()) return;
    if (!tex) mg_info("gl: draw: program %u %s (%s) = unit %d: no texture bound", (unsigned)program, uname, tname, unit);
    else
        mg_info("gl: draw: program %u %s (%s) = unit %d: texture #%d, %s; min 0x%x mag 0x%x, wrap 0x%x 0x%x, base %d max %d", (unsigned)program, uname, tname, unit,
                (int)tex, lv, (unsigned)minf, (unsigned)magf, (unsigned)ws, (unsigned)wt, (int)base, (int)max);
}

/* A program's uniforms and textures, said, at one of its draws. */
static void td_program(u32 program, const char *call, int nth)
{
    typedef void (*fn_program_iv)(u32, u32, i32 *);
    typedef void (*fn_active_uniform)(u32, u32, i32, i32 *, i32 *, u32 *, char *);
    typedef i32 (*fn_location)(u32, const char *);
    typedef void (*fn_uniform_fv)(u32, i32, float *);
    typedef void (*fn_uniform_iv)(u32, i32, i32 *);
    fn_program_iv program_iv = A(fn_program_iv, "glGetProgramiv");
    fn_active_uniform active_uniform = A(fn_active_uniform, "glGetActiveUniform");
    fn_location location = A(fn_location, "glGetUniformLocation");
    fn_uniform_fv uniform_fv = A(fn_uniform_fv, "glGetUniformfv");
    fn_uniform_iv uniform_iv = A(fn_uniform_iv, "glGetUniformiv");
    i32 n = 0, i;
    if (!program_iv || !active_uniform || !location || !uniform_fv || !uniform_iv) return;
    program_iv(program, 0x8B86, &n);
    if (td_say()) mg_info("gl: draw: program %u, its draw %d (%s): %d uniforms", (unsigned)program, nth, call, (int)n);
    for (i = 0; i < n && i < 64; i++) {
        char name[128], el[160], line[900];
        i32 len = 0, size = 0, e;
        u32 type = 0, target;
        int numbers, k;
        bool ints;
        const char *tname;
        size_t used;
        active_uniform(program, (u32)i, (i32)sizeof(name), &len, &size, &type, name);
        if (len <= 0) continue;
        name[len < (i32)sizeof(name) ? len : (i32)sizeof(name) - 1] = 0;
        if (len > 3 && !strcmp(name + len - 3, "[0]")) name[len - 3] = 0;
        tname = td_type(type, &numbers, &ints, &target);
        used = (size_t)snprintf(line, sizeof(line), "gl: draw: program %u %s%s (%s)%s", (unsigned)program, name, size > 1 ? "[]" : "", tname, target ? "" : ":");
        for (e = 0; e < size && e < 32; e++) {
            i32 loc;
            if (size > 1) snprintf(el, sizeof(el), "%s[%d]", name, (int)e);
            else mg_strlcpy(el, name, sizeof(el));
            loc = location(program, el);
            if (loc < 0) continue;
            if (target) {
                i32 unit = -1;
                uniform_iv(program, loc, &unit);
                td_texture(program, el, tname, (int)unit, target);
                continue;
            }
            if (numbers <= 0) continue;
            if (used + 200 > sizeof(line)) {
                if (td_say()) mg_info("%s ...", line);
                used = (size_t)snprintf(line, sizeof(line), "gl: draw: program %u %s (%s), on:", (unsigned)program, name, tname);
            }
            used += (size_t)snprintf(line + used, sizeof(line) - used, " (");
            if (ints) {
                i32 v[16];
                memset(v, 0, sizeof(v));
                uniform_iv(program, loc, v);
                for (k = 0; k < numbers && used + 16 < sizeof(line); k++) used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%d", k ? " " : "", (int)v[k]);
            } else {
                float v[16];
                memset(v, 0, sizeof(v));
                uniform_fv(program, loc, v);
                for (k = 0; k < numbers && used + 16 < sizeof(line); k++) used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%g", k ? " " : "", (double)v[k]);
            }
            used += (size_t)snprintf(line + used, sizeof(line) - used, ")");
        }
        if (!target && td_say()) mg_info("%s", line);
    }
}

/* The draw's own arguments, the vertex attributes the program reads, the framebuffer drawn into and the fixed-function state. */
typedef struct td_call {
    const char *name;
    u32 mode, type;
    i32 first, count, instances;
    const void *indices;
    bool elements;
    u32 program, query;                /* a logged draw's, filled by td_draw for td_done */
    int nth;
} td_call;

static void td_state(u32 program, const td_call *c)
{
    typedef void (*fn_attrib_iv)(u32, u32, i32 *);
    typedef void (*fn_attrib_fv)(u32, u32, float *);
    typedef void (*fn_attrib_pointer)(u32, u32, void **);
    typedef void (*fn_program_iv)(u32, u32, i32 *);
    typedef void (*fn_active_attrib)(u32, u32, i32, i32 *, i32 *, u32 *, char *);
    typedef i32 (*fn_attrib_location)(u32, const char *);
    typedef void (*fn_fb_param)(u32, u32, u32, i32 *);
    typedef u8 (*fn_is_enabled)(u32);
    typedef void (*fn_get_booleanv)(u32, u8 *);
    typedef void (*fn_get_floatv)(u32, float *);
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_attrib_iv attrib_iv = A(fn_attrib_iv, "glGetVertexAttribiv");
    fn_attrib_fv attrib_fv = A(fn_attrib_fv, "glGetVertexAttribfv");
    fn_attrib_pointer attrib_pointer = A(fn_attrib_pointer, "glGetVertexAttribPointerv");
    fn_program_iv program_iv = A(fn_program_iv, "glGetProgramiv");
    fn_active_attrib active_attrib = A(fn_active_attrib, "glGetActiveAttrib");
    fn_attrib_location attrib_location = A(fn_attrib_location, "glGetAttribLocation");
    fn_fb_param fb_param = A(fn_fb_param, "glGetFramebufferAttachmentParameteriv");
    fn_is_enabled is_enabled = A(fn_is_enabled, "glIsEnabled");
    fn_get_booleanv get_booleanv = A(fn_get_booleanv, "glGetBooleanv");
    fn_get_floatv get_floatv = A(fn_get_floatv, "glGetFloatv");
    i32 n = 0, i, vao = 0, element = 0, fb = 0, vp[4] = { 0, 0, 0, 0 }, sc[4] = { 0, 0, 0, 0 };
    char line[900], inst[32] = "";
    size_t used;
    if (!get || !attrib_iv || !attrib_fv || !attrib_pointer || !program_iv || !active_attrib || !attrib_location || !fb_param || !is_enabled ||
        !get_booleanv || !get_floatv)
        return;
    get(0x85B5, &vao);
    get(0x8895, &element);
    if (c->instances >= 0) snprintf(inst, sizeof(inst), ", instances %d", (int)c->instances);
    if (c->elements)
        snprintf(line, sizeof(line), "gl: draw: program %u call %s: mode 0x%x, %d indices of type 0x%x at %p%s; vertex array #%d, element buffer #%d", (unsigned)program,
                 c->name, (unsigned)c->mode, (int)c->count, (unsigned)c->type, c->indices, inst, (int)vao, (int)element);
    else
        snprintf(line, sizeof(line), "gl: draw: program %u call %s: mode 0x%x, first %d, %d vertices%s; vertex array #%d", (unsigned)program, c->name,
                 (unsigned)c->mode, (int)c->first, (int)c->count, inst, (int)vao);
    if (td_say()) mg_info("%s", line);
    /* The attributes the program reads, each as its array or its constant value. */
    program_iv(program, 0x8B89, &n);
    for (i = 0; i < n && i < 32; i++) {
        char name[96];
        i32 len = 0, size = 0, loc, enabled = 0;
        u32 type = 0;
        active_attrib(program, (u32)i, (i32)sizeof(name), &len, &size, &type, name);
        if (len <= 0) continue;
        name[len < (i32)sizeof(name) ? len : (i32)sizeof(name) - 1] = 0;
        loc = attrib_location(program, name);
        if (loc < 0) continue;
        attrib_iv((u32)loc, 0x8622, &enabled);
        if (enabled) {
            i32 asize = 0, stride = 0, atype = 0, norm = 0, buffer = 0, divisor = 0, integer = 0;
            void *pointer = NULL;
            attrib_iv((u32)loc, 0x8623, &asize);
            attrib_iv((u32)loc, 0x8624, &stride);
            attrib_iv((u32)loc, 0x8625, &atype);
            attrib_iv((u32)loc, 0x886A, &norm);
            attrib_iv((u32)loc, 0x889F, &buffer);
            attrib_iv((u32)loc, 0x88FE, &divisor);
            attrib_iv((u32)loc, 0x88FD, &integer);
            attrib_pointer((u32)loc, 0x8645, &pointer);
            snprintf(line, sizeof(line), "gl: draw: program %u attribute %s (type 0x%x) at %d: an array of %d of type 0x%x%s%s, stride %d, divisor %d, buffer #%d at %p",
                     (unsigned)program, name, (unsigned)type, (int)loc, (int)asize, (unsigned)atype, norm ? " normalized" : "", integer ? " integer" : "", (int)stride,
                     (int)divisor, (int)buffer, pointer);
        } else {
            float f[4] = { 0, 0, 0, 0 };
            attrib_fv((u32)loc, 0x8626, f);
            snprintf(line, sizeof(line), "gl: draw: program %u attribute %s (type 0x%x) at %d: no array, the value (%g %g %g %g)", (unsigned)program, name, (unsigned)type,
                     (int)loc, (double)f[0], (double)f[1], (double)f[2], (double)f[3]);
        }
        if (td_say()) mg_info("%s", line);
    }
    /* The framebuffer drawn into, its attachments. */
    get(0x8CA6, &fb);
    used = (size_t)snprintf(line, sizeof(line), "gl: draw: program %u framebuffer #%d", (unsigned)program, (int)fb);
    if (fb) {
        static const struct { u32 at; const char *name; } k_at[] = { { 0x8CE0, "colour 0" }, { 0x8CE1, "colour 1" }, { 0x8CE2, "colour 2" },
                                                                     { 0x8CE3, "colour 3" }, { 0x8D00, "depth" }, { 0x8D20, "stencil" } };
        size_t k;
        for (k = 0; k < MG_COUNT(k_at) && used + 80 < sizeof(line); k++) {
            i32 type = 0, obj = 0, level = 0;
            fb_param(0x8CA9, k_at[k].at, 0x8CD0, &type);
            if (!type) continue;
            fb_param(0x8CA9, k_at[k].at, 0x8CD1, &obj);
            if (type == 0x1702) fb_param(0x8CA9, k_at[k].at, 0x8CD2, &level);
            used += (size_t)snprintf(line + used, sizeof(line) - used, "; %s: %s #%d%s", k_at[k].name, type == 0x1702 ? "texture" : type == 0x8D41 ? "renderbuffer" : "?",
                                     (int)obj, type == 0x1702 ? (level ? " (not level 0)" : "") : "");
        }
        {
            i32 db = 0;
            get(0x8825, &db);
            used += (size_t)snprintf(line + used, sizeof(line) - used, "; draw buffer 0: 0x%x", (unsigned)db);
        }
    }
    {
        /* The bits of depth and stencil drawn into, the default framebuffer's among them, and what depth is cleared to. */
        i32 dtype = 0, dbits = 0, sbits = 0;
        float clear = -1;
        u32 dat = fb ? 0x8D00 : 0x1801, sat = fb ? 0x8D20 : 0x1802;
        fb_param(0x8CA9, dat, 0x8CD0, &dtype);
        if (dtype) fb_param(0x8CA9, dat, 0x2216, &dbits);
        dtype = 0;
        fb_param(0x8CA9, sat, 0x8CD0, &dtype);
        if (dtype) fb_param(0x8CA9, sat, 0x2217, &sbits);
        get_floatv(0x0B73, &clear);
        used += (size_t)snprintf(line + used, sizeof(line) - used, "; %d bits of depth, %d of stencil, depth cleared to %g", (int)dbits, (int)sbits, (double)clear);
    }
    get(0x0BA2, vp);
    get(0x0C10, sc);
    snprintf(line + used, sizeof(line) - used, "; viewport %d,%d %dx%d; scissor %s %d,%d %dx%d", (int)vp[0], (int)vp[1], (int)vp[2], (int)vp[3],
             is_enabled(0x0C11) ? "on" : "off", (int)sc[0], (int)sc[1], (int)sc[2], (int)sc[3]);
    if (td_say()) mg_info("%s", line);
    /* Depth, stencil, blending, culling, colour mask. */
    {
        i32 df = 0, sf = 0, sref = 0, smask = 0, swmask = 0, sfail = 0, szfail = 0, szpass = 0, bsrc = 0, bdst = 0, bsrca = 0, bdsta = 0, beq = 0, beqa = 0, cull = 0,
            front = 0;
        u8 dmask = 0, cmask[4] = { 0, 0, 0, 0 };
        float range[2] = { 0, 0 };
        get(0x0B74, &df);
        get_booleanv(0x0B72, &dmask);
        get_floatv(0x0B70, range);
        get(0x0B92, &sf);
        get(0x0B97, &sref);
        get(0x0B93, &smask);
        get(0x0B98, &swmask);
        get(0x0B94, &sfail);
        get(0x0B95, &szfail);
        get(0x0B96, &szpass);
        get(0x80C9, &bsrc);
        get(0x80C8, &bdst);
        get(0x80CB, &bsrca);
        get(0x80CA, &bdsta);
        get(0x8009, &beq);
        get(0x883D, &beqa);
        get(0x0B45, &cull);
        get(0x0B46, &front);
        get_booleanv(0x0C23, cmask);
        snprintf(line, sizeof(line),
                 "gl: draw: program %u depth %s func 0x%x write %d range %g-%g; stencil %s func 0x%x ref %d mask 0x%x write 0x%x ops 0x%x 0x%x 0x%x; blend %s 0x%x 0x%x / 0x%x 0x%x "
                 "eq 0x%x 0x%x; cull %s 0x%x front 0x%x; colour mask %d%d%d%d; polygon offset %s; alpha to coverage %s; rasterizer discard %s",
                 (unsigned)program, is_enabled(0x0B71) ? "on" : "off", (unsigned)df, (int)dmask, (double)range[0], (double)range[1], is_enabled(0x0B90) ? "on" : "off",
                 (unsigned)sf, (int)sref, (unsigned)smask, (unsigned)swmask, (unsigned)sfail, (unsigned)szfail, (unsigned)szpass, is_enabled(0x0BE2) ? "on" : "off",
                 (unsigned)bsrc, (unsigned)bdst, (unsigned)bsrca, (unsigned)bdsta, (unsigned)beq, (unsigned)beqa, is_enabled(0x0B44) ? "on" : "off", (unsigned)cull,
                 (unsigned)front, cmask[0], cmask[1], cmask[2], cmask[3], is_enabled(0x8037) ? "on" : "off", is_enabled(0x809E) ? "on" : "off",
                 is_enabled(0x8C89) ? "on" : "off");
        if (td_say()) mg_info("%s", line);
    }
}

/* Whether the context current is of OpenGL ES 3: what trace-draws asks beyond version 2's is an error in an older one, and the app's to find. */
static bool td_es3(void)
{
    fn_gl_get_string get_string = A(fn_gl_get_string, "glGetString");
    const char *version = get_string ? (const char *)get_string(0x1F02) : NULL;
    const char *at = version ? strstr(version, "OpenGL ES ") : NULL;
    return at && at[10] >= '3' && at[10] <= '9';
}

/*
 * The flag dump-draws: at an instanced draw's program's 1st and 100th draw, what the draw reads, into the data folder's
 * draws\p<program>-<nth>: each buffer its attributes and its indices are in (buffer-<name>.bin, at most 8 MB), and each
 * level of the 2D textures of samplers named Vertex... that a framebuffer can read (texture-<unit>-<level>-<w>x<h>.rgba),
 * with a line for each in the log. Beside trace-draws' lines of the call, the attributes and the uniforms it is the whole
 * of the draw, to be drawn again elsewhere. Everything bound for it is put back.
 */
static bool dump_draws_wanted(void)
{
    if (g_dump_draws < 0) g_dump_draws = mg_flag("dump-draws") ? 1 : 0;
    return g_dump_draws > 0;
}

static void dd_buffer(const char *dir, u32 program, u32 name)
{
    typedef void (*fn_bind)(u32, u32);
    typedef void (*fn_param)(u32, u32, i32 *);
    typedef void *(*fn_map)(u32, intptr_t, intptr_t, u32);
    typedef u8 (*fn_unmap)(u32);
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_bind bind = A(fn_bind, "glBindBuffer");
    fn_param param = A(fn_param, "glGetBufferParameteriv");
    fn_map map = A(fn_map, "glMapBufferRange");
    fn_unmap unmap = A(fn_unmap, "glUnmapBuffer");
    i32 was = 0, size = 0, usage = 0, mapped = 0;
    bool written = false;
    char *path;
    void *data;
    if (!name || !get || !bind || !param || !map || !unmap) return;
    get(0x8F36, &was);
    bind(0x8F36, name);
    param(0x8F36, 0x8764, &size);
    param(0x8F36, 0x8765, &usage);
    param(0x8F36, 0x88BC, &mapped);
    path = mg_sprintf("%s/buffer-%u.bin", dir, (unsigned)name);
    if (path && !mapped && size > 0 && size <= 8 << 20 && (data = map(0x8F36, 0, size, 1)) != NULL) {
        written = mg_file_write_all(path, data, (size_t)size);
        unmap(0x8F36);
    }
    bind(0x8F36, (u32)was);
    if (td_say())
        mg_info("gl: draw: program %u buffer #%u: %d bytes, usage 0x%x%s%s", (unsigned)program, (unsigned)name, (int)size, (unsigned)usage,
                mapped ? ", mapped by the app" : "", written ? ", written" : ", not written");
    free(path);
}

static void dd_texture(const char *dir, u32 program, int unit)
{
    typedef void (*fn_u)(u32);
    typedef void (*fn_bind)(u32, u32);
    typedef void (*fn_names)(i32, u32 *);
    typedef void (*fn_fb_texture)(u32, u32, u32, u32, i32);
    typedef u32 (*fn_status)(u32);
    typedef void (*fn_read)(i32, i32, i32, i32, u32, u32, void *);
    typedef void (*fn_store)(u32, i32);
    typedef void (*fn_level_param)(u32, i32, u32, i32 *);
    static const u32 k_pack[4] = { 0x0D05, 0x0D02, 0x0D03, 0x0D04 }; /* alignment, row length, skipped rows and pixels */
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_gl_get_string get_string = A(fn_gl_get_string, "glGetString");
    fn_u active = A(fn_u, "glActiveTexture");
    fn_bind bind_fb = A(fn_bind, "glBindFramebuffer"), bind_buffer = A(fn_bind, "glBindBuffer");
    fn_names gen = A(fn_names, "glGenFramebuffers"), del = A(fn_names, "glDeleteFramebuffers");
    fn_fb_texture attach = A(fn_fb_texture, "glFramebufferTexture2D");
    fn_status status = A(fn_status, "glCheckFramebufferStatus");
    fn_read read = A(fn_read, "glReadPixels");
    fn_store store = A(fn_store, "glPixelStorei");
    fn_level_param level_param = A(fn_level_param, "glGetTexLevelParameterivANGLE");
    i32 unit_was = 0, tex = 0, read_was = 0, pack_was = 0, pack[4] = { 4, 0, 0, 0 }, level, levels = 0, written = 0;
    u32 fb = 0;
    int i;
    if (!get || !get_string || !active || !bind_fb || !bind_buffer || !gen || !del || !attach || !status || !read || !store || !level_param || unit < 0 ||
        unit > 31 || !has_ext((const char *)get_string(GL_EXTENSIONS), "GL_ANGLE_get_tex_level_parameter"))
        return;
    get(0x84E0, &unit_was);
    get(0x8CAA, &read_was);
    get(0x88ED, &pack_was);
    for (i = 0; i < 4; i++) get(k_pack[i], &pack[i]);
    active(0x84C0 + (u32)unit);
    get(0x8069, &tex);
    if (tex) {
        bind_buffer(0x88EB, 0);
        store(k_pack[0], 1);
        for (i = 1; i < 4; i++) store(k_pack[i], 0);
        gen(1, &fb);
        bind_fb(0x8CA8, fb);
        for (level = 0; level < 14; level++) {
            i32 w = 0, h = 0;
            level_param(0x0DE1, level, 0x1000, &w);
            level_param(0x0DE1, level, 0x1001, &h);
            if (w <= 0 || h <= 0) break;
            levels++;
            attach(0x8CA8, 0x8CE0, 0x0DE1, (u32)tex, level);
            if (w <= 2048 && h <= 2048 && status(0x8CA8) == 0x8CD5) {
                u8 *px = (u8 *)malloc((size_t)w * (size_t)h * 4);
                char *path = mg_sprintf("%s/texture-%d-%d-%dx%d.rgba", dir, unit, (int)level, (int)w, (int)h);
                if (px && path) {
                    read(0, 0, w, h, 0x1908, 0x1401, px);
                    if (mg_file_write_all(path, px, (size_t)w * (size_t)h * 4)) written++;
                }
                free(path);
                free(px);
            }
        }
        bind_fb(0x8CA8, (u32)read_was);
        del(1, &fb);
        for (i = 0; i < 4; i++) store(k_pack[i], pack[i]);
        bind_buffer(0x88EB, (u32)pack_was);
    }
    active((u32)unit_was);
    if (td_say()) mg_info("gl: draw: program %u unit %d: texture #%d, %d of its %d levels written", (unsigned)program, unit, (int)tex, (int)written, (int)levels);
}

static void dd_dump(u32 program, int nth)
{
    typedef void (*fn_iv)(u32, u32, i32 *);
    typedef void (*fn_active)(u32, u32, i32, i32 *, i32 *, u32 *, char *);
    typedef i32 (*fn_location)(u32, const char *);
    typedef void (*fn_uniform_iv)(u32, i32, i32 *);
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    fn_iv attrib_iv = A(fn_iv, "glGetVertexAttribiv"), program_iv = A(fn_iv, "glGetProgramiv");
    fn_active active_uniform = A(fn_active, "glGetActiveUniform");
    fn_location location = A(fn_location, "glGetUniformLocation");
    fn_uniform_iv uniform_iv = A(fn_uniform_iv, "glGetUniformiv");
    u32 done[18], count = 0, k;
    i32 a, n = 0, name = 0;
    char *dir = mg_sprintf("%s/draws/p%u-%d", megler_data_dir(), (unsigned)program, nth);
    if (!dir || !get || !attrib_iv || !program_iv || !active_uniform || !location || !uniform_iv || !mg_path_mkdirs(dir)) {
        free(dir);
        return;
    }
    for (a = -1; a < 16; a++) {
        i32 enabled = 1;
        name = 0;
        if (a < 0) get(0x8895, &name);
        else {
            attrib_iv((u32)a, 0x8622, &enabled);
            if (enabled) attrib_iv((u32)a, 0x889F, &name);
        }
        for (k = 0; k < count && done[k] != (u32)name; k++) {}
        if (!name || k < count) continue;
        done[count++] = (u32)name;
        dd_buffer(dir, program, (u32)name);
    }
    program_iv(program, 0x8B86, &n);
    for (a = 0; a < n && a < 64; a++) {
        char uniform[128];
        i32 len = 0, size = 0, unit = -1, loc;
        u32 type = 0;
        active_uniform(program, (u32)a, (i32)sizeof(uniform), &len, &size, &type, uniform);
        if (type != 0x8B5E || strncmp(uniform, "Vertex", 6) || (loc = location(program, uniform)) < 0) continue;
        uniform_iv(program, loc, &unit);
        dd_texture(dir, program, (int)unit);
    }
    free(dir);
}

/*
 * Whether any sample of a logged draw passes: an occlusion query (GL_ANY_SAMPLES_PASSED) begun before it and waited for
 * after it, where the app has none of its own begun. 0 where there is none, or its name.
 */
static u32 td_query_begin(void)
{
    typedef void (*fn_iv)(u32, u32, i32 *);
    typedef void (*fn_names)(i32, u32 *);
    typedef void (*fn_begin)(u32, u32);
    fn_iv query_iv = A(fn_iv, "glGetQueryiv");
    fn_names gen = A(fn_names, "glGenQueries");
    fn_begin begin = A(fn_begin, "glBeginQuery");
    i32 any = 0, conservative = 0;
    u32 query = 0;
    if (!query_iv || !gen || !begin) return 0;
    query_iv(0x8C2F, 0x8865, &any);
    query_iv(0x8D6A, 0x8865, &conservative);
    if (any || conservative) return 0;
    gen(1, &query);
    if (query) begin(0x8C2F, query);
    return query;
}

static void td_query_end(u32 program, int nth, u32 query)
{
    typedef void (*fn_end)(u32);
    typedef void (*fn_result)(u32, u32, u32 *);
    typedef void (*fn_names)(i32, const u32 *);
    fn_end end = A(fn_end, "glEndQuery");
    fn_result result = A(fn_result, "glGetQueryObjectuiv");
    fn_names del = A(fn_names, "glDeleteQueries");
    u32 passed = 0;
    if (!query || !end || !result || !del) return;
    end(0x8C2F);
    result(query, 0x8866, &passed);
    del(1, &query);
    if (td_say()) mg_info("gl: draw: program %u, its draw %d: %s", (unsigned)program, nth, passed ? "samples passed" : "NO sample passed");
}

/* Before a draw: what a logged one draws with is said, and its query begun; what td_done needs is kept in the call. */
static void td_draw(td_call *c)
{
    fn_gl_get_integerv get = A(fn_gl_get_integerv, "glGetIntegerv");
    i32 program = 0;
    u32 seen;
    if (!get) return;
    get(0x8B8D, &program);
    if (program <= 0 || program >= (i32)MG_COUNT(g_draws_seen)) return;
    seen = g_draws_seen[program];
    if (seen < 65535) g_draws_seen[program] = (u16)++seen;
    if (seen == 1 || seen == 100 || seen == 1000) {
        td_program((u32)program, c->name, (int)seen);
        if (!td_es3()) return;
        td_state((u32)program, c);
        if (c->instances >= 0 && seen != 1000 && dump_draws_wanted()) dd_dump((u32)program, (int)seen);
        c->program = (u32)program;
        c->nth = (int)seen;
        c->query = td_query_begin();
    }
}

/* After a draw: whether a logged one's samples passed. */
static void td_done(const td_call *c)
{
    if (c->query) td_query_end(c->program, c->nth, c->query);
}

static void w_td_arrays(u32 mode, i32 first, i32 count)
{
    td_call c = { "glDrawArrays", mode, 0, first, count, -1, NULL, false, 0, 0, 0 };
    td_draw(&c);
    h_td_arrays(mode, first, count);
    td_done(&c);
}

static void w_td_elements(u32 mode, i32 count, u32 type, const void *indices)
{
    td_call c = { "glDrawElements", mode, type, 0, count, -1, indices, true, 0, 0, 0 };
    td_draw(&c);
    h_td_elements(mode, count, type, indices);
    td_done(&c);
}

static void w_td_range(u32 mode, u32 start, u32 end, i32 count, u32 type, const void *indices)
{
    td_call c = { "glDrawRangeElements", mode, type, 0, count, -1, indices, true, 0, 0, 0 };
    (void)start;
    (void)end;
    td_draw(&c);
    h_td_range(mode, start, end, count, type, indices);
    td_done(&c);
}

#define TD_INSTANCED(n, name)                                                                         \
    static void w_td_arrays_inst##n(u32 mode, i32 first, i32 count, i32 instances)                    \
    {                                                                                                 \
        td_call c = { "glDrawArraysInstanced" name, mode, 0, first, count, instances, NULL, false, 0, 0, 0 };  \
        td_draw(&c);                                                                                  \
        h_td_arrays_inst[n](mode, first, count, instances);                                           \
        td_done(&c);                                                                                  \
    }                                                                                                 \
    static void w_td_elements_inst##n(u32 mode, i32 count, u32 type, const void *indices, i32 inst)   \
    {                                                                                                 \
        td_call c = { "glDrawElementsInstanced" name, mode, type, 0, count, inst, indices, true, 0, 0, 0 };     \
        td_draw(&c);                                                                                  \
        h_td_elements_inst[n](mode, count, type, indices, inst);                                      \
        td_done(&c);                                                                                  \
    }
TD_INSTANCED(0, "")
TD_INSTANCED(1, "EXT")
TD_INSTANCED(2, "ANGLE")
#undef TD_INSTANCED

/* The draw named, wrapped for trace-draws; NULL for another name (or one ANGLE has not). */
static void *td_wrap(const char *name)
{
    static const char *const suffix[3] = { "", "EXT", "ANGLE" };
    static void *const arrays_inst[3] = { (void *)w_td_arrays_inst0, (void *)w_td_arrays_inst1, (void *)w_td_arrays_inst2 };
    static void *const elements_inst[3] = { (void *)w_td_elements_inst0, (void *)w_td_elements_inst1, (void *)w_td_elements_inst2 };
    int i;
    if (!strcmp(name, "glDrawArrays")) {
        if (!h_td_arrays) h_td_arrays = (fn_td_arrays)angle(name);
        return h_td_arrays ? (void *)w_td_arrays : NULL;
    }
    if (!strcmp(name, "glDrawElements")) {
        if (!h_td_elements) h_td_elements = (fn_td_elements)angle(name);
        return h_td_elements ? (void *)w_td_elements : NULL;
    }
    if (!strcmp(name, "glDrawRangeElements")) {
        if (!h_td_range) h_td_range = (fn_td_range)angle(name);
        return h_td_range ? (void *)w_td_range : NULL;
    }
    for (i = 0; i < 3; i++) {
        char want[48];
        snprintf(want, sizeof(want), "glDrawArraysInstanced%s", suffix[i]);
        if (!strcmp(name, want)) {
            if (!h_td_arrays_inst[i]) h_td_arrays_inst[i] = (fn_td_arrays_inst)angle(name);
            return h_td_arrays_inst[i] ? arrays_inst[i] : NULL;
        }
        snprintf(want, sizeof(want), "glDrawElementsInstanced%s", suffix[i]);
        if (!strcmp(name, want)) {
            if (!h_td_elements_inst[i]) h_td_elements_inst[i] = (fn_td_elements_inst)angle(name);
            return h_td_elements_inst[i] ? elements_inst[i] : NULL;
        }
    }
    return NULL;
}

static bool dump_shaders_wanted(void)
{
    if (g_dump_shaders < 0) g_dump_shaders = mg_flag("dump-shaders") ? 1 : 0;
    return g_dump_shaders > 0;
}

static bool vtf_fetch_wanted(void)
{
    if (g_vtf_fetch < 0) g_vtf_fetch = mg_flag("vtf-fetch") ? 1 : 0;
    return g_vtf_fetch > 0;
}

/*
 * The flag vtf-fetch: a vertex shader's textureLod given to ANGLE as a texel fetch (mg_egl_vtf_fetch), its whole source
 * joined first; said once a shader. Where the shader is not a vertex shader, has no textureLod, or the rewriting fails, the
 * app's source as it is.
 */
static bool vtf_fetch_source(u32 shader, i32 count, const char *const *strings, const i32 *lengths)
{
    typedef void (*fn_shader_iv)(u32, u32, i32 *);
    fn_shader_iv shader_iv = A(fn_shader_iv, "glGetShaderiv");
    i32 type = 0, i;
    size_t total = 0, at = 0, n;
    char *all, *rewritten;
    static volatile i32 said;
    if (!shader_iv || count <= 0 || !strings) return false;
    shader_iv(shader, 0x8B4F, &type);
    if (type != 0x8B31) return false;
    for (i = 0; i < count; i++)
        if (strings[i]) total += lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
    all = (char *)malloc(total + 1);
    if (!all) return false;
    for (i = 0; i < count; i++) {
        if (!strings[i]) continue;
        n = lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
        memcpy(all + at, strings[i], n);
        at += n;
    }
    all[at] = 0;
    rewritten = mg_egl_vtf_fetch(all);
    free(all);
    if (!rewritten) return false;
    {
        const char *one = rewritten;
        h_shader_source(shader, 1, &one, NULL);
    }
    if (mg_atomic_add(&said, 1) < 200) mg_info("gl: shader %u: its textureLod read as texel fetches (the flag vtf-fetch)", (unsigned)shader);
    free(rewritten);
    return true;
}

static void w_shader_source(u32 shader, i32 count, const char *const *strings, const i32 *lengths)
{
    size_t total = 0, at = 0, n;
    u32 hash = 2166136261u;
    char *all, *dir, *path;
    mg_stat st;
    i32 i;
    if (!(vtf_fetch_wanted() && vtf_fetch_source(shader, count, strings, lengths))) h_shader_source(shader, count, strings, lengths);
    if (count <= 0 || !strings || !dump_shaders_wanted()) return;
    for (i = 0; i < count; i++)
        if (strings[i]) total += lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
    all = (char *)malloc(total + 1);
    if (!all) return;
    for (i = 0; i < count; i++) {
        if (!strings[i]) continue;
        n = lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
        memcpy(all + at, strings[i], n);
        at += n;
    }
    all[at] = 0;
    for (n = 0; n < at; n++) hash = (hash ^ (u8)all[n]) * 16777619u;
    dir = mg_sprintf("%s/shaders", megler_data_dir());
    path = mg_sprintf("%s/shaders/%08x.glsl", megler_data_dir(), (unsigned)hash);
    if (dir && path) {
        mg_path_mkdirs(dir);
        if (!mg_path_stat(path, &st, NULL)) mg_file_write_all(path, all, at);
    }
    /* (Shader 0: glCreateShader gave none, as on a lost context -- Subway Surfers' Unity after its device hung, 0.1.0.899.) */
    if (mg_atomic_add(&g_dump_lines, 1) < 4000)
        mg_info("gl: shader %u is given its source %08x (%u bytes): shaders/%08x.glsl%s", (unsigned)shader, (unsigned)hash, (unsigned)at, (unsigned)hash,
                shader ? "" : " (shader 0: none was made, the context may be lost)");
    free(dir);
    free(path);
    free(all);
}

static void w_attach_shader(u32 program, u32 shader)
{
    h_attach_shader(program, shader);
    if (mg_atomic_add(&g_dump_lines, 1) < 4000) mg_info("gl: program %u has shader %u", (unsigned)program, (unsigned)shader);
}

/*
 * Program binaries an app gives back (glProgramBinary, and the extension's glProgramBinaryOES), which ANGLE loads with no
 * shader source given at all: Unity keeps every program it linked in its shader cache (Android/data/<package>/cache/
 * UnityShaderCache) and, from the second start on, gives those binaries, so dump-shaders caught none of Subway Surfers'
 * programs before its device hung (0.1.0.899: the 18 sources it wrote were given after the loss, to shader 0). With
 * dump-shaders each binary given is written once into the data folder's shaders\<FNV-1a hash>.bin -- ANGLE's binary holds
 * the program's HLSL as text -- with a line saying whether ANGLE took it. And the flag no-program-binary refuses every one,
 * as a driver refuses the binaries of another driver after an update on Android (the link fails, GL_LINK_STATUS false, and
 * the app links the program from its sources again: Unity does, as every app that keeps binaries must), so that the sources
 * are given, dump-shaders writes them, and a program is drawn as linked in this run rather than as loaded.
 */
#define GL_PROGRAM_BINARY_ANGLE_ 0x93A6
typedef void (*fn_program_binary)(u32, u32, const void *, i32);
static fn_program_binary h_program_binary[2];
static const char *const k_program_binary_names[2] = { "glProgramBinary", "glProgramBinaryOES" };

static bool no_program_binary_wanted(void)
{
    if (g_no_program_binary < 0) g_no_program_binary = mg_flag("no-program-binary") ? 1 : 0;
    return g_no_program_binary > 0;
}

/*
 * And every binary given to an app (glGetProgramBinary) says which ANGLE made it, and one of another ANGLE is refused when
 * given back, as a driver refuses another driver's on Android after an update: its link fails and the app links the program
 * from its sources. ANGLE refuses a binary of another version of itself by the version string it starts with, but
 * gecko-w10m's build gives every ANGLE of Megler's the same one (ANGLE_PROGRAM_VERSION is made once from upstream's sources,
 * the commit hash unknown), so a binary kept under an older package's ANGLE -- before a patch of angle/ that changes what a
 * program is translated or compiled to, or under other angle-enable-* features -- was loaded by every later one as its own.
 * Unity keeps them for good (its shader cache): Subway Surfers drew with programs whichever ANGLE first ran it had linked.
 * So the first 16 bytes, that version, are given to the app crossed (XOR) with a key of this ANGLE's -- libGLESv2.dll's link
 * time and size, as angle.stamp has them for ANGLE's own cache, and the features turned on and off for the app's display --
 * and crossed back when given back: one of another ANGLE, or kept before this (its version plain), comes back as a version
 * ANGLE does not know, and is refused. Not where the process's OpenGL ES is Mesa's or a test's (no key).
 */
typedef void (*fn_get_program_binary)(u32, i32, i32 *, u32 *, void *);
static fn_get_program_binary h_get_program_binary[2];
static const char *const k_get_program_binary_names[2] = { "glGetProgramBinary", "glGetProgramBinaryOES" };

/* This ANGLE's key for its binaries (above); false where there is none. */
static bool binary_key(u8 key[16])
{
    static volatile i32 state;              /* 0 not made yet, 1 made, 2 none */
    static u8 made[16];
    if (!state) {
        const char *const *on = features_on();
        char text[600];
        size_t at, i;
        int round;
        if (!angle_dll_stamp(text, sizeof(text))) {
            state = 2;
            return false;
        }
        at = strlen(text);
        for (i = 0; on && on[i] && at < sizeof(text); i++) at += (size_t)snprintf(text + at, sizeof(text) - at, " +%s", on[i]);
        for (i = 0; k_app_features_off[i] && at < sizeof(text); i++) at += (size_t)snprintf(text + at, sizeof(text) - at, " -%s", k_app_features_off[i]);
        if (at > sizeof(text) - 1) at = sizeof(text) - 1;
        for (round = 0; round < 4; round++) {
            u32 hash = 2166136261u ^ (0x9E3779B9u * (u32)(round + 1));
            int b;
            for (i = 0; i < at; i++) hash = (hash ^ (u8)text[i]) * 16777619u;
            for (b = 0; b < 4; b++) {
                const u8 byte = (u8)(hash >> (8 * b));
                made[round * 4 + b] = byte ? byte : 0xA5;      /* none left plain */
            }
        }
        state = 1;
    }
    if (state != 1) return false;
    memcpy(key, made, 16);
    return true;
}

static void binary_cross(u8 *bytes, const u8 key[16])
{
    int i;
    for (i = 0; i < 16; i++) bytes[i] ^= key[i];
}

static void get_program_binary(int which, u32 program, i32 size, i32 *length, u32 *format, void *binary)
{
    /* (What ANGLE leaves alone it leaves alone here too: refused by its validation, neither is written.) */
    i32 got = -1;
    u32 fmt = 0xFFFFFFFFu;
    u8 key[16];
    h_get_program_binary[which](program, size, &got, &fmt, binary);
    if (length && got != -1) *length = got;
    if (format && fmt != 0xFFFFFFFFu) *format = fmt;
    if (binary && fmt == GL_PROGRAM_BINARY_ANGLE_ && got >= 16 && got <= size && binary_key(key)) binary_cross((u8 *)binary, key);
}

static void w_get_program_binary0(u32 program, i32 size, i32 *length, u32 *format, void *binary) { get_program_binary(0, program, size, length, format, binary); }
static void w_get_program_binary1(u32 program, i32 size, i32 *length, u32 *format, void *binary) { get_program_binary(1, program, size, length, format, binary); }

/* What became of a binary given (dump-shaders): written once, a line with ANGLE's answer. */
static void binary_said(u32 program, u32 format, const void *binary, i32 length, bool refused)
{
    fn_get_iv get = A(fn_get_iv, "glGetProgramiv");
    fn_get_log get_log = A(fn_get_log, "glGetProgramInfoLog");
    char log[300], *dir, *path;
    u32 hash = 2166136261u;
    i32 ok = 0, n = 0, i;
    mg_stat st;
    for (i = 0; binary && i < length; i++) hash = (hash ^ ((const u8 *)binary)[i]) * 16777619u;
    dir = mg_sprintf("%s/shaders", megler_data_dir());
    path = mg_sprintf("%s/shaders/%08x.bin", megler_data_dir(), (unsigned)hash);
    if (dir && path && binary && length > 0) {
        mg_path_mkdirs(dir);
        if (!mg_path_stat(path, &st, NULL)) mg_file_write_all(path, binary, (size_t)length);
    }
    free(dir);
    free(path);
    log[0] = 0;
    if (get) get(program, 0x8B82, &ok);                  /* GL_LINK_STATUS: the binary loaded, waited for */
    if (!ok && get_log) get_log(program, (i32)sizeof(log) - 1, &n, log);
    log[n > 0 && n < (i32)sizeof(log) ? n : 0] = 0;
    if (mg_atomic_add(&g_dump_lines, 1) < 4000)
        mg_info("gl: program %u is given a binary %08x (%d bytes, format 0x%x): shaders/%08x.bin; %s%s", (unsigned)program, (unsigned)hash, (int)length,
                (unsigned)format, (unsigned)hash, ok ? "loaded" : refused ? "refused (the flag no-program-binary): the app is to link it from its sources" : "not loaded: ",
                ok || refused ? "" : log[0] ? log : "(no log)");
}

static void program_binary(int which, u32 program, u32 format, const void *binary, i32 length)
{
    static const u8 k_none[16] = { 0 };
    const bool refuse = no_program_binary_wanted() && format == GL_PROGRAM_BINARY_ANGLE_;
    /* (Refused: a binary whose version ANGLE does not know, 16 bytes of none -- its own answer then, link failed and why.) */
    const void *given = refuse ? (const void *)k_none : binary;
    const i32 given_length = refuse ? (i32)sizeof(k_none) : length;
    u8 key[16], *plain = NULL;
    if (!refuse && format == GL_PROGRAM_BINARY_ANGLE_ && binary && length >= 16 && binary_key(key) && (plain = (u8 *)malloc((size_t)length)) != NULL) {
        /* Crossed back with this ANGLE's key: its own version again, or, from another ANGLE, none (no hex digits, as ANGLE's are). */
        bool version = true;
        int i;
        memcpy(plain, binary, (size_t)length);
        binary_cross(plain, key);
        given = plain;
        for (i = 0; i < 16; i++)
            if (!((plain[i] >= '0' && plain[i] <= '9') || (plain[i] >= 'a' && plain[i] <= 'f'))) version = false;
        if (!version) {
            i32 n = mg_atomic_add(&g_binary_foreign, 1);
            if (n == 1 || n == 10 || n % 100 == 0)
                mg_info("gl: %d program binar%s of another ANGLE refused (or kept before Megler marked them): the app links them from their sources", (int)n,
                        n == 1 ? "y" : "ies");
        }
    }
    h_program_binary[which](program, format, given, given_length);
    if (refuse) {
        i32 n = mg_atomic_add(&g_binary_refused, 1);
        if (n == 1 || n == 10 || n % 100 == 0)
            mg_info("gl: %d program binar%s refused (the flag no-program-binary): the app links them from their sources", (int)n, n == 1 ? "y" : "ies");
    }
    /* (Written as ANGLE was given it, its own version first.) */
    if (dump_shaders_wanted()) binary_said(program, format, plain ? plain : binary, length, refuse);
    free(plain);
}

static void w_program_binary0(u32 program, u32 format, const void *binary, i32 length) { program_binary(0, program, format, binary, length); }
static void w_program_binary1(u32 program, u32 format, const void *binary, i32 length) { program_binary(1, program, format, binary, length); }

static void *resolve(const char *name)
{
    size_t i;
    if (!mg_egl_is_gl_name(name)) return NULL;
    /* (Where mg_gltex.c finds what it calls itself: again after the tests' mg_gltex_reset.) */
    if (!mg_gltex_hosted()) mg_gltex_set_host(angle);
    if (name[0] == 'e') {
        for (i = 0; g_egl_overrides[i].name; i++)
            if (!strcmp(g_egl_overrides[i].name, name)) return g_egl_overrides[i].addr;
        return angle(name);
    }
    name = mg_egl_as_angle_has_it(name);
    if (trace_draws_wanted() && !strncmp(name, "glDraw", 6)) {
        void *wrapped = td_wrap(name);
        if (wrapped) return wrapped;
    }
#if MG_GUEST_CODE
    /* (The flag gl-census: draws, vertex formats and buffers' uploads counted, census_wrap.) */
    if (census_wanted()) {
        void *wrapped = census_wrap(name);
        if (wrapped) return wrapped;
    }
#endif
    if (trace_params_wanted() && !strcmp(name, "glSamplerParameteri")) {
        if (!h_sampler_parameteri) h_sampler_parameteri = (fn_param_i)angle(name);
        return h_sampler_parameteri ? (void *)w_sampler_parameteri : NULL;
    }
    if (trace_params_wanted() && !strcmp(name, "glTexParameteri")) {
        if (!h_tex_parameteri) h_tex_parameteri = (fn_param_i)angle(name);
        return h_tex_parameteri ? (void *)w_tex_parameteri : NULL;
    }
    if ((dump_shaders_wanted() || vtf_fetch_wanted()) && !strcmp(name, "glShaderSource")) {
        if (!h_shader_source) h_shader_source = (fn_shader_source)angle(name);
        return h_shader_source ? (void *)w_shader_source : NULL;
    }
    if (dump_shaders_wanted() && !strcmp(name, "glAttachShader")) {
        if (!h_attach_shader) h_attach_shader = (fn_attach_shader)angle(name);
        return h_attach_shader ? (void *)w_attach_shader : NULL;
    }
    /* (Program binaries marked as this ANGLE's, and given back crossed again: binary_key.) */
    for (i = 0; i < 2; i++) {
        static void *const k_wrappers[2] = { (void *)w_program_binary0, (void *)w_program_binary1 };
        static void *const k_get_wrappers[2] = { (void *)w_get_program_binary0, (void *)w_get_program_binary1 };
        if (!strcmp(name, k_program_binary_names[i])) {
            if (!h_program_binary[i]) h_program_binary[i] = (fn_program_binary)angle(name);
            return h_program_binary[i] ? k_wrappers[i] : NULL;
        }
        if (!strcmp(name, k_get_program_binary_names[i])) {
            if (!h_get_program_binary[i]) h_get_program_binary[i] = (fn_get_program_binary)angle(name);
            return h_get_program_binary[i] ? k_get_wrappers[i] : NULL;
        }
    }
    if ((gl_errors_wanted() || shader_time_wanted()) && !strcmp(name, "glCompileShader")) {
        if (!h_compile_shader) h_compile_shader = (fn_gl_uint)angle(name);
        return h_compile_shader ? (void *)w_compile_shader : NULL;
    }
    if ((gl_errors_wanted() || shader_time_wanted()) && !strcmp(name, "glLinkProgram")) {
        if (!h_link_program) h_link_program = (fn_gl_uint)angle(name);
        return h_link_program ? (void *)w_link_program : NULL;
    }
    /* (What the WebView's Chromium is told of the extensions on a display of OpenGL ES 2: w_get_string.) */
    if (!strcmp(name, "glGetString")) return angle(name) ? (void *)w_get_string : NULL;
    /* (A context that says it was reset is said in the log: reset_said.) */
    for (i = 0; i < MG_COUNT(k_reset_status); i++) {
        if (strcmp(name, k_reset_status[i])) continue;
        if (!h_reset_status[i]) h_reset_status[i] = (fn_gl_reset_status)angle(name);
        return h_reset_status[i] ? k_reset_status_wrappers[i] : NULL;
    }
    /* (And a GL_OUT_OF_MEMORY the app is told: w_get_error.) */
    if (!strcmp(name, "glGetError")) {
        if (!h_get_error) h_get_error = (fn_gl_get_error)angle(name);
        return h_get_error ? (void *)w_get_error : NULL;
    }
#if MG_GUEST_SOFTFP
    for (i = 0; i < MG_COUNT(g_adapters); i++) {
        void *host;
        if (strcmp(g_adapters[i].name, name)) continue;
        /* ANGLE may not have it (an OpenGL ES 1 function): then the guest gets "no such function", not an adapter to nothing. */
        host = angle(name);
        if (!host) return NULL;
        /*
         * (Set again where it differs, as mg_gl_adapters.c's are on x86: a test that gives the core another OpenGL ES,
         * mg_egl_set_provider. Kept from the first one asked, a library loaded later called the first OpenGL ES's
         * function: the tests' DAVA loop, run after the app test's stand-in, had its glClearColor go to that one, and its
         * frames in mg_gl_standin.c cleared to nothing.)
         */
        if (*g_adapters[i].host != host) *g_adapters[i].host = host;
        return g_adapters[i].wrapper;
    }
#endif
    return mg_gltex_wrap(name, image_target_wrap(name, angle(name)));
}

/* ------------------------------------------------- tracing the app's GL calls
 *
 * The flag "trace-gl": every EGL and GLES function the app is given goes
 * through a few generated instructions that put its name in the trace
 * (mg_base.c) before going on to the function. Which call came last before
 * something went wrong is then in the crash report. Each of these thunks has
 * a page of its own: a page is written and then made executable for good, and
 * one that other threads are already running through is never touched again.
 */
#if MG_HOST_ARM32
static struct {
    const char *name;
    void *thunk;
    u8 kind;                           /* which arguments are worth writing down: see gl_called */
} g_traced[1024];
static int g_traced_count;
static u8 *g_thunk_block;
static u32 g_thunk_block_used;
static mg_lock g_thunk_lock = MG_LOCK_INIT;

/*
 * `saved` is what the thunk pushed: r0-r3, r4 and lr, and above them the
 * caller's stack, where the fifth argument onwards is. The calls that take
 * memory say how much, and what the adapter's own count stands at.
 */
static void gl_called(u32 id, const u32 *saved)
{
    const char *name = g_traced[id].name;
    u32 budget = 0, used = 0;
    static volatile i32 removed_said;
    /* The device going away is found out at the next call: the one before this did it, or something outside the app. */
    if (!removed_said && mg_host_d3d11_removed_reason(g_d3d_device) && !mg_atomic_xchg(&removed_said, 1)) {
        mg_trace("the Direct3D device is gone (0x%x), found before gl %s", (unsigned)mg_host_d3d11_removed_reason(g_d3d_device), name);
        mg_err("egl: the Direct3D device has been removed (0x%x); it was found gone before %s", (unsigned)mg_host_d3d11_removed_reason(g_d3d_device), name);
    }
    switch (g_traced[id].kind) {
    case 1:         /* glTexStorage2D(target, levels, format, width, height) */
        mg_host_gpu_memory(g_d3d_device, &budget, &used);
        mg_trace("gl %s levels %u format 0x%x %ux%u; graphics memory %u of %u MB", name, saved[1], saved[2], saved[3], saved[6], used, budget);
        break;
    case 2:         /* glTexImage2D / glCompressedTexImage2D(target, level, format, width, height, ...) */
        mg_host_gpu_memory(g_d3d_device, &budget, &used);
        mg_trace("gl %s level %u format 0x%x %ux%u; graphics memory %u of %u MB", name, saved[1], saved[2], saved[3], saved[6], used, budget);
        break;
    case 3:         /* glCompressedTexSubImage2D(target, level, x, y, width, height, format, size, data) */
        mg_trace("gl %s level %u %ux%u format 0x%x, %u bytes", name, saved[1], saved[6], saved[7], saved[8], saved[9]);
        break;
    case 4:         /* glRenderbufferStorage(target, format, width, height) */
        mg_trace("gl %s format 0x%x %ux%u", name, saved[1], saved[2], saved[3]);
        break;
    case 5:         /* glRenderbufferStorageMultisample(target, samples, format, width, height) */
        mg_trace("gl %s x%u format 0x%x %ux%u", name, saved[1], saved[2], saved[3], saved[6]);
        break;
    case 6:         /* glBufferData(target, size, data, usage) */
        mg_trace("gl %s %u bytes", name, saved[1]);
        break;
    /*
     * What a framebuffer is made of and drawn to, with the names in it: which one is bound, what is attached where, which
     * draw buffers are on, what is deleted. A draw that ANGLE ends on (Framebuffer11::markAttachmentsDirty, Yandex Maps and
     * HERE WeGo, packages 498 to 501) is read against them.
     */
    case 7:         /* glBindFramebuffer(target, framebuffer) */
        mg_trace("gl %s 0x%x %u", name, saved[0], saved[1]);
        break;
    case 8:         /* glFramebufferTexture2D(target, attachment, textarget, texture, level) */
        mg_trace("gl %s 0x%x attachment 0x%x textarget 0x%x texture %u level %u", name, saved[0], saved[1], saved[2], saved[3], saved[6]);
        break;
    case 9:         /* glFramebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer) */
        mg_trace("gl %s 0x%x attachment 0x%x renderbuffer %u", name, saved[0], saved[1], saved[3]);
        break;
    case 10: {      /* glDrawBuffers(n, bufs); glDeleteTextures, glDeleteFramebuffers, glDeleteRenderbuffers(n, names) */
        const u32 *v = (const u32 *)(mg_addr)saved[1];
        u32 n = saved[0];
        if (!v || n == 0) mg_trace("gl %s %u", name, n);
        else if (n == 1) mg_trace("gl %s 1: 0x%x", name, v[0]);
        else if (n == 2) mg_trace("gl %s 2: 0x%x 0x%x", name, v[0], v[1]);
        else if (n == 3) mg_trace("gl %s 3: 0x%x 0x%x 0x%x", name, v[0], v[1], v[2]);
        else mg_trace("gl %s %u: 0x%x 0x%x 0x%x 0x%x ...", name, n, v[0], v[1], v[2], v[3]);
        break;
    }
    case 11: {      /* glInvalidateFramebuffer(target, n, attachments), glDiscardFramebufferEXT */
        const u32 *v = (const u32 *)(mg_addr)saved[2];
        if (!v || saved[1] == 0) mg_trace("gl %s 0x%x %u", name, saved[0], saved[1]);
        else if (saved[1] == 1) mg_trace("gl %s 0x%x 1: 0x%x", name, saved[0], v[0]);
        else mg_trace("gl %s 0x%x %u: 0x%x 0x%x ...", name, saved[0], saved[1], v[0], v[1]);
        break;
    }
    case 12:        /* glFramebufferTextureLayer(target, attachment, texture, level, layer) */
        mg_trace("gl %s 0x%x attachment 0x%x texture %u level %u layer %u", name, saved[0], saved[1], saved[2], saved[3], saved[6]);
        break;
    case 13:        /* glBindRenderbuffer(target, renderbuffer); glReadBuffer(src) */
        mg_trace("gl %s 0x%x %u", name, saved[0], saved[1]);
        break;
    default:
        mg_trace("gl %s", name);
        break;
    }
}

static u8 gl_kind(const char *name)
{
    if (!strcmp(name, "glTexStorage2D")) return 1;
    if (!strcmp(name, "glTexImage2D") || !strcmp(name, "glCompressedTexImage2D")) return 2;
    if (!strcmp(name, "glCompressedTexSubImage2D")) return 3;
    if (!strcmp(name, "glRenderbufferStorage")) return 4;
    if (!strcmp(name, "glRenderbufferStorageMultisample")) return 5;
    if (!strcmp(name, "glBufferData")) return 6;
    if (!strcmp(name, "glBindFramebuffer")) return 7;
    if (!strcmp(name, "glFramebufferTexture2D")) return 8;
    if (!strcmp(name, "glFramebufferRenderbuffer")) return 9;
    if (!strcmp(name, "glDrawBuffers") || !strcmp(name, "glDrawBuffersEXT") || !strcmp(name, "glDeleteTextures") || !strcmp(name, "glDeleteFramebuffers")
        || !strcmp(name, "glDeleteRenderbuffers"))
        return 10;
    if (!strcmp(name, "glInvalidateFramebuffer") || !strcmp(name, "glDiscardFramebufferEXT")) return 11;
    if (!strcmp(name, "glFramebufferTextureLayer")) return 12;
    if (!strcmp(name, "glBindRenderbuffer") || !strcmp(name, "glReadBuffer")) return 13;
    return 0;
}

static void *traced(const char *name, void *target)
{
    static const u16 code[] = {
        0xB51F,             /* push {r0-r4, lr}: six words, the stack stays a multiple of eight */
        0x4669,             /* mov r1, sp: what was pushed, and the caller's stack above it */
        0x4803,             /* ldr r0, [pc, #12]: which function */
        0x4C04,             /* ldr r4, [pc, #16]: gl_called */
        0x47A0,             /* blx r4 */
        0xE8BD, 0x401F,     /* pop {r0-r4, lr} */
        0xBF00,             /* nop: the next instruction and the words after it on a multiple of four */
        0xF8DF, 0xF008,     /* ldr pc, [pc, #8]: the function itself, with the arguments as they came */
    };
    u8 *p;
    u32 words[3];
    int i;
    if (!target) return NULL;
    mg_lock_acquire(&g_thunk_lock);
    for (i = 0; i < g_traced_count; i++) {
        if (!strcmp(g_traced[i].name, name)) {
            mg_lock_release(&g_thunk_lock);
            return g_traced[i].thunk;
        }
    }
    if (g_traced_count == (int)MG_COUNT(g_traced)) {
        mg_lock_release(&g_thunk_lock);
        return target;
    }
    if (!g_thunk_block || g_thunk_block_used + MG_PAGE > 65536) {
        g_thunk_block = (u8 *)mg_mem_alloc(65536);
        g_thunk_block_used = 0;
    }
    if (!g_thunk_block) {
        mg_lock_release(&g_thunk_lock);
        return target;
    }
    p = g_thunk_block + g_thunk_block_used;
    g_thunk_block_used += MG_PAGE;
    words[0] = (u32)g_traced_count;
    words[1] = (u32)(mg_addr)gl_called;
    words[2] = (u32)(mg_addr)target;
    memcpy(p, code, sizeof(code));
    memcpy(p + sizeof(code), words, sizeof(words));
    if (!mg_mem_protect(p, MG_PAGE, MG_PROT_RX)) {
        mg_lock_release(&g_thunk_lock);
        return target;
    }
    mg_icache_flush(p, MG_PAGE);
    g_traced[g_traced_count].name = mg_strdup(name);
    g_traced[g_traced_count].kind = gl_kind(name);
    g_traced[g_traced_count].thunk = (void *)((mg_addr)p | 1);
    g_traced_count++;
    mg_lock_release(&g_thunk_lock);
    return (void *)((mg_addr)p | 1);
}
#else
static void *traced(const char *name, void *target)
{
    (void)name;
    return target;
}
#endif

static void *resolve(const char *name);

void *mg_egl_resolve(const char *name)
{
    static int tracing = -1;
    void *fn = resolve(name);
    if (tracing < 0) tracing = mg_flag("trace-gl") ? 1 : 0;
    void *made = turn_thunk(name, tracing && fn ? traced(name, fn) : fn, false);
    /*
     * As the address guest code may call (mg_host_entry: on iOS, one that keeps the guest's r9 across the turn's thunk too).
     * The turn's thunk and the traced call are code made here, which mg_host_entry would take for no host function's and
     * give as they are: then iOS's OpenGL ES changed r9 under the app (a native activity's glue found GL_INVALID_ENUM,
     * 0x500, where it kept its condition variable's address, and broadcast it).
     */
    return made != fn ? mg_host_entry_made(made) : mg_host_entry(made);
}

void *mg_egl_host(const char *name)
{
    if (!mg_egl_is_gl_name(name)) return NULL;
    /* The EGL functions above take no floats: the same ones guests get. */
    if (name[0] == 'e') return turn_thunk(name, resolve(name), true);
    if (!mg_gltex_hosted()) mg_gltex_set_host(angle);
    return turn_thunk(name, mg_gltex_wrap(name, image_target_wrap(name, angle(name))), true);
#if !MG_MOBILE_GRAPHICS
}

bool mg_egl_get_native_fences(void *display, mg_egl_native_fences *fences)
{
    fn_query_string query = A(fn_query_string, "eglQueryString");
    const char *extensions = query && display ? query(display, EGL_EXTENSIONS) : NULL;
    memset(fences, 0, sizeof(*fences));
    if (!has_ext(extensions, "EGL_KHR_fence_sync")) return false;
    fences->create = (fn_create_sync)turn_thunk("eglCreateSyncKHR", angle("eglCreateSyncKHR"), true);
    fences->wait = (fn_client_wait)turn_thunk("eglClientWaitSyncKHR", angle("eglClientWaitSyncKHR"), true);
    fences->destroy = (fn_destroy_sync)turn_thunk("eglDestroySyncKHR", angle("eglDestroySyncKHR"), true);
    return fences->create && fences->wait && fences->destroy;
#endif
}

static u32 g_removed_set;   /* tests: a device removed for this reason (mg_egl_set_device_removed) */

void mg_egl_set_device_removed(u32 reason) { g_removed_set = reason; }

#ifdef MG_WP81
void *mg_egl_phone_device(void *display)
{
    return display == g_display ? g_d3d_device : NULL;
}

bool mg_egl_phone_fence(void *producer, void **current, void *previous)
{
    bool ok;
    turn_begin();
    ok = producer == g_d3d_device && mg_phone_fence_submit(producer, current, previous);
    turn_end();
    return ok;
}
#endif
u32 mg_egl_device_removed(void) { return g_removed_set ? g_removed_set : mg_host_d3d11_removed_reason(g_d3d_device); }

/*
 * ANGLE's Direct3D device removed -- a GPU hang the driver gave up on (DXGI_ERROR_DEVICE_HUNG), a reset -- as the app's swap is
 * to answer it: EGL_CONTEXT_LOST, as Android's EGL answers after a GPU reset. ANGLE says so itself for every call of its
 * own, but an app's window surface on a view is swapped by the layer, which hands the frame to the shell and never calls
 * ANGLE's eglSwapBuffers: Subway Surfers' Unity, its device hung by a draw at its main menu (HP Elite x3, 0.1.0.888), was
 * told its frames were shown, saw no loss, and linked every program after on the lost context, drawing only what it had
 * linked before. Mesa's device lost is told by mg_egl_lost. Said once.
 */
bool mg_egl_angle_lost(void)
{
    static volatile i32 said;
    u32 reason;
    if (!g_removed_set && (!g_d3d_device || mg_egl_is_mesa())) return false;
    reason = mg_egl_device_removed();
    if (!reason) return false;
    if (!mg_atomic_xchg(&said, 1))
        mg_warn("egl: ANGLE's Direct3D device has been removed (0x%x): the app's swaps are told EGL_CONTEXT_LOST from now on, as by Android's EGL after a "
                "GPU reset", (unsigned)reason);
    return true;
}

bool mg_egl_gpu_memory(u32 *used_mb, u32 *budget_mb) { return g_d3d_device && mg_host_gpu_memory(g_d3d_device, budget_mb, used_mb); }

/* ------------------------------------------------------ external textures */

static bool external_upload(u32 external, u32 *helper, void **image, int *helper_w, int *helper_h, const u8 *rgba, int w, int h)
{
    enum {
        TEXTURE_2D = 0x0DE1, TEXTURE_EXTERNAL = 0x8D65, BINDING_2D = 0x8069, BINDING_EXTERNAL = 0x8D67, UNPACK_BUFFER = 0x88EC,
        UNPACK_BUFFER_BINDING = 0x88EF, UNPACK_ROW_LENGTH = 0x0CF2, UNPACK_SKIP_ROWS = 0x0CF3, UNPACK_SKIP_PIXELS = 0x0CF4, UNPACK_ALIGNMENT = 0x0CF5,
        RGBA = 0x1908, UNSIGNED_BYTE = 0x1401, LINEAR = 0x2601, CLAMP_TO_EDGE = 0x812F, MIN_FILTER = 0x2801, MAG_FILTER = 0x2800, WRAP_S = 0x2802,
        WRAP_T = 0x2803, GL_TEXTURE_2D_KHR = 0x30B1, NONE = 0x3038
    };
    typedef void (*fn_get_integerv)(u32, i32 *);
    typedef void (*fn_gen)(i32, u32 *);
    typedef void (*fn_bind)(u32, u32);
    typedef void (*fn_param)(u32, u32, i32);
    typedef void (*fn_storei)(u32, i32);
    typedef void *(*fn_create_image)(EGLDisplay, EGLContext, u32, void *, const EGLint *);
    typedef EGLBoolean (*fn_destroy_image)(EGLDisplay, void *);
    typedef void (*fn_target)(u32, void *);
    typedef EGLContext (*fn_current_context)(void);
    typedef EGLDisplay (*fn_current_display)(void);
    typedef u32 (*fn_error)(void);
    fn_current_display current_display = A(fn_current_display, "eglGetCurrentDisplay");
    EGLDisplay d = current_display && current_display() ? current_display() : g_display;
    fn_get_integerv get = A(fn_get_integerv, "glGetIntegerv");
    fn_gen gen = A(fn_gen, "glGenTextures"), del = A(fn_gen, "glDeleteTextures");
    fn_bind bind = A(fn_bind, "glBindTexture"), bind_buffer = A(fn_bind, "glBindBuffer");
    fn_param param = A(fn_param, "glTexParameteri");
    fn_storei storei = A(fn_storei, "glPixelStorei");
    fn_image tex_image = A(fn_image, "glTexImage2D");
    fn_sub_image sub_image = A(fn_sub_image, "glTexSubImage2D");
    fn_create_image create_image = A(fn_create_image, "eglCreateImageKHR");
    fn_destroy_image destroy_image = A(fn_destroy_image, "eglDestroyImageKHR");
    fn_target target = A(fn_target, "glEGLImageTargetTexture2DOES");
    fn_current_context current = A(fn_current_context, "eglGetCurrentContext");
    fn_error error = A(fn_error, "glGetError");
    i32 was_2d = 0, was_external = 0, was_buffer = 0, was_row = 0, was_skip_rows = 0, was_skip_pixels = 0, was_alignment = 4;
    bool ok = true;
    if (!get || !gen || !bind || !param || !storei || !tex_image || !sub_image || !create_image || !target || !current || !rgba || w <= 0 || h <= 0) return false;
    get(BINDING_2D, &was_2d);
    get(UNPACK_BUFFER_BINDING, &was_buffer);
    get(UNPACK_ROW_LENGTH, &was_row);
    get(UNPACK_SKIP_ROWS, &was_skip_rows);
    get(UNPACK_SKIP_PIXELS, &was_skip_pixels);
    get(UNPACK_ALIGNMENT, &was_alignment);
    if (was_buffer && bind_buffer) bind_buffer(UNPACK_BUFFER, 0);
    storei(UNPACK_ROW_LENGTH, 0);
    storei(UNPACK_SKIP_ROWS, 0);
    storei(UNPACK_SKIP_PIXELS, 0);
    storei(UNPACK_ALIGNMENT, 4);
    if (!*helper || *helper_w != w || *helper_h != h) {
        static const EGLint none[] = { NONE };
        if (*image && destroy_image) destroy_image(d, *image);
        if (*helper && del) del(1, helper);
        *image = NULL;
        *helper = 0;
        gen(1, helper);
        bind(TEXTURE_2D, *helper);
        param(TEXTURE_2D, MIN_FILTER, LINEAR);
        param(TEXTURE_2D, MAG_FILTER, LINEAR);
        param(TEXTURE_2D, WRAP_S, CLAMP_TO_EDGE);
        param(TEXTURE_2D, WRAP_T, CLAMP_TO_EDGE);
        upload_single_level(tex_image, sub_image, RGBA, UNSIGNED_BYTE, w, h, rgba);
        *helper_w = w;
        *helper_h = h;
        *image = create_image(d, current(), GL_TEXTURE_2D_KHR, (void *)(mg_addr)*helper, none);
        if (*image) {
            get(BINDING_EXTERNAL, &was_external);
            bind(TEXTURE_EXTERNAL, external);
            target(TEXTURE_EXTERNAL, *image);
            bind(TEXTURE_EXTERNAL, (u32)was_external);
        } else {
            mg_warn("egl: no image of a %dx%d texture for a film (EGL error 0x%x); the film stays black", w, h,
                    (unsigned)(A(fn_get_error, "eglGetError") ? A(fn_get_error, "eglGetError")() : 0));
            ok = false;
        }
    } else {
        bind(TEXTURE_2D, *helper);
        sub_image(TEXTURE_2D, 0, 0, 0, w, h, RGBA, UNSIGNED_BYTE, rgba);
    }
    if (error) {
        u32 e = error();
        if (e) {
            mg_note_once("egl: putting a film's frame on a texture gave OpenGL error 0x%x", (unsigned)e);
            ok = false;
        }
    }
    bind(TEXTURE_2D, (u32)was_2d);
    storei(UNPACK_ROW_LENGTH, was_row);
    storei(UNPACK_SKIP_ROWS, was_skip_rows);
    storei(UNPACK_SKIP_PIXELS, was_skip_pixels);
    storei(UNPACK_ALIGNMENT, was_alignment);
    if (was_buffer && bind_buffer) bind_buffer(UNPACK_BUFFER, (u32)was_buffer);
    return ok;
}

bool mg_egl_external_upload(u32 external, u32 *helper, void **image, int *helper_w, int *helper_h, const u8 *rgba, int w, int h)
{
    bool ok;
    turn_begin();
    ok = external_upload(external, helper, image, helper_w, helper_h, rgba, w, h);
    turn_end();
    return ok;
}

bool mg_egl_external_upload_flushed(u32 external, u32 *helper, void **image, int *helper_w, int *helper_h, const u8 *rgba, int w, int h)
{
    typedef void (*fn_flush)(void);
    fn_flush flush = A(fn_flush, "glFlush");
    bool ok;
    turn_begin();
    ok = external_upload(external, helper, image, helper_w, helper_h, rgba, w, h);
    if (flush) flush();
    turn_end();
    return ok;
}

void mg_egl_external_forget(u32 *helper, void **image)
{
    typedef EGLBoolean (*fn_destroy_image)(EGLDisplay, void *);
    typedef EGLDisplay (*fn_current_display)(void);
    typedef void (*fn_del)(i32, const u32 *);
    fn_destroy_image destroy_image = A(fn_destroy_image, "eglDestroyImageKHR");
    fn_current_display current_display = A(fn_current_display, "eglGetCurrentDisplay");
    fn_del del = A(fn_del, "glDeleteTextures");
    turn_begin();
    if (*image && destroy_image) destroy_image(current_display && current_display() ? current_display() : g_display, *image);
    if (*helper && del) del(1, helper);
    turn_end();
    *image = NULL;
    *helper = 0;
}

/* ---------------------------------------------------------- draw checks */

/*
 * What this OpenGL ES 3 draws from formats a game's textures and shadows are in, checked by drawing them and reading
 * back, with a context current (the probe's, the Windows tests'): the 16-bit texel formats -- RGBA4444, RGB565,
 * RGBA5551, which ANGLE over Direct3D 11 keeps in B4G4R4A4, B5G6R5 and B5G5R5A1 where the driver says it can -- each a
 * texture of 2x2 texels of known colours, drawn texel for pixel into RGBA8 and compared (RGBA8 itself first, to tell
 * the check's own failing from a format's); and a shadow map's depth array, as World of Tanks Blitz's cascades have it
 * (sampler2DArrayShadow): three layers of DEPTH_COMPONENT16, 24, 32F and DEPTH24_STENCIL8, each cleared to its own
 * depth through glFramebufferTextureLayer, one half of the middle one drawn nearer, then compared with
 * GL_COMPARE_REF_TO_TEXTURE and GL_LEQUAL. A line for each, "right" or "WRONG" with what came back; the number wrong,
 * -1 where it could not be drawn at all. The hangar's ground of World of Tanks Blitz drew black on the HP Elite x3's
 * ANGLE (0.1.0.836), its RGBA4444 tile textures and its cascades under it: the probe says which, on the phone.
 */
typedef struct dc_gl {
    void (*GenTextures)(i32, u32 *);
    void (*DeleteTextures)(i32, const u32 *);
    void (*BindTexture)(u32, u32);
    void (*TexImage2D)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
    void (*CompressedTexImage2D)(u32, i32, u32, i32, i32, i32, i32, const void *);
    void (*TexImage3D)(u32, i32, i32, i32, i32, i32, i32, u32, u32, const void *);
    void (*TexParameteri)(u32, u32, i32);
    void (*GenFramebuffers)(i32, u32 *);
    void (*DeleteFramebuffers)(i32, const u32 *);
    void (*BindFramebuffer)(u32, u32);
    void (*FramebufferTexture2D)(u32, u32, u32, u32, i32);
    void (*FramebufferTextureLayer)(u32, u32, u32, i32, i32);
    u32 (*CheckFramebufferStatus)(u32);
    void (*DrawBuffers)(i32, const u32 *);
    void (*Viewport)(i32, i32, i32, i32);
    void (*ClearColor)(float, float, float, float);
    void (*ClearDepthf)(float);
    void (*Clear)(u32);
    void (*Enable)(u32);
    void (*Disable)(u32);
    void (*DepthFunc)(u32);
    void (*DepthMask)(u8);
    u32 (*CreateShader)(u32);
    void (*ShaderSource)(u32, i32, const char *const *, const i32 *);
    void (*CompileShader)(u32);
    u32 (*CreateProgram)(void);
    void (*AttachShader)(u32, u32);
    void (*BindAttribLocation)(u32, u32, const char *);
    void (*LinkProgram)(u32);
    void (*GetProgramiv)(u32, u32, i32 *);
    void (*UseProgram)(u32);
    void (*DeleteProgram)(u32);
    void (*DeleteShader)(u32);
    i32 (*GetUniformLocation)(u32, const char *);
    void (*Uniform1f)(i32, float);
    void (*Uniform1i)(i32, i32);
    void (*ActiveTexture)(u32);
    void (*GenBuffers)(i32, u32 *);
    void (*DeleteBuffers)(i32, const u32 *);
    void (*BindBuffer)(u32, u32);
    void (*BufferData)(u32, intptr_t, const void *, u32);
    void (*VertexAttribPointer)(u32, i32, u32, u8, i32, const void *);
    void (*EnableVertexAttribArray)(u32);
    void (*DisableVertexAttribArray)(u32);
    void (*DrawArrays)(u32, i32, i32);
    void (*ReadPixels)(i32, i32, i32, i32, u32, u32, void *);
    void (*PixelStorei)(u32, i32);
    u32 (*GetError)(void);
    void (*GenSamplers)(i32, u32 *);
    void (*DeleteSamplers)(i32, const u32 *);
    void (*BindSampler)(u32, u32);
    void (*SamplerParameteri)(u32, u32, i32);
    void (*Uniform2f)(i32, float, float);
    void (*Uniform4fv)(i32, i32, const float *);
    void (*GetShaderiv)(u32, u32, i32 *);
    void (*GetShaderInfoLog)(u32, i32, i32 *, char *);
    void (*VertexAttribDivisor)(u32, u32);
    void (*DrawElementsInstanced)(u32, i32, u32, const void *, i32);
    void (*VertexAttrib4f)(u32, float, float, float, float);
    void (*DrawElements)(u32, i32, u32, const void *);
    void (*GenRenderbuffers)(i32, u32 *);
    void (*DeleteRenderbuffers)(i32, const u32 *);
    void (*BindRenderbuffer)(u32, u32);
    void (*RenderbufferStorage)(u32, u32, i32, i32);
    void (*FramebufferRenderbuffer)(u32, u32, u32, u32);
    void (*CullFace)(u32);
    void (*FrontFace)(u32);
    void (*BufferSubData)(u32, intptr_t, intptr_t, const void *);
    void *(*MapBufferRange)(u32, intptr_t, intptr_t, u32);
    void (*FlushMappedBufferRange)(u32, intptr_t, intptr_t);
    u8 (*UnmapBuffer)(u32);
} dc_gl;

static const char *const k_dc_names[] = {
    "glGenTextures", "glDeleteTextures", "glBindTexture", "glTexImage2D", "glCompressedTexImage2D", "glTexImage3D", "glTexParameteri", "glGenFramebuffers",
    "glDeleteFramebuffers", "glBindFramebuffer", "glFramebufferTexture2D", "glFramebufferTextureLayer", "glCheckFramebufferStatus",
    "glDrawBuffers", "glViewport", "glClearColor", "glClearDepthf", "glClear", "glEnable", "glDisable", "glDepthFunc", "glDepthMask",
    "glCreateShader", "glShaderSource", "glCompileShader", "glCreateProgram", "glAttachShader", "glBindAttribLocation", "glLinkProgram",
    "glGetProgramiv", "glUseProgram", "glDeleteProgram", "glDeleteShader", "glGetUniformLocation", "glUniform1f", "glUniform1i",
    "glActiveTexture", "glGenBuffers", "glDeleteBuffers", "glBindBuffer", "glBufferData", "glVertexAttribPointer",
    "glEnableVertexAttribArray", "glDisableVertexAttribArray", "glDrawArrays", "glReadPixels", "glPixelStorei", "glGetError",
    "glGenSamplers", "glDeleteSamplers", "glBindSampler", "glSamplerParameteri",
    "glUniform2f", "glUniform4fv", "glGetShaderiv", "glGetShaderInfoLog", "glVertexAttribDivisor", "glDrawElementsInstanced",
    "glVertexAttrib4f", "glDrawElements", "glGenRenderbuffers", "glDeleteRenderbuffers", "glBindRenderbuffer", "glRenderbufferStorage",
    "glFramebufferRenderbuffer", "glCullFace", "glFrontFace", "glBufferSubData", "glMapBufferRange", "glFlushMappedBufferRange",
    "glUnmapBuffer",
};

/* A program of OpenGL ES 3.00 from its two shaders, the attribute "p" at 0; 0 where it does not link. */
static u32 dc_program(const dc_gl *g, const char *vs, const char *fs)
{
    u32 v = g->CreateShader(0x8B31), f = g->CreateShader(0x8B30), p;
    i32 linked = 0;
    g->ShaderSource(v, 1, &vs, NULL);
    g->ShaderSource(f, 1, &fs, NULL);
    g->CompileShader(v);
    g->CompileShader(f);
    p = g->CreateProgram();
    g->AttachShader(p, v);
    g->AttachShader(p, f);
    g->BindAttribLocation(p, 0, "p");
    g->LinkProgram(p);
    g->GetProgramiv(p, 0x8B82, &linked);
    g->DeleteShader(v);
    g->DeleteShader(f);
    if (linked) return p;
    g->DeleteProgram(p);
    return 0;
}

/* Two triangles over x from x0 to x1, the whole height, with the program in use. */
static void dc_quad(const dc_gl *g, u32 buffer, float x0, float x1)
{
    const float quad[12] = { x0, -1, x1, -1, x1, 1, x0, -1, x1, 1, x0, 1 };
    g->BindBuffer(0x8892, buffer);
    g->BufferData(0x8892, (intptr_t)sizeof(quad), quad, 0x88E8);
    g->VertexAttribPointer(0, 2, 0x1406, 0, 0, NULL);
    g->EnableVertexAttribArray(0);
    g->DrawArrays(0x0004, 0, 6);
    g->DisableVertexAttribArray(0);
    g->BindBuffer(0x8892, 0);
}

/*
 * The landscape check: World of Tanks Blitz's hangar ground drawn as the game draws it, which came out black on the HP
 * Elite x3's ANGLE with no GL error while the game's own shader and textures draw it on a PC's ANGLE. Four textures of
 * the kinds the game gives (Materials/Shaders/Landscape/tilemask-fp.sl, its non-PBR variant with height blending):
 * a mask of 512x512 and a colour map of 1024x1024 with light in its alpha, both ASTC (one colour a block) decoded here
 * and packed as DXT5 level by level as mg_gltex.c does an app's, and two tile textures of 256x256 RGBA4444, every level
 * down to 1x1, trilinear, repeated. Drawn through a fragment shader of the same arithmetic -- or the game's own, where
 * the data folder's probe-draw\fs.glsl has it (dump-shaders writes it: shaders\aefb7999.glsl in 11.22), or its root's
 * probe-draw-fs.glsl, and with the uniform values of probe-draw\uniforms.txt or probe-draw-uniforms.txt where there is
 * one ("FP_Buffer0" and 28 numbers, "fog" and 4) -- into four quarters of 256x256, the tiled coordinates 1, 8, 64 and
 * 512 times; then again with the output each of its terms in turn. A line for each: "right", or "BLACK" where every
 * quarter came out black (each term is far from black in these textures), with the quarters' means; and where the
 * shader or the values were given, pictures into probe-draw\. The folder is made here if it is not there: the Device
 * Portal of a W10M phone uploads into a folder but makes none (POST /api/filesystem/apps/folder: 404, HP Elite x3).
 */
static const char k_land_vs[] = "#version 300 es\nin vec2 p; uniform vec2 tiling; uniform vec4 fog;\n"
                                "out highp vec2 var_texCoord; out highp vec2 var_texCoordTiled; out highp vec4 var_varFog;\n"
                                "void main() { var_texCoord = p * 0.5 + 0.5; var_texCoordTiled = var_texCoord * tiling; var_varFog = fog;"
                                " gl_Position = vec4(p, 0.0, 1.0); }";
static const char k_land_fs[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "in highp vec2 var_texCoord;\n"
    "in highp vec2 var_texCoordTiled;\n"
    "in highp vec4 var_varFog;\n"
    "layout(location = 0) out vec4 out_FragColor0;\n"
    "uniform lowp sampler2D FragmentTexture0;\n"
    "uniform lowp sampler2D FragmentTexture1;\n"
    "uniform lowp sampler2D FragmentTexture2;\n"
    "uniform lowp sampler2D FragmentTexture3;\n"
    "uniform highp vec4 FP_Buffer0[7];\n"
    "void main()\n"
    "{\n"
    "    mediump vec4 mask = vec4(texture(FragmentTexture0, var_texCoord));\n"
    "    mediump vec4 colorMapFetch = vec4(texture(FragmentTexture3, var_texCoord));\n"
    "    mediump vec3 shadowColor = colorMapFetch.rgb * colorMapFetch.a;\n"
    "    mediump vec4 tileColor = vec4(texture(FragmentTexture2, var_texCoordTiled));\n"
    "    mediump vec4 hMap = vec4(texture(FragmentTexture1, var_texCoordTiled));\n"
    "    mediump vec4 mask2 = clamp(FP_Buffer0[0].w * (mask * 2.0 - vec4(1.0)) + hMap * FP_Buffer0[4] + FP_Buffer0[5], 0.0, 1.0);\n"
    "    mediump vec4 top = vec4(max(max(mask2.x, mask2.y), max(mask2.z, mask2.w))) - FP_Buffer0[6];\n"
    "    mediump vec4 b = max(mask2 - top, vec4(0.001));\n"
    "    mediump vec3 blend = (tileColor.r * FP_Buffer0[0].xyz * b.x + tileColor.g * FP_Buffer0[1].xyz * b.y +\n"
    "                          tileColor.b * FP_Buffer0[2].xyz * b.z + tileColor.a * FP_Buffer0[3].xyz * b.w) / (b.x + b.y + b.z + b.w);\n"
    "    mediump vec4 outColor = vec4(1.0);\n"
    "    outColor.rgb = blend * shadowColor * 2.0;\n"
    "    outColor.rgb = mix(outColor.rgb, var_varFog.rgb, vec3(var_varFog.a));\n"
    "    (out_FragColor0 = vec4(outColor));\n"
    "}\n";

/* A level's pixels made from the one above it, 2x2 averaged (an odd edge repeated). */
static void land_halve(const u8 *in, u32 w, u32 h, u8 *out)
{
    u32 ow = w > 1 ? w / 2 : 1, oh = h > 1 ? h / 2 : 1, x, y, c;
    for (y = 0; y < oh; y++)
        for (x = 0; x < ow; x++)
            for (c = 0; c < 4; c++) {
                u32 x0 = x * 2 < w ? x * 2 : w - 1, x1 = x * 2 + 1 < w ? x * 2 + 1 : w - 1;
                u32 y0 = y * 2 < h ? y * 2 : h - 1, y1 = y * 2 + 1 < h ? y * 2 + 1 : h - 1;
                out[(y * ow + x) * 4 + c] = (u8)((in[(y0 * w + x0) * 4 + c] + in[(y0 * w + x1) * 4 + c] + in[(y1 * w + x0) * 4 + c] +
                                                  in[(y1 * w + x1) * 4 + c] + 2) / 4);
            }
}

/*
 * A texture of `size` square as the game gives it: kind 0 ASTC of the footprint fw x fh, one colour a block (k = 0 the
 * mask, 1 the colour map), decoded and packed as DXT5 level by level; kind 1 RGBA4444 (k = 2 the tile heights, 3 the
 * tiles). Every level down to 1x1, trilinear, repeated or clamped. 0 where there was no memory.
 */
static u32 land_texture(const dc_gl *g, int k, u32 size, u32 fw, u32 fh, bool repeat)
{
    u32 bw = fw ? (size + fw - 1) / fw : 0, bh = fh ? (size + fh - 1) / fh : 0, x, y, w = size, level = 0, tex = 0;
    u8 *rgba = (u8 *)malloc((size_t)size * size * 4), *next = (u8 *)malloc((size_t)size * size * 2), *astc = NULL, *out = NULL;
    bool ok = rgba && next;
    if (ok && k < 2) {
        astc = (u8 *)malloc((size_t)bw * bh * 16);
        out = (u8 *)malloc(mg_gltex_dxt5_size(size, size));
        ok = astc && out;
        for (y = 0; ok && y < bh; y++)
            for (x = 0; x < bw; x++) {
                u8 *b = astc + ((size_t)y * bw + x) * 16;
                u8 c[4];
                if (k == 0) {
                    c[0] = (u8)(40 + (x * 37 + y * 11) % 180);
                    c[1] = (u8)(30 + (x * 13 + y * 29) % 160);
                    c[2] = (u8)(20 + (x * 7 + y * 41) % 140);
                    c[3] = (u8)(10 + (x + y) % 20);
                } else {
                    c[0] = (u8)(100 + (x * 97) % 120);
                    c[1] = (u8)(90 + (y * 53) % 120);
                    c[2] = (u8)(60 + ((x + y) * 31) % 100);
                    c[3] = (u8)(120 + (x * y) % 130);
                }
                b[0] = 0xFC;
                b[1] = 0xFD;
                memset(b + 2, 0xFF, 6);
                b[8] = b[9] = c[0];
                b[10] = b[11] = c[1];
                b[12] = b[13] = c[2];
                b[14] = b[15] = c[3];
            }
        if (ok) ok = mg_astc_image(0x93B0 + (fw == 5 ? 2 : 4), astc, size, size, rgba, (size_t)size * 4);
    } else if (ok) {
        for (y = 0; y < size; y++)
            for (x = 0; x < size; x++) {
                u8 *px = rgba + ((size_t)y * size + x) * 4;
                u32 v = (x * 7 + y * 3) ^ (k == 2 ? x * y : x + y * 5);
                px[0] = (u8)(48 + (v * 5) % 200);
                px[1] = (u8)(48 + (v * 11) % 200);
                px[2] = (u8)(48 + (v * 13) % 200);
                px[3] = (u8)(48 + (v * 17) % 200);
            }
    }
    if (!ok) {
        free(rgba);
        free(next);
        free(astc);
        free(out);
        return 0;
    }
    g->GenTextures(1, &tex);
    g->BindTexture(0x0DE1, tex);
    for (;;) {
        u32 n = w * w, i;
        if (k < 2) {
            mg_gltex_dxt5(rgba, w, w, (size_t)w * 4, out);
            g->CompressedTexImage2D(0x0DE1, (i32)level, 0x83F3, (i32)w, (i32)w, 0, (i32)mg_gltex_dxt5_size(w, w), out);
        } else {
            u16 *t = (u16 *)next;
            for (i = 0; i < n; i++)
                t[i] = (u16)((rgba[i * 4] >> 4) << 12 | (rgba[i * 4 + 1] >> 4) << 8 | (rgba[i * 4 + 2] >> 4) << 4 | rgba[i * 4 + 3] >> 4);
            g->TexImage2D(0x0DE1, (i32)level, 0x1908, (i32)w, (i32)w, 0, 0x1908, 0x8033, t);
        }
        if (w == 1) break;
        land_halve(rgba, w, w, next);
        memcpy(rgba, next, (size_t)(w / 2) * (w / 2) * 4);
        w /= 2;
        level++;
    }
    g->TexParameteri(0x0DE1, 0x2801, 0x2703);
    g->TexParameteri(0x0DE1, 0x2800, 0x2601);
    g->TexParameteri(0x0DE1, 0x2802, repeat ? 0x2901 : 0x812F);
    g->TexParameteri(0x0DE1, 0x2803, repeat ? 0x2901 : 0x812F);
    free(rgba);
    free(next);
    free(astc);
    free(out);
    return tex;
}

/* The picture of a term, as a BMP of 32 bits, rows from the bottom as OpenGL reads them. */
static void land_bmp(const char *path, const u8 *rgba, u32 w, u32 h)
{
    u8 head[54], *file = (u8 *)malloc(54 + (size_t)w * h * 4);
    u32 v, i;
    if (!file) return;
    memset(head, 0, sizeof(head));
    head[0] = 'B';
    head[1] = 'M';
    v = 54 + w * h * 4;
    memcpy(head + 2, &v, 4);
    v = 54;
    memcpy(head + 10, &v, 4);
    v = 40;
    memcpy(head + 14, &v, 4);
    memcpy(head + 18, &w, 4);
    memcpy(head + 22, &h, 4);
    head[26] = 1;
    head[28] = 32;
    memcpy(file, head, 54);
    for (i = 0; i < w * h; i++) {
        file[54 + i * 4] = rgba[i * 4 + 2];
        file[54 + i * 4 + 1] = rgba[i * 4 + 1];
        file[54 + i * 4 + 2] = rgba[i * 4];
        file[54 + i * 4 + 3] = rgba[i * 4 + 3];
    }
    mg_file_write_all(path, file, 54 + (size_t)w * h * 4);
    free(file);
}

/*
 * And the landscape drawn the game's way: the only program of the hangar that draws instanced and reads a texture in its
 * vertex shader. Patches (17x17 vertices) drawn with glDrawElementsInstanced, four instances, their offsets and scale
 * per instance (attr_texcoord3-6, divisor 1) and the vertex's place and edge data per vertex (attr_texcoord0-2); the
 * vertex shader reads the heights from an RGBA8 texture of 512x512, every level, on unit 0 (textureLod, nearest), and
 * the fragment shader's four textures are on units 1 to 4 -- as the trace-draws lines of World of Tanks Blitz's program
 * have them on the HP Elite x3 (0.1.0.843), with the uniform values they read there (FP_Buffer0, the tiling 50, the fog)
 * and an orthographic view in place of the camera's. A vertex shader of the same arithmetic as the game's
 * (tilemask-vp.sl's instanced, morphing variant), or the game's own where probe-draw\vs.glsl or probe-draw-vs.glsl has
 * it; each of the two given with the built-in other where both are, then both. And the built-in way three times more,
 * each with one of its differences from the plain draw taken away, to tell which one a driver draws black: the vertex
 * shader reading no texture ("game-novtf"), one patch drawn without instancing, its per-instance data as constant
 * attributes ("game-noinst"), and the fragment shader's textures on units 0 to 3, the heights on unit 4
 * ("game-units"). The game draws its ground black there with every texture complete and every uniform as it should
 * be, where the same fragment shader drawn the plain way (above) is right.
 */
static const char k_land_game_vs[] =
    "#version 300 es\n"
    "precision highp float;\n"
    "in highp vec4 attr_texcoord0;\n"
    "in highp vec4 attr_texcoord1;\n"
    "in highp vec2 attr_texcoord2;\n"
    "in highp vec3 attr_texcoord3;\n"
    "in highp vec4 attr_texcoord4;\n"
    "in highp vec4 attr_texcoord5;\n"
    "in highp vec3 attr_texcoord6;\n"
    "out highp vec2 var_texCoord;\n"
    "out highp vec2 var_texCoordTiled;\n"
    "out highp vec4 var_varFog;\n"
    "uniform lowp sampler2D VertexTexture0;\n"
    "uniform highp vec4 VP_Buffer0[10];\n"
    "uniform highp vec4 VP_Buffer1[1];\n"
    "uniform highp vec4 VP_Buffer2[2];\n"
    "void main()\n"
    "{\n"
    "    highp vec2 pos = attr_texcoord0.xy;\n"
    "    highp float lodOffset = dot(attr_texcoord1, attr_texcoord4);\n"
    "    highp float shift = pow(2.0, lodOffset);\n"
    "    pos += attr_texcoord0.zw * mod(attr_texcoord2.x, shift);\n"
    "    highp vec2 rel = attr_texcoord3.xy + pos * attr_texcoord3.z;\n"
    "    highp vec2 edge = step(vec2(1.0), rel);\n"
    "    highp float inside = 1.0 - min(1.0, edge.x + edge.y);\n"
    "    highp float lod = (attr_texcoord6.x + lodOffset) * inside;\n"
    "    highp float offset = attr_texcoord6.z * shift * inside;\n"
    "    highp vec4 heights = textureLod(VertexTexture0, rel + vec2(offset), lod);\n"
    "    highp float morph = dot(attr_texcoord1, attr_texcoord5) + attr_texcoord6.y * attr_texcoord2.y;\n"
    "    highp vec2 h = mix(heights.zw, heights.xy, vec2(morph));\n"
    "    highp float height = dot(h, vec2(3.891051e-03, 9.961089e-01));\n"
    "    highp vec3 v = vec3(rel - vec2(0.5), height) * VP_Buffer0[4].xyz;\n"
    "    gl_Position = mat4(VP_Buffer0[0], VP_Buffer0[1], VP_Buffer0[2], VP_Buffer0[3]) * vec4(v, 1.0);\n"
    "    var_texCoord = vec2(rel.x, 1.0 - rel.y);\n"
    "    var_texCoordTiled = var_texCoord * VP_Buffer1[0].xy;\n"
    "    highp vec3 view = (mat4(VP_Buffer0[5], VP_Buffer0[6], VP_Buffer0[7], VP_Buffer0[8]) * vec4(v, 1.0)).xyz;\n"
    "    highp float fog = clamp((length(view) - VP_Buffer2[0].y) / (VP_Buffer2[0].z - VP_Buffer2[0].y), 0.0, VP_Buffer2[0].x);\n"
    "    var_varFog = vec4(VP_Buffer2[1].xyz, fog);\n"
    "}\n";

/* A program of the game's way from its two shaders, the attributes attr_texcoord0-6 at 0-6; 0 where it does not link (why, into log). */
static u32 land_game_program(const dc_gl *g, const char *vs, const char *fs, char *log, size_t log_size)
{
    u32 v = g->CreateShader(0x8B31), f = g->CreateShader(0x8B30), prog;
    i32 ok = 0, a;
    log[0] = 0;
    g->ShaderSource(v, 1, &vs, NULL);
    g->ShaderSource(f, 1, &fs, NULL);
    g->CompileShader(v);
    g->CompileShader(f);
    g->GetShaderiv(v, 0x8B81, &ok);
    if (!ok) g->GetShaderInfoLog(v, (i32)log_size, NULL, log);
    g->GetShaderiv(f, 0x8B81, &ok);
    if (!ok && !log[0]) g->GetShaderInfoLog(f, (i32)log_size, NULL, log);
    prog = g->CreateProgram();
    g->AttachShader(prog, v);
    g->AttachShader(prog, f);
    for (a = 0; a < 7; a++) {
        char name[24];
        snprintf(name, sizeof(name), "attr_texcoord%d", (int)a);
        g->BindAttribLocation(prog, (u32)a, name);
    }
    g->LinkProgram(prog);
    g->GetProgramiv(prog, 0x8B82, &ok);
    g->DeleteShader(v);
    g->DeleteShader(f);
    if (ok) return prog;
    g->DeleteProgram(prog);
    return 0;
}

/* The game's way (above): how many of its draws came out black, -1 where it could not be drawn. */
static int land_game(const dc_gl *g, void (*say)(void *user, const char *line), void *user, const u32 tex[4], u32 fbo, u8 *px, const char *own_vs,
                     const char *own_fs, const float fp[28], const char *dir, bool pictures)
{
    /* The values the game's program read on the HP Elite x3 (trace-draws), the camera's matrices put aside: an orthographic
       view of the 600x600 patch grid, no fog (the view's place at the eye). */
    static const float k_vp0[40] = { 1.0f / 300, 0, 0, 0, 0, 1.0f / 300, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 1, 600, 600, 135, 0,
                                     0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, -0.275094f, 0.585846f, -0.762304f, 0 };
    static const float k_vp1[4] = { 50, 50, 0, 0 };
    static const float k_vp2[8] = { 0.75f, 0, 750, 0, 0.635294f, 0.694118f, 0.729412f, 0 };
    static const char k_out[] = "(out_FragColor0 = vec4(outColor));";
    static const struct { const char *name, *expr, *alt; } k_terms[] = {
        { "outColor", NULL, NULL },
        { "colorMap", "vec4(colorMapFetch.rgb, 1.0)", NULL },
        { "colorMapAlpha", "vec4(colorMapFetch.aaa, 1.0)", NULL },
        { "tileColor", "vec4(tileColor.rgb, 1.0)", NULL },
        { "hMap", "vec4(hMap.rgb, 1.0)", NULL },
        { "mask", "vec4(mask.rgb, 1.0)", NULL },
        { "shadowColor", "vec4(shadowColor, 1.0)", NULL },
        { "blend", "vec4(inliner_7_result, 1.0)", "vec4(blend, 1.0)" },
        { "texCoord", "vec4(fract(var_texCoord), 0.0, 1.0)", NULL },
        { "texCoordTiled", "vec4(fract(var_texCoordTiled), 0.0, 1.0)", NULL },
    };
    const char *vss[8], *fss[8], *names[8];
    int ways = 0, w, t, black = 0, how[8], terms_way;
    char *novtf = NULL;
    u32 height = 0, vb = 0, ib = 0, ibuf = 0, level, n;
    float *verts = (float *)malloc(17 * 17 * 10 * sizeof(float)), inst[4 * 14];
    u16 *idx = (u16 *)malloc(16 * 16 * 6 * sizeof(u16));
    u8 *hm = (u8 *)malloc(512 * 512 * 4), *half = (u8 *)malloc(256 * 256 * 4);
    char text[400];
    if (!verts || !idx || !hm || !half) {
        say(user, "gles-landscape-game: not run (no memory)");
        free(verts);
        free(idx);
        free(hm);
        free(half);
        return -1;
    }
    {
        /* The built-in vertex shader with its texture read put aside: a constant for the heights. */
        static const char read[] = "textureLod(VertexTexture0, rel + vec2(offset), lod)";
        const char *at = strstr(k_land_game_vs, read);
        if (at) novtf = mg_sprintf("%.*svec4(0.5, 0.5, 0.5, 0.5)%s", (int)(at - k_land_game_vs), k_land_game_vs, at + strlen(read));
    }
    memset(how, 0, sizeof(how));
    vss[ways] = k_land_game_vs, fss[ways] = k_land_fs, names[ways++] = "game-builtin";
    if (novtf) vss[ways] = novtf, fss[ways] = k_land_fs, names[ways++] = "game-novtf";
    vss[ways] = k_land_game_vs, fss[ways] = k_land_fs, how[ways] = 2, names[ways++] = "game-noinst";
    vss[ways] = k_land_game_vs, fss[ways] = k_land_fs, how[ways] = 4, names[ways++] = "game-units";
    terms_way = 0;
    if (own_vs) vss[ways] = own_vs, fss[ways] = k_land_fs, names[ways++] = "game-vs";
    if (own_fs) vss[ways] = k_land_game_vs, fss[ways] = own_fs, names[ways++] = "game-fs";
    if (own_vs && own_fs) vss[ways] = own_vs, fss[ways] = own_fs, names[ways++] = "game-own";
    if (own_vs || own_fs) terms_way = ways - 1;
    /* The heights: low and high bytes of a gentle slope, every level made from the one above. */
    for (n = 0; n < 512 * 512; n++) {
        u32 x = n % 512, y = n / 512, h16 = (x * 40 + y * 60) & 0xFFFF;
        hm[n * 4] = hm[n * 4 + 2] = (u8)(h16 & 255);
        hm[n * 4 + 1] = hm[n * 4 + 3] = (u8)(h16 >> 8);
    }
    g->ActiveTexture(0x84C0);
    g->GenTextures(1, &height);
    g->BindTexture(0x0DE1, height);
    for (level = 0, n = 512;; level++, n /= 2) {
        g->TexImage2D(0x0DE1, (i32)level, 0x1908, (i32)n, (i32)n, 0, 0x1908, 0x1401, hm);
        if (n == 1) break;
        land_halve(hm, n, n, half);
        memcpy(hm, half, (size_t)(n / 2) * (n / 2) * 4);
    }
    g->TexParameteri(0x0DE1, 0x2801, 0x2700);
    g->TexParameteri(0x0DE1, 0x2800, 0x2600);
    g->TexParameteri(0x0DE1, 0x2802, 0x812F);
    g->TexParameteri(0x0DE1, 0x2803, 0x812F);
    /* A patch: 17x17 vertices over [0,1], no edges to fuse; four instances, a quarter each. */
    for (n = 0; n < 17 * 17; n++) {
        float *v = verts + n * 10;
        memset(v, 0, 10 * sizeof(float));
        v[0] = (float)(n % 17) / 16.0f;
        v[1] = (float)(n / 17) / 16.0f;
    }
    for (n = 0; n < 16 * 16; n++) {
        u16 a = (u16)((n / 16) * 17 + n % 16);
        u16 *q = idx + n * 6;
        q[0] = a, q[1] = (u16)(a + 1), q[2] = (u16)(a + 18), q[3] = a, q[4] = (u16)(a + 18), q[5] = (u16)(a + 17);
    }
    memset(inst, 0, sizeof(inst));
    for (n = 0; n < 4; n++) {
        float *i = inst + n * 14;
        i[0] = (n & 1) ? 0.5f : 0.0f;
        i[1] = (n >> 1) ? 0.5f : 0.0f;
        i[2] = 0.5f;
        i[13] = 0.5f / 512.0f;
    }
    g->GenBuffers(1, &vb);
    g->BindBuffer(0x8892, vb);
    g->BufferData(0x8892, (intptr_t)(17 * 17 * 10 * sizeof(float)), verts, 0x88E4);
    g->GenBuffers(1, &ibuf);
    g->BindBuffer(0x8892, ibuf);
    g->BufferData(0x8892, (intptr_t)sizeof(inst), inst, 0x88E4);
    g->BindBuffer(0x8892, 0);
    g->GenBuffers(1, &ib);
    g->BindBuffer(0x8893, ib);
    g->BufferData(0x8893, (intptr_t)(16 * 16 * 6 * sizeof(u16)), idx, 0x88E4);
    g->BindBuffer(0x8893, 0);
    for (w = 0; w < ways; w++) {
        const char *fs = fss[w];
        size_t fs_size = strlen(fs);
        for (t = 0; t < (int)MG_COUNT(k_terms); t++) {
            const char *expr = k_terms[t].expr, *at = strstr(fs, k_out);
            char *src, log[300];
            u32 prog, i, e;
            int u, a, q;
            double sum[4][4];
            bool dark = true;
            /* Each way's picture as it is; its terms only for the built-in way, or the game's own where given. */
            if (t && w != terms_way) break;
            if (expr && k_terms[t].alt && !strstr(fs, "inliner_7_result")) expr = k_terms[t].alt;
            if (expr && !at) continue;
            src = (char *)malloc(fs_size + 200);
            if (!src) break;
            if (expr) {
                memcpy(src, fs, (size_t)(at - fs));
                snprintf(src + (at - fs), fs_size + 200 - (size_t)(at - fs), "(out_FragColor0 = %s);%s", expr, at + strlen(k_out));
            } else {
                memcpy(src, fs, fs_size + 1);
            }
            prog = land_game_program(g, vss[w], src, log, sizeof(log));
            free(src);
            if (!prog) {
                snprintf(text, sizeof(text), "gles-landscape-%s-%s: not drawn (the program did not link%s%s)", names[w], k_terms[t].name, log[0] ? ": " : "", log);
                say(user, text);
                black++;
                continue;
            }
            g->UseProgram(prog);
            {
                /* The heights on unit 0 and the fragment shader's textures on 1 to 4, as the game; or the other way round. */
                int first = how[w] & 4 ? 0 : 1, heights = how[w] & 4 ? 4 : 0;
                g->Uniform1i(g->GetUniformLocation(prog, "VertexTexture0"), heights);
                for (u = 0; u < 4; u++) {
                    char name[32];
                    snprintf(name, sizeof(name), "FragmentTexture%d", u);
                    g->ActiveTexture(0x84C0 + (u32)(first + u));
                    g->BindTexture(0x0DE1, tex[u]);
                    g->Uniform1i(g->GetUniformLocation(prog, name), first + u);
                }
                g->ActiveTexture(0x84C0 + (u32)heights);
                g->BindTexture(0x0DE1, height);
                g->ActiveTexture(0x84C0);
            }
            g->Uniform4fv(g->GetUniformLocation(prog, "VP_Buffer0"), 10, k_vp0);
            g->Uniform4fv(g->GetUniformLocation(prog, "VP_Buffer1"), 1, k_vp1);
            g->Uniform4fv(g->GetUniformLocation(prog, "VP_Buffer2"), 2, k_vp2);
            g->Uniform4fv(g->GetUniformLocation(prog, "FP_Buffer0"), 7, fp);
            g->BindFramebuffer(0x8D40, fbo);
            g->Viewport(0, 0, 256, 256);
            g->Disable(0x0B71);
            g->Disable(0x0BE2);
            g->Disable(0x0B44);
            g->ClearColor(1.0f, 0.0f, 1.0f, 1.0f);
            g->Clear(0x4000);
            g->BindBuffer(0x8892, vb);
            for (a = 0; a < 3; a++) {
                static const int sizes[3] = { 4, 4, 2 }, offsets[3] = { 0, 4, 8 };
                g->EnableVertexAttribArray((u32)a);
                g->VertexAttribPointer((u32)a, sizes[a], 0x1406, 0, 40, (const void *)(intptr_t)(offsets[a] * 4));
                g->VertexAttribDivisor((u32)a, 0);
            }
            g->BindBuffer(0x8893, ib);
            if (how[w] & 2) {
                /* One patch over the whole grid, its per-instance data as constant attributes, drawn without instancing. */
                for (a = 3; a < 7; a++) g->DisableVertexAttribArray((u32)a);
                g->VertexAttrib4f(3, 0.0f, 0.0f, 1.0f, 1.0f);
                g->VertexAttrib4f(4, 0.0f, 0.0f, 0.0f, 0.0f);
                g->VertexAttrib4f(5, 0.0f, 0.0f, 0.0f, 0.0f);
                g->VertexAttrib4f(6, 0.0f, 0.0f, 0.5f / 512.0f, 1.0f);
                g->DrawElements(0x0004, 16 * 16 * 6, 0x1403, NULL);
            } else {
                g->BindBuffer(0x8892, ibuf);
                for (a = 3; a < 7; a++) {
                    static const int sizes[7] = { 0, 0, 0, 3, 4, 4, 3 }, offsets[7] = { 0, 0, 0, 0, 3, 7, 11 };
                    g->EnableVertexAttribArray((u32)a);
                    g->VertexAttribPointer((u32)a, sizes[a], 0x1406, 0, 56, (const void *)(intptr_t)(offsets[a] * 4));
                    g->VertexAttribDivisor((u32)a, 1);
                }
                g->DrawElementsInstanced(0x0004, 16 * 16 * 6, 0x1403, NULL, 4);
            }
            for (a = 0; a < 7; a++) {
                g->VertexAttribDivisor((u32)a, 0);
                g->DisableVertexAttribArray((u32)a);
            }
            g->BindBuffer(0x8893, 0);
            g->BindBuffer(0x8892, 0);
            memset(px, 0, 256 * 256 * 4);
            g->PixelStorei(0x0D05, 1);
            g->ReadPixels(0, 0, 256, 256, 0x1908, 0x1401, px);
            e = g->GetError();
            memset(sum, 0, sizeof(sum));
            for (i = 0; i < 256 * 256; i++) {
                int quarter = (i % 256 >= 128) + (i / 256 >= 128) * 2, c;
                for (c = 0; c < 4; c++) sum[quarter][c] += px[i * 4 + c];
            }
            for (q = 0; q < 4; q++)
                if (sum[q][0] / 16384 >= 3 || sum[q][1] / 16384 >= 3 || sum[q][2] / 16384 >= 3) dark = false;
            if (dark || e) black++;
            snprintf(text, sizeof(text), "gles-landscape-%s-%s: %s (means by quarter: %.0f %.0f %.0f | %.0f %.0f %.0f | %.0f %.0f %.0f | %.0f %.0f %.0f; glGetError 0x%x)",
                     names[w], k_terms[t].name, dark ? "BLACK" : e ? "WRONG" : "right", sum[0][0] / 16384, sum[0][1] / 16384, sum[0][2] / 16384,
                     sum[1][0] / 16384, sum[1][1] / 16384, sum[1][2] / 16384, sum[2][0] / 16384, sum[2][1] / 16384, sum[2][2] / 16384, sum[3][0] / 16384,
                     sum[3][1] / 16384, sum[3][2] / 16384, (unsigned)e);
            say(user, text);
            if (pictures && dir) {
                char *path = mg_sprintf("%s/probe-landscape-%s-%s.bmp", dir, names[w], k_terms[t].name);
                if (path) land_bmp(path, px, 256, 256);
                free(path);
            }
            g->UseProgram(0);
            g->DeleteProgram(prog);
        }
    }
    g->ActiveTexture(0x84C0);
    g->BindTexture(0x0DE1, 0);
    g->DeleteTextures(1, &height);
    free(novtf);
    g->DeleteBuffers(1, &vb);
    g->DeleteBuffers(1, &ibuf);
    g->DeleteBuffers(1, &ib);
    free(verts);
    free(idx);
    free(hm);
    free(half);
    return black;
}

/*
 * A dynamic buffer filled a range at a time between draws, each way a game fills one, each range drawn from as soon as it
 * is written: sixteen quads, each a strip of its own of a 64x8 target, the vertices of quad i written at byte 48 i of a
 * GL_DYNAMIC_DRAW buffer -- glBufferSubData; glMapBufferRange writing that range alone, invalidating it, unsynchronized,
 * flushed explicitly (glFlushMappedBufferRange); the buffer orphaned (glBufferData) before each -- and drawn from it by
 * the attribute's offset, by the draw's first vertex, and through an index buffer filled the same way. World of Tanks
 * Blitz on the HP Elite x3's ANGLE (0.1.0.847) draws a quad of 2D at its buffer's byte 0xC0 that no sample of comes out of
 * (its minimap, black) and only some of its landscape's instanced patches, whose data it writes again every frame, while
 * the same draws' state drawn from data made once is right. A line for each way: which strips came out.
 */
static int stream_checks(const dc_gl *g, void (*say)(void *user, const char *line), void *user)
{
    static const char vs[] = "#version 300 es\nin vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }";
    static const char fs[] = "#version 300 es\nprecision mediump float; out vec4 o; void main() { o = vec4(1.0, 1.0, 1.0, 1.0); }";
    enum { QUADS = 16, BYTES = 48 };
    static const struct { const char *name; int how; int from; } k_ways[] = {
        /* how: 0 glBufferSubData, 1 map the range, 2 map it invalidated, 3 map it unsynchronized, 4 map it flushed explicitly, 5 orphan
           from: 0 the attribute's offset, 1 the first vertex, 2 indices written the same way */
        { "subdata-offset", 0, 0 }, { "subdata-first", 0, 1 }, { "subdata-indices", 0, 2 }, { "map-offset", 1, 0 }, { "map-first", 1, 1 },
        { "map-invalidate-offset", 2, 0 }, { "map-unsync-offset", 3, 0 }, { "map-unsync-first", 3, 1 }, { "map-unsync-indices", 3, 2 },
        { "map-flush-offset", 4, 0 }, { "map-flush-first", 4, 1 }, { "orphan-first", 5, 1 },
    };
    u32 prog = dc_program(g, vs, fs), target = 0, fbo = 0, vb = 0, ib = 0;
    u8 px[64 * 8 * 4];
    size_t w;
    int wrong = 0;
    if (!prog) {
        say(user, "gles-stream: not drawn (the program did not link)");
        return 1;
    }
    g->GenTextures(1, &target);
    g->BindTexture(0x0DE1, target);
    g->TexImage2D(0x0DE1, 0, 0x8058, 64, 8, 0, 0x1908, 0x1401, NULL);
    g->GenFramebuffers(1, &fbo);
    g->BindFramebuffer(0x8D40, fbo);
    g->FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
    g->Viewport(0, 0, 64, 8);
    g->UseProgram(prog);
    for (w = 0; w < MG_COUNT(k_ways); w++) {
        int how = k_ways[w].how, from = k_ways[w].from, q, x;
        char strips[QUADS + 1], line[300];
        u32 e;
        bool bad = false;
        g->GenBuffers(1, &vb);
        g->BindBuffer(0x8892, vb);
        g->BufferData(0x8892, QUADS * BYTES, NULL, 0x88E8);
        if (from == 2) {
            g->GenBuffers(1, &ib);
            g->BindBuffer(0x8893, ib);
            g->BufferData(0x8893, QUADS * 12, NULL, 0x88E8);
        }
        g->ClearColor(0, 0, 0, 0);
        g->Clear(0x4000);
        g->EnableVertexAttribArray(0);
        for (q = 0; q < QUADS; q++) {
            float x0 = -1.0f + q * (2.0f / QUADS), x1 = x0 + 2.0f / QUADS;
            const float quad[12] = { x0, -1, x1, -1, x1, 1, x0, -1, x1, 1, x0, 1 };
            const u16 idx[6] = { (u16)(q * 6), (u16)(q * 6 + 1), (u16)(q * 6 + 2), (u16)(q * 6 + 3), (u16)(q * 6 + 4), (u16)(q * 6 + 5) };
            const intptr_t at = (intptr_t)q * BYTES;
            g->BindBuffer(0x8892, vb);
            if (how == 0) {
                g->BufferSubData(0x8892, at, BYTES, quad);
            } else if (how == 5) {
                /* Orphaned, then this quad and those before it written again (a first vertex past the start must be there). */
                float all[QUADS * 12];
                int k;
                for (k = 0; k <= q; k++) {
                    float a0 = -1.0f + k * (2.0f / QUADS), a1 = a0 + 2.0f / QUADS;
                    const float one[12] = { a0, -1, a1, -1, a1, 1, a0, -1, a1, 1, a0, 1 };
                    memcpy(all + k * 12, one, sizeof(one));
                }
                g->BufferData(0x8892, QUADS * BYTES, NULL, 0x88E8);
                g->BufferSubData(0x8892, 0, (intptr_t)(q + 1) * BYTES, all);
            } else {
                u32 access = 0x0002 | (how == 2 ? 0x0004 : 0) | (how == 3 ? 0x0020 : 0) | (how == 4 ? 0x0010 : 0);
                void *m = g->MapBufferRange(0x8892, at, BYTES, access);
                if (m) {
                    memcpy(m, quad, BYTES);
                    if (how == 4) g->FlushMappedBufferRange(0x8892, 0, BYTES);
                    g->UnmapBuffer(0x8892);
                }
            }
            if (from == 2) {
                g->BindBuffer(0x8893, ib);
                if (how == 0) g->BufferSubData(0x8893, q * 12, 12, idx);
                else {
                    void *m = g->MapBufferRange(0x8893, q * 12, 12, 0x0002 | 0x0020);
                    if (m) {
                        memcpy(m, idx, 12);
                        g->UnmapBuffer(0x8893);
                    }
                }
                g->VertexAttribPointer(0, 2, 0x1406, 0, 0, NULL);
                g->DrawElements(0x0004, 6, 0x1403, (const void *)(intptr_t)(q * 12));
            } else if (from == 1) {
                g->VertexAttribPointer(0, 2, 0x1406, 0, 0, NULL);
                g->DrawArrays(0x0004, q * 6, 6);
            } else {
                g->VertexAttribPointer(0, 2, 0x1406, 0, 0, (const void *)at);
                g->DrawArrays(0x0004, 0, 6);
            }
        }
        g->DisableVertexAttribArray(0);
        g->BindBuffer(0x8892, 0);
        g->BindBuffer(0x8893, 0);
        g->PixelStorei(0x0D05, 1);
        g->ReadPixels(0, 0, 64, 8, 0x1908, 0x1401, px);
        e = g->GetError();
        for (q = 0; q < QUADS; q++) {
            bool drawn = true;
            for (x = 0; x < 4; x++)
                if (px[(4 * 64 + q * 4 + x) * 4] < 250) drawn = false;
            strips[q] = drawn ? '1' : '0';
            if (!drawn) bad = true;
        }
        strips[QUADS] = 0;
        if (e) bad = true;
        if (bad) wrong++;
        snprintf(line, sizeof(line), "gles-stream-%s: %s (strips drawn %s; glGetError 0x%x)", k_ways[w].name, bad ? "WRONG" : "right", strips, (unsigned)e);
        say(user, line);
        g->DeleteBuffers(1, &vb);
        if (ib) g->DeleteBuffers(1, &ib);
        vb = ib = 0;
    }
    g->UseProgram(0);
    g->BindFramebuffer(0x8D40, 0);
    g->DeleteFramebuffers(1, &fbo);
    g->DeleteTextures(1, &target);
    g->DeleteProgram(prog);
    while (g->GetError()) {}
    return wrong;
}

/*
 * A vertex shader's textureLod as a nearest texel fetch: each call textureLod(s, uv, lod) becomes mg_vtfLod(s, uv, lod),
 * a function put after the #version line that picks the level as GL_NEAREST_MIPMAP_NEAREST does (the base level up to a
 * LOD of 0.5, then ceil(lod + 0.5) - 1, at most the last level) and the texel as GL_NEAREST with GL_CLAMP_TO_EDGE does,
 * and reads it with texelFetch -- the same texel, through Direct3D's Load and not through a sampler's level of detail.
 * On the HP Elite x3's Adreno (0.1.0.847) a vertex shader's textureLod at a LOD past 0 read nothing usable when the LOD came
 * from the vertex's data: World of Tanks Blitz's landscape patches of a farther LOD were not drawn (gles-landscape-state).
 * It is only the same where the texture is sampled nearest and clamped, as the game's heights are. NULL where the source
 * has no textureLod (or no memory); else a new source, the caller's to free.
 */
static const char k_vtf_fetch[] =
    "highp vec4 mg_vtfLod(lowp sampler2D s, highp vec2 uv, highp float lod)\n"
    "{\n"
    "    highp ivec2 base = textureSize(s, 0);\n"
    "    int last = int(floor(log2(float(max(base.x, base.y))) + 0.5));\n"
    "    int l = lod <= 0.5 ? 0 : min(int(ceil(lod + 0.5)) - 1, last);\n"
    "    highp ivec2 size = max(ivec2(base.x >> l, base.y >> l), ivec2(1, 1));\n"
    "    highp ivec2 p = clamp(ivec2(floor(uv * vec2(size))), ivec2(0, 0), size - ivec2(1, 1));\n"
    "    return texelFetch(s, p, l);\n"
    "}\n";

char *mg_egl_vtf_fetch(const char *src)
{
    const char *at, *line_end;
    size_t n = 0, len;
    char *out, *o;
    if (!src || !strstr(src, "textureLod(") || strncmp(src, "#version 3", 10)) return NULL;
    for (at = src; (at = strstr(at, "textureLod(")) != NULL; at += 11) n++;
    len = strlen(src);
    out = (char *)malloc(len + n * 2 + sizeof(k_vtf_fetch) + 2);
    if (!out) return NULL;
    line_end = strchr(src, '\n');
    if (!line_end) line_end = src + len;
    else line_end++;
    memcpy(out, src, (size_t)(line_end - src));
    o = out + (line_end - src);
    memcpy(o, k_vtf_fetch, sizeof(k_vtf_fetch) - 1);
    o += sizeof(k_vtf_fetch) - 1;
    for (at = line_end; *at;) {
        if (!strncmp(at, "textureLod(", 11)) {
            memcpy(o, "mg_vtfLod(", 10);
            o += 10;
            at += 11;
        } else {
            *o++ = *at++;
        }
    }
    *o = 0;
    return out;
}

/*
 * Where a vertex shader's textureLod goes wrong: the level of a 512x512 RGBA8 texture, every level its own colour, read at
 * LOD 0 to 9 with the LOD from a vertex's attribute, from an instance's (instanced, divisor 1), both with fixed and with
 * varying coordinates, and computed from an instance's as World of Tanks Blitz computes it ((base + offset) * edge); and
 * the same rewritten as texel fetches (mg_egl_vtf_fetch). A line for each: the colour each level came out.
 */
static int vtf_attr_checks(const dc_gl *g, void (*say)(void *user, const char *line), void *user)
{
    static const struct { const char *name, *vs; bool instanced; } k_ways[] = {
        { "vertex", "#version 300 es\nin vec2 p; in float lod; uniform lowp sampler2D t; out highp vec4 c;\n"
                    "void main() { c = textureLod(t, vec2(0.5, 0.5), lod); gl_Position = vec4(p, 0.0, 1.0); }", false },
        { "instance", "#version 300 es\nin vec2 p; in float lod; uniform lowp sampler2D t; out highp vec4 c;\n"
                      "void main() { c = textureLod(t, vec2(0.5, 0.5), lod); gl_Position = vec4(p, 0.0, 1.0); }", true },
        { "instance-uv", "#version 300 es\nin vec2 p; in float lod; uniform lowp sampler2D t; out highp vec4 c;\n"
                         "void main() { c = textureLod(t, vec2(0.3, 0.6) + p * 0.01, lod); gl_Position = vec4(p, 0.0, 1.0); }", true },
        { "instance-computed", "#version 300 es\nin vec2 p; in float lod; uniform lowp sampler2D t; out highp vec4 c;\n"
                               "void main() { highp vec2 rel = vec2(0.3, 0.6) + p * 0.01; highp vec2 z = step(vec2(1.0), rel);\n"
                               " highp float zm = 1.0 - min(1.0, z.x + z.y); highp float l = (lod + dot(vec4(0.0), vec4(1.0))) * zm;\n"
                               " c = textureLod(t, rel + vec2(0.5 / 512.0 * pow(2.0, 0.0) * zm), l); gl_Position = vec4(p, 0.0, 1.0); }", true },
    };
    static const char fs[] = "#version 300 es\nprecision mediump float; in highp vec4 c; out vec4 o; void main() { o = c; }";
    u8 *level_px = (u8 *)malloc(512 * 512 * 4);
    u32 tex = 0, target = 0, fbo = 0, vb = 0, lb = 0, l, n, size;
    int wrong = 0, way, fetch;
    float quads[10 * 12], lods[10 * 6];
    if (!level_px) return 0;
    g->ActiveTexture(0x84C0);
    g->GenTextures(1, &tex);
    g->BindTexture(0x0DE1, tex);
    for (l = 0, size = 512; l < 10; l++, size /= 2) {
        for (n = 0; n < size * size; n++) {
            level_px[n * 4] = (u8)(l * 25);
            level_px[n * 4 + 1] = (u8)(250 - l * 25);
            level_px[n * 4 + 2] = (u8)(40 + l * 20);
            level_px[n * 4 + 3] = 255;
        }
        g->TexImage2D(0x0DE1, (i32)l, 0x1908, (i32)size, (i32)size, 0, 0x1908, 0x1401, level_px);
    }
    free(level_px);
    g->TexParameteri(0x0DE1, 0x2801, 0x2700);
    g->TexParameteri(0x0DE1, 0x2800, 0x2600);
    g->TexParameteri(0x0DE1, 0x2802, 0x812F);
    g->TexParameteri(0x0DE1, 0x2803, 0x812F);
    g->GenTextures(1, &target);
    g->BindTexture(0x0DE1, target);
    g->TexImage2D(0x0DE1, 0, 0x8058, 10, 1, 0, 0x1908, 0x1401, NULL);
    g->GenFramebuffers(1, &fbo);
    g->BindFramebuffer(0x8D40, fbo);
    g->FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
    g->Viewport(0, 0, 10, 1);
    /* Ten quads, one a pixel; quad k at LOD k (each vertex's, or the instance's). */
    for (l = 0; l < 10; l++) {
        float x0 = -1.0f + l * 0.2f, x1 = x0 + 0.2f;
        const float q[12] = { x0, -1, x1, -1, x1, 1, x0, -1, x1, 1, x0, 1 };
        memcpy(quads + l * 12, q, sizeof(q));
        for (n = 0; n < 6; n++) lods[l * 6 + n] = (float)l;
    }
    g->GenBuffers(1, &vb);
    g->GenBuffers(1, &lb);
    for (fetch = 0; fetch < 2; fetch++)
        for (way = 0; way < (int)MG_COUNT(k_ways); way++) {
            char *vs = fetch ? mg_egl_vtf_fetch(k_ways[way].vs) : NULL, text[400];
            u32 prog, v, f, e;
            i32 ok = 0;
            u8 px[10 * 4];
            size_t used;
            bool bad = false;
            v = g->CreateShader(0x8B31);
            f = g->CreateShader(0x8B30);
            {
                const char *vsrc = vs ? vs : k_ways[way].vs, *fsrc = fs;
                g->ShaderSource(v, 1, &vsrc, NULL);
                g->ShaderSource(f, 1, &fsrc, NULL);
            }
            free(vs);
            g->CompileShader(v);
            g->CompileShader(f);
            prog = g->CreateProgram();
            g->AttachShader(prog, v);
            g->AttachShader(prog, f);
            g->BindAttribLocation(prog, 0, "p");
            g->BindAttribLocation(prog, 1, "lod");
            g->LinkProgram(prog);
            g->GetProgramiv(prog, 0x8B82, &ok);
            g->DeleteShader(v);
            g->DeleteShader(f);
            if (!ok) {
                snprintf(text, sizeof(text), "gles-vtf-lod-%s%s: not drawn (the program did not link)", k_ways[way].name, fetch ? "-fetch" : "");
                say(user, text);
                g->DeleteProgram(prog);
                wrong++;
                continue;
            }
            g->UseProgram(prog);
            g->BindTexture(0x0DE1, tex);
            g->Uniform1i(g->GetUniformLocation(prog, "t"), 0);
            g->ClearColor(1, 0, 1, 1);
            g->Clear(0x4000);
            g->EnableVertexAttribArray(0);
            g->EnableVertexAttribArray(1);
            if (k_ways[way].instanced) {
                /* One quad's vertices, drawn ten times, each instance its quad's place and LOD. */
                for (l = 0; l < 10; l++) {
                    float inst[2] = { (float)l, 0 };
                    float one[12];
                    for (n = 0; n < 12; n++) one[n] = quads[l * 12 + n];
                    g->BindBuffer(0x8892, vb);
                    g->BufferData(0x8892, (intptr_t)sizeof(one), one, 0x88E8);
                    g->VertexAttribPointer(0, 2, 0x1406, 0, 0, NULL);
                    g->VertexAttribDivisor(0, 0);
                    g->BindBuffer(0x8892, lb);
                    g->BufferData(0x8892, (intptr_t)sizeof(inst), inst, 0x88E8);
                    g->VertexAttribPointer(1, 1, 0x1406, 0, 4, NULL);
                    g->VertexAttribDivisor(1, 1);
                    {
                        typedef void (*fn_arrays_inst)(u32, i32, i32, i32);
                        fn_arrays_inst inst_draw = (fn_arrays_inst)angle("glDrawArraysInstanced");
                        if (inst_draw) inst_draw(0x0004, 0, 6, 1);
                    }
                }
                g->VertexAttribDivisor(1, 0);
            } else {
                g->BindBuffer(0x8892, vb);
                g->BufferData(0x8892, (intptr_t)sizeof(quads), quads, 0x88E8);
                g->VertexAttribPointer(0, 2, 0x1406, 0, 0, NULL);
                g->BindBuffer(0x8892, lb);
                g->BufferData(0x8892, (intptr_t)sizeof(lods), lods, 0x88E8);
                g->VertexAttribPointer(1, 1, 0x1406, 0, 0, NULL);
                g->DrawArrays(0x0004, 0, 60);
            }
            g->DisableVertexAttribArray(0);
            g->DisableVertexAttribArray(1);
            g->BindBuffer(0x8892, 0);
            g->PixelStorei(0x0D05, 1);
            g->ReadPixels(0, 0, 10, 1, 0x1908, 0x1401, px);
            e = g->GetError();
            used = (size_t)snprintf(text, sizeof(text), "levels 0-9:");
            for (l = 0; l < 10; l++) {
                const int want[3] = { (int)(l * 25), (int)(250 - l * 25), (int)(40 + l * 20) };
                int c;
                for (c = 0; c < 3; c++)
                    if (px[l * 4 + c] + 2 < want[c] || px[l * 4 + c] > want[c] + 2) bad = true;
                used += (size_t)snprintf(text + used, sizeof(text) - used, " %02x%02x%02x%02x", px[l * 4], px[l * 4 + 1], px[l * 4 + 2], px[l * 4 + 3]);
            }
            if (e) bad = true;
            if (bad) wrong++;
            {
                char line[500];
                snprintf(line, sizeof(line), "gles-vtf-lod-%s%s: %s (%s; glGetError 0x%x)", k_ways[way].name, fetch ? "-fetch" : "", bad ? "WRONG" : "right", text,
                         (unsigned)e);
                say(user, line);
            }
            g->UseProgram(0);
            g->DeleteProgram(prog);
        }
    g->BindFramebuffer(0x8D40, 0);
    g->DeleteFramebuffers(1, &fbo);
    g->DeleteTextures(1, &target);
    g->DeleteTextures(1, &tex);
    g->DeleteBuffers(1, &vb);
    g->DeleteBuffers(1, &lb);
    while (g->GetError()) {}
    return wrong;
}

/*
 * A height texture's levels read in a vertex shader (textureLod at LOD 0 to 9): an RGBA8 texture of 512x512, every level
 * of its own colour, nearest within and between levels, clamped -- as World of Tanks Blitz's landscape reads its heights
 * (VertexTexture0, unit 0), a patch of a farther LOD at a level past the first. Its ground is not drawn on the HP Elite
 * x3's ANGLE ("transparent" in a battle, black in the hangar where the clear colour shows) while the probe's draws of
 * the same arithmetic at LOD 0 are right. "right" where every level reads its own colour; 1 wrong where any does not.
 */
static int vtf_lod_check(const dc_gl *g, void (*say)(void *user, const char *line), void *user)
{
    static const char vs[] = "#version 300 es\nin vec2 p; uniform lowp sampler2D t; uniform highp float lod; out highp vec4 c;\n"
                             "void main() { c = textureLod(t, vec2(0.5, 0.5), lod); gl_Position = vec4(p, 0.0, 1.0); }";
    static const char fs[] = "#version 300 es\nprecision mediump float; in highp vec4 c; out vec4 o; void main() { o = c; }";
    u8 *level_px = (u8 *)malloc(512 * 512 * 4);
    u32 tex = 0, target = 0, fbo = 0, buffer = 0, prog, l, n, size;
    char text[600];
    size_t used;
    bool bad = false;
    if (!level_px) return 0;
    prog = dc_program(g, vs, fs);
    if (!prog) {
        say(user, "gles-vtf-lod: not drawn (the program did not link)");
        free(level_px);
        return 1;
    }
    g->ActiveTexture(0x84C0);
    g->GenTextures(1, &tex);
    g->BindTexture(0x0DE1, tex);
    for (l = 0, size = 512; l < 10; l++, size /= 2) {
        for (n = 0; n < size * size; n++) {
            level_px[n * 4] = (u8)(l * 25);
            level_px[n * 4 + 1] = (u8)(250 - l * 25);
            level_px[n * 4 + 2] = (u8)(40 + l * 20);
            level_px[n * 4 + 3] = 255;
        }
        g->TexImage2D(0x0DE1, (i32)l, 0x1908, (i32)size, (i32)size, 0, 0x1908, 0x1401, level_px);
    }
    g->TexParameteri(0x0DE1, 0x2801, 0x2700);
    g->TexParameteri(0x0DE1, 0x2800, 0x2600);
    g->TexParameteri(0x0DE1, 0x2802, 0x812F);
    g->TexParameteri(0x0DE1, 0x2803, 0x812F);
    g->GenTextures(1, &target);
    g->BindTexture(0x0DE1, target);
    g->TexImage2D(0x0DE1, 0, 0x8058, 8, 8, 0, 0x1908, 0x1401, NULL);
    g->GenFramebuffers(1, &fbo);
    g->BindFramebuffer(0x8D40, fbo);
    g->FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
    g->GenBuffers(1, &buffer);
    g->Viewport(0, 0, 8, 8);
    g->UseProgram(prog);
    g->BindTexture(0x0DE1, tex);
    g->Uniform1i(g->GetUniformLocation(prog, "t"), 0);
    used = (size_t)snprintf(text, sizeof(text), "levels 0-9 read in the vertex shader:");
    for (l = 0; l < 10; l++) {
        u8 px4[4] = { 0, 0, 0, 0 };
        g->Uniform1f(g->GetUniformLocation(prog, "lod"), (float)l);
        dc_quad(g, buffer, -1.0f, 1.0f);
        g->ReadPixels(4, 4, 1, 1, 0x1908, 0x1401, px4);
        {
            const int want[3] = { (int)(l * 25), (int)(250 - l * 25), (int)(40 + l * 20) };
            int c;
            for (c = 0; c < 3; c++)
                if (px4[c] + 2 < want[c] || px4[c] > want[c] + 2) bad = true;
        }
        used += (size_t)snprintf(text + used, sizeof(text) - used, " %02x%02x%02x%02x", px4[0], px4[1], px4[2], px4[3]);
    }
    {
        char line[700];
        u32 e = g->GetError();
        snprintf(line, sizeof(line), "gles-vtf-lod: %s (%s; glGetError 0x%x)", bad || e ? "WRONG" : "right", text, (unsigned)e);
        say(user, line);
        if (e) bad = true;
    }
    g->UseProgram(0);
    g->BindFramebuffer(0x8D40, 0);
    g->DeleteFramebuffers(1, &fbo);
    g->DeleteTextures(1, &target);
    g->DeleteTextures(1, &tex);
    g->DeleteBuffers(1, &buffer);
    g->DeleteProgram(prog);
    free(level_px);
    return bad ? 1 : 0;
}

/*
 * And the landscape drawn with the game's own draw state, from World of Tanks Blitz's battle on the HP Elite x3
 * (0.1.0.846, trace-draws): its camera (VP_Buffer0, a perspective with depth reversed), into 640x360 with a depth and
 * stencil buffer cleared to 0, depth test GREATER and written, front faces clockwise and culled, 256 patches of 8x8
 * quads (384 indices each, 247 in the battle) drawn instanced, their LODs 0 to 3 by distance (the heights read at those
 * levels). How much of the picture it covers, and again with all its patches at LOD 0, with no culling, with no depth
 * test: where only the game's state covers nothing, the line names what the driver draws nothing for.
 */
static int land_state(const dc_gl *g, void (*say)(void *user, const char *line), void *user, const u32 tex[4], const char *own_vs, const char *own_fs,
                      const float fp[28])
{
    static const float k_vp0[40] = { 1.44983f, -0.344322f, 0.442958f, -0.442958f, 0.748176f, 0.667233f, -0.858371f, 0.858371f, 0, 2.80215f, 0.25882f, -0.25882f,
                                     133.777f, 7.42451f, -160.394f, 164.394f, 600, 600, 135, 0, 0.888651f, -0.118691f, 0.442958f, 0, 0.458584f, 0.230001f,
                                     -0.858371f, 0, 0, 0.965925f, 0.25882f, 0, 81.9967f, 2.5593f, -164.394f, 1, -0.239128f, 0.641452f, -0.728943f, 0 };
    static const float k_vp1[4] = { 50, 50, 0, 0 };
    static const float k_vp2[8] = { 0.75f, 0, 750, 0, 0.635294f, 0.694118f, 0.729412f, 0 };
    static const struct { const char *name; bool lods, cull, depth, fetch; } k_ways[] = {
        { "state", true, true, true, false }, { "state-lod0", false, true, true, false }, { "state-nocull", true, false, true, false },
        { "state-nodepth", true, true, false, false }, { "state-fetch", true, true, true, true }, { "state-nodepth-again", true, true, false, false },
    };
    enum { W = 640, H = 360, GRID = 16 };
    float verts[9 * 9 * 10], inst[GRID * GRID * 14];
    u16 idx[8 * 8 * 6];
    u8 *hm = (u8 *)malloc(512 * 512 * 4), *half = (u8 *)malloc(256 * 256 * 4), *px = (u8 *)malloc((size_t)W * H * 4);
    u32 height = 0, target = 0, depth = 0, fbo = 0, vb = 0, ib = 0, ibuf = 0, prog, fetch_prog = 0, level, n, i;
    int way, wrong = 0, a;
    double covered[6] = { 0, 0, 0, 0, 0, 0 };
    u32 zprog = 0;
    char text[500], log[300];
    if (!hm || !half || !px) {
        free(hm);
        free(half);
        free(px);
        return 0;
    }
    prog = land_game_program(g, own_vs ? own_vs : k_land_game_vs, own_fs ? own_fs : k_land_fs, log, sizeof(log));
    {
        /*
         * And the depth each LOD's patches come out at: the built-in vertex shader passing on its patch's LOD and its
         * gl_Position, and a fragment shader writing the LOD, then the depth -- the vertex shader's z/w taken to [0,1]
         * ("vs") or gl_FragCoord.z ("frag") -- in two bytes. The patches past LOD 0 fail the battle's depth test (GREATER,
         * cleared to 0) on the HP Elite x3's Adreno and draw without it (0.1.0.849).
         */
        static const char zfs[] = "#version 300 es\nprecision highp float; flat in highp float var_lod; in highp vec4 var_clip; uniform int what;\n"
                                  "layout(location = 0) out vec4 out_FragColor0;\n"
                                  "void main() { float z = clamp(what == 0 ? var_clip.z / var_clip.w * 0.5 + 0.5 : gl_FragCoord.z, 0.0, 1.0);\n"
                                  " float hi = floor(z * 255.0) / 255.0; out_FragColor0 = vec4(var_lod / 4.0, hi, (z - hi) * 255.0, 1.0); }";
        const char *mark = strstr(k_land_game_vs, "uniform lowp sampler2D VertexTexture0;"), *end = strrchr(k_land_game_vs, '}');
        char *zvs = mark && end ? mg_sprintf("%.*sflat out highp float var_lod; out highp vec4 var_clip;\n%.*s    var_lod = attr_texcoord6.x; var_clip = gl_Position;\n}\n",
                                             (int)(mark - k_land_game_vs), k_land_game_vs, (int)(end - mark), mark)
                                : NULL;
        char zlog[300];
        if (zvs) zprog = land_game_program(g, zvs, zfs, zlog, sizeof(zlog));
        free(zvs);
    }
    {
        char *fetched = mg_egl_vtf_fetch(own_vs ? own_vs : k_land_game_vs);
        char flog[300];
        if (fetched) fetch_prog = land_game_program(g, fetched, own_fs ? own_fs : k_land_fs, flog, sizeof(flog));
        free(fetched);
    }
    if (!prog) {
        snprintf(text, sizeof(text), "gles-landscape-state: not drawn (the program did not link%s%s)", log[0] ? ": " : "", log);
        say(user, text);
        free(hm);
        free(half);
        free(px);
        return 1;
    }
    /* Heights: gentle hills, every level made from the one above. */
    for (n = 0; n < 512 * 512; n++) {
        u32 x = n % 512, y = n / 512, h16 = 8000 + ((x * 23 + y * 17) % 512) * 16 + (((x / 32) ^ (y / 32)) & 7) * 1200;
        hm[n * 4] = hm[n * 4 + 2] = (u8)(h16 & 255);
        hm[n * 4 + 1] = hm[n * 4 + 3] = (u8)(h16 >> 8);
    }
    g->ActiveTexture(0x84C0);
    g->GenTextures(1, &height);
    g->BindTexture(0x0DE1, height);
    for (level = 0, n = 512;; level++, n /= 2) {
        g->TexImage2D(0x0DE1, (i32)level, 0x1908, (i32)n, (i32)n, 0, 0x1908, 0x1401, hm);
        if (n == 1) break;
        land_halve(hm, n, n, half);
        memcpy(hm, half, (size_t)(n / 2) * (n / 2) * 4);
    }
    g->TexParameteri(0x0DE1, 0x2801, 0x2700);
    g->TexParameteri(0x0DE1, 0x2800, 0x2600);
    g->TexParameteri(0x0DE1, 0x2802, 0x812F);
    g->TexParameteri(0x0DE1, 0x2803, 0x812F);
    /* The target: RGBA8 with a depth and stencil buffer, as the game's. */
    g->GenTextures(1, &target);
    g->BindTexture(0x0DE1, target);
    g->TexImage2D(0x0DE1, 0, 0x8058, W, H, 0, 0x1908, 0x1401, NULL);
    g->GenRenderbuffers(1, &depth);
    g->BindRenderbuffer(0x8D41, depth);
    g->RenderbufferStorage(0x8D41, 0x88F0, W, H);
    g->GenFramebuffers(1, &fbo);
    g->BindFramebuffer(0x8D40, fbo);
    g->FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
    g->FramebufferRenderbuffer(0x8D40, 0x821A, 0x8D41, depth);
    /* A patch of 8x8 quads; the patches 16x16 over the grid. */
    for (n = 0; n < 9 * 9; n++) {
        float *v = verts + n * 10;
        memset(v, 0, 10 * sizeof(float));
        v[0] = (float)(n % 9) / 8.0f;
        v[1] = (float)(n / 9) / 8.0f;
    }
    for (n = 0; n < 8 * 8; n++) {
        u16 c = (u16)((n / 8) * 9 + n % 8);
        u16 *q = idx + n * 6;
        q[0] = c, q[1] = (u16)(c + 1), q[2] = (u16)(c + 10), q[3] = c, q[4] = (u16)(c + 10), q[5] = (u16)(c + 9);
    }
    g->GenBuffers(1, &vb);
    g->BindBuffer(0x8892, vb);
    g->BufferData(0x8892, (intptr_t)sizeof(verts), verts, 0x88E4);
    g->GenBuffers(1, &ib);
    g->BindBuffer(0x8893, ib);
    g->BufferData(0x8893, (intptr_t)sizeof(idx), idx, 0x88E4);
    g->BindBuffer(0x8893, 0);
    g->GenBuffers(1, &ibuf);
    for (a = 0; a < 4; a++) {
        g->ActiveTexture(0x84C1 + (u32)a);
        g->BindTexture(0x0DE1, tex[a]);
    }
    g->ActiveTexture(0x84C0);
    g->BindTexture(0x0DE1, height);
    {
        const u32 progs[3] = { prog, fetch_prog, zprog };
        int k;
        for (k = 0; k < 3; k++) {
            if (!progs[k]) continue;
            g->UseProgram(progs[k]);
            g->Uniform1i(g->GetUniformLocation(progs[k], "VertexTexture0"), 0);
            for (a = 0; a < 4; a++) {
                char name[32];
                snprintf(name, sizeof(name), "FragmentTexture%d", a);
                g->Uniform1i(g->GetUniformLocation(progs[k], name), a + 1);
            }
            g->Uniform4fv(g->GetUniformLocation(progs[k], "VP_Buffer0"), 10, k_vp0);
            g->Uniform4fv(g->GetUniformLocation(progs[k], "VP_Buffer1"), 1, k_vp1);
            g->Uniform4fv(g->GetUniformLocation(progs[k], "VP_Buffer2"), 2, k_vp2);
            g->Uniform4fv(g->GetUniformLocation(progs[k], "FP_Buffer0"), 7, fp);
        }
    }
    for (way = 0; way < (int)MG_COUNT(k_ways); way++) {
        double sum[3] = { 0, 0, 0 }, count = 0;
        u32 e;
        if (k_ways[way].fetch && !fetch_prog) {
            say(user, "gles-landscape-state-fetch: not drawn (the vertex shader rewritten as texel fetches did not link)");
            wrong++;
            continue;
        }
        g->UseProgram(k_ways[way].fetch ? fetch_prog : prog);
        for (n = 0; n < GRID * GRID; n++) {
            float *in = inst + n * 14;
            u32 gx = n % GRID, gy = n / GRID, lod = k_ways[way].lods ? (gx + gy) / 8 : 0;
            memset(in, 0, 14 * sizeof(float));
            in[0] = (float)gx / GRID;
            in[1] = (float)gy / GRID;
            in[2] = 1.0f / GRID;
            in[11] = (float)lod;
            in[13] = 0.5f / (float)(512 >> lod);
        }
        g->BindBuffer(0x8892, ibuf);
        g->BufferData(0x8892, (intptr_t)sizeof(inst), inst, 0x88E8);
        g->BindFramebuffer(0x8D40, fbo);
        g->Viewport(0, 0, W, H);
        g->Disable(0x0BE2);
        g->DepthMask(1);
        g->ClearColor(1.0f, 0.0f, 1.0f, 1.0f);
        g->ClearDepthf(0.0f);
        g->Clear(0x4000 | 0x0100 | 0x0400);
        if (k_ways[way].depth) {
            g->Enable(0x0B71);
            g->DepthFunc(0x0204);
        } else {
            g->Disable(0x0B71);
        }
        g->FrontFace(0x0900);
        g->CullFace(0x0404);
        if (k_ways[way].cull) g->Enable(0x0B44);
        else g->Disable(0x0B44);
        g->BindBuffer(0x8892, vb);
        for (a = 0; a < 3; a++) {
            static const int sizes[3] = { 4, 4, 2 }, offsets[3] = { 0, 4, 8 };
            g->EnableVertexAttribArray((u32)a);
            g->VertexAttribPointer((u32)a, sizes[a], 0x1406, 0, 40, (const void *)(intptr_t)(offsets[a] * 4));
            g->VertexAttribDivisor((u32)a, 0);
        }
        g->BindBuffer(0x8892, ibuf);
        for (a = 3; a < 7; a++) {
            static const int sizes[7] = { 0, 0, 0, 3, 4, 4, 3 }, offsets[7] = { 0, 0, 0, 0, 3, 7, 11 };
            g->EnableVertexAttribArray((u32)a);
            g->VertexAttribPointer((u32)a, sizes[a], 0x1406, 0, 56, (const void *)(intptr_t)(offsets[a] * 4));
            g->VertexAttribDivisor((u32)a, 1);
        }
        g->BindBuffer(0x8893, ib);
        g->DrawElementsInstanced(0x0004, 8 * 8 * 6, 0x1403, NULL, GRID * GRID);
        for (a = 0; a < 7; a++) {
            g->VertexAttribDivisor((u32)a, 0);
            g->DisableVertexAttribArray((u32)a);
        }
        g->BindBuffer(0x8893, 0);
        g->BindBuffer(0x8892, 0);
        g->Disable(0x0B71);
        g->Disable(0x0B44);
        g->PixelStorei(0x0D05, 1);
        g->ReadPixels(0, 0, W, H, 0x1908, 0x1401, px);
        e = g->GetError();
        for (i = 0; i < (u32)W * H; i++) {
            const u8 *q = px + i * 4;
            if (q[0] == 255 && q[1] == 0 && q[2] == 255) continue;
            sum[0] += q[0], sum[1] += q[1], sum[2] += q[2], count++;
        }
        covered[way] = count / ((double)W * H);
        snprintf(text, sizeof(text), "gles-landscape-%s: covers %.1f%% of the picture, its mean %.0f %.0f %.0f; glGetError 0x%x", k_ways[way].name, covered[way] * 100.0,
                 count ? sum[0] / count : 0.0, count ? sum[1] / count : 0.0, count ? sum[2] / count : 0.0, (unsigned)e);
        say(user, text);
        if (e) wrong++;
    }
    for (way = 0; zprog && way < 2; way++) {
        double count[4] = { 0, 0, 0, 0 }, sum[4] = { 0, 0, 0, 0 }, lo[4] = { 2, 2, 2, 2 }, hi[4] = { -1, -1, -1, -1 }, zero[4] = { 0, 0, 0, 0 };
        char line[600];
        size_t used;
        int lod;
        for (n = 0; n < GRID * GRID; n++) {
            float *in = inst + n * 14;
            u32 gx = n % GRID, gy = n / GRID, l = (gx + gy) / 8;
            memset(in, 0, 14 * sizeof(float));
            in[0] = (float)gx / GRID;
            in[1] = (float)gy / GRID;
            in[2] = 1.0f / GRID;
            in[11] = (float)l;
            in[13] = 0.5f / (float)(512 >> l);
        }
        g->UseProgram(zprog);
        g->Uniform1i(g->GetUniformLocation(zprog, "what"), way);
        g->BindBuffer(0x8892, ibuf);
        g->BufferData(0x8892, (intptr_t)sizeof(inst), inst, 0x88E8);
        g->BindFramebuffer(0x8D40, fbo);
        g->Viewport(0, 0, W, H);
        g->ClearColor(1.0f, 0.0f, 1.0f, 1.0f);
        g->Clear(0x4000 | 0x0100 | 0x0400);
        g->Disable(0x0B71);
        g->FrontFace(0x0900);
        g->CullFace(0x0404);
        g->Enable(0x0B44);
        g->BindBuffer(0x8892, vb);
        for (a = 0; a < 3; a++) {
            static const int sizes[3] = { 4, 4, 2 }, offsets[3] = { 0, 4, 8 };
            g->EnableVertexAttribArray((u32)a);
            g->VertexAttribPointer((u32)a, sizes[a], 0x1406, 0, 40, (const void *)(intptr_t)(offsets[a] * 4));
            g->VertexAttribDivisor((u32)a, 0);
        }
        g->BindBuffer(0x8892, ibuf);
        for (a = 3; a < 7; a++) {
            static const int sizes[7] = { 0, 0, 0, 3, 4, 4, 3 }, offsets[7] = { 0, 0, 0, 0, 3, 7, 11 };
            g->EnableVertexAttribArray((u32)a);
            g->VertexAttribPointer((u32)a, sizes[a], 0x1406, 0, 56, (const void *)(intptr_t)(offsets[a] * 4));
            g->VertexAttribDivisor((u32)a, 1);
        }
        g->BindBuffer(0x8893, ib);
        g->DrawElementsInstanced(0x0004, 8 * 8 * 6, 0x1403, NULL, GRID * GRID);
        for (a = 0; a < 7; a++) {
            g->VertexAttribDivisor((u32)a, 0);
            g->DisableVertexAttribArray((u32)a);
        }
        g->BindBuffer(0x8893, 0);
        g->BindBuffer(0x8892, 0);
        g->Disable(0x0B44);
        g->PixelStorei(0x0D05, 1);
        g->ReadPixels(0, 0, W, H, 0x1908, 0x1401, px);
        for (i = 0; i < (u32)W * H; i++) {
            const u8 *q = px + i * 4;
            double z;
            if (q[0] == 255 && q[1] == 0 && q[2] == 255) continue;
            lod = (q[0] * 4 + 127) / 255;
            if (lod > 3) lod = 3;
            z = q[1] / 255.0 + q[2] / 255.0 / 255.0;
            count[lod]++;
            sum[lod] += z;
            if (z < lo[lod]) lo[lod] = z;
            if (z > hi[lod]) hi[lod] = z;
            if (q[1] == 0 && q[2] == 0) zero[lod]++;
        }
        used = (size_t)snprintf(line, sizeof(line), "gles-landscape-state-depth-%s: no depth test, the depth by LOD:", way ? "frag" : "vs");
        for (lod = 0; lod < 4; lod++)
            used += (size_t)snprintf(line + used, sizeof(line) - used, " LOD %d %.1f%% of the picture, depth %.5f to %.5f (mean %.5f), at 0 %.0f;", lod,
                                     count[lod] * 100.0 / ((double)W * H), count[lod] ? lo[lod] : 0.0, count[lod] ? hi[lod] : 0.0,
                                     count[lod] ? sum[lod] / count[lod] : 0.0, zero[lod]);
        snprintf(line + used, sizeof(line) - used, " glGetError 0x%x", (unsigned)g->GetError());
        say(user, line);
    }
    if (zprog) g->DeleteProgram(zprog);
    /*
     * The game's state is wrong where it covers much less than its patches all at LOD 0 do, or than no depth test does (the
     * Adreno, 0.1.0.847: 32.8% against 97.5% at LOD 0, the no-depth-test draw as short as the game's). And the rewrite to
     * texel fetches is right where it covers what LOD 0 does.
     */
    {
        bool short_lod = covered[1] > 0.05 && covered[0] < covered[1] * 0.8, short_depth = covered[3] > 0.05 && covered[0] < covered[3] * 0.5;
        bool fetch_short = covered[1] > 0.05 && covered[4] < covered[1] * 0.8;
        if (short_lod || short_depth || covered[1] <= 0.05) wrong++;
        if (fetch_short) wrong++;
        snprintf(text, sizeof(text),
                 "gles-landscape-state: %s (the game's state covers %.1f%%, all at LOD 0 %.1f%%, with no depth test %.1f%%, no culling %.1f%%; "
                 "its heights read as texel fetches %.1f%%, %s)",
                 covered[1] <= 0.05 ? "WRONG (nothing drawn even at LOD 0)" : short_lod ? "WRONG (the patches past LOD 0 are short)" : short_depth ? "WRONG" : "right",
                 covered[0] * 100.0, covered[1] * 100.0, covered[3] * 100.0, covered[2] * 100.0, covered[4] * 100.0, fetch_short ? "WRONG" : "right");
        say(user, text);
    }
    g->UseProgram(0);
    g->DeleteProgram(prog);
    if (fetch_prog) g->DeleteProgram(fetch_prog);
    for (a = 4; a >= 0; a--) {
        g->ActiveTexture(0x84C0 + (u32)a);
        g->BindTexture(0x0DE1, 0);
    }
    g->BindFramebuffer(0x8D40, 0);
    g->DeleteFramebuffers(1, &fbo);
    g->DeleteRenderbuffers(1, &depth);
    g->DeleteTextures(1, &target);
    g->DeleteTextures(1, &height);
    g->DeleteBuffers(1, &vb);
    g->DeleteBuffers(1, &ib);
    g->DeleteBuffers(1, &ibuf);
    g->ClearDepthf(1.0f);
    g->DepthFunc(0x0201);
    g->CullFace(0x0405);
    g->FrontFace(0x0901);
    free(hm);
    free(half);
    free(px);
    return wrong;
}

/*
 * A file of a probe check's given, from the data folder's <prefix>\ or else its root's <prefix>-<name>, as text (its size in
 * *size); NULL where neither has it -- and where one is there but could not be read, a line of `check`'s says why: the HP
 * Elite x3's Device Portal put probe-draw-vs.glsl and probe-draw-fs.glsl in LocalState with its answer "Update file access
 * failed ... denied" (0.1.0.844), and the probe drew its own shaders without a word.
 */
static char *probe_file_read(const char *dir, const char *data, const char *prefix, const char *check, const char *name, size_t *size,
                             void (*say)(void *user, const char *line), void *user)
{
    int at;
    for (at = 0; at < 2; at++) {
        char *path = at ? mg_sprintf("%s/%s-%s", data, prefix, name) : dir ? mg_sprintf("%s/%s", dir, name) : NULL, *text;
        u8 *got;
        mg_stat st;
        if (!path) continue;
        got = mg_file_read_all(path, size);
        if (got) {
            text = (char *)realloc(got, *size + 1);
            if (!text) {
                free(got);
                free(path);
                return NULL;
            }
            text[*size] = 0;
            free(path);
            return text;
        }
        if (mg_path_stat(path, &st, NULL)) {
            int err = 0;
            mg_file *f = mg_file_open(path, MG_O_READ, &err);
            u32 windows = f ? 0 : mg_host_last_error();
            char line[900];
            if (f) mg_file_close(f);
            snprintf(line, sizeof(line), "%s: %s is there (%llu bytes) but was not read: %s (error %d, Windows error %u)", check, path,
                     (unsigned long long)st.size, f ? "it opens, but reading it whole failed" : "it does not open", err, (unsigned)windows);
            say(user, line);
        }
        free(path);
    }
    return NULL;
}

/* The landscape check's: probe-draw\<name>, or probe-draw-<name> in the data folder's root. */
static char *land_read(const char *dir, const char *data, const char *name, size_t *size, void (*say)(void *user, const char *line), void *user)
{
    return probe_file_read(dir, data, "probe-draw", "gles-landscape", name, size, say, user);
}

/* The landscape check (above): how many of its terms came out black, -1 where it could not be drawn. */
static int land_check(const dc_gl *g, void (*say)(void *user, const char *line), void *user)
{
    static const char k_out[] = "(out_FragColor0 = vec4(outColor));";
    static const struct { const char *name, *expr, *alt; } k_terms[] = {
        { "outColor", NULL, NULL },
        { "colorMap", "vec4(colorMapFetch.rgb, 1.0)", NULL },
        { "colorMapAlpha", "vec4(colorMapFetch.aaa, 1.0)", NULL },
        { "tileColor", "vec4(tileColor.rgb, 1.0)", NULL },
        { "hMap", "vec4(hMap.rgb, 1.0)", NULL },
        { "mask", "vec4(mask.rgb, 1.0)", NULL },
        { "mask2", "vec4(mask2.rgb, 1.0)", NULL },
        { "shadowColor", "vec4(shadowColor, 1.0)", NULL },
        { "blend", "vec4(inliner_7_result, 1.0)", "vec4(blend, 1.0)" },
    };
    static const float k_tiling[4] = { 1.0f, 8.0f, 64.0f, 512.0f };
    float buffer[28] = { 0.5f, 0.45f, 0.4f, 0.15f, 0.45f, 0.5f, 0.4f, 0.0f, 0.4f, 0.45f, 0.5f, 0.0f, 0.5f, 0.5f, 0.5f, 0.0f,
                         1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.1f, 0.1f, 0.1f, 0.1f };
    float fog[4] = { 0.5f, 0.6f, 0.7f, 0.0f };
    const char *data = megler_data_dir();
    char *dir = data ? mg_sprintf("%s/probe-draw", data) : NULL, *path = NULL, *fs = NULL, *vs = NULL, text[400];
    mg_stat st;
    bool folder, own_fs = false, own_uniforms = false;
    size_t fs_size = 0, t;
    u32 tex[4] = { 0, 0, 0, 0 }, target = 0, fbo = 0, buffer_name = 0;
    u8 *px = (u8 *)malloc(256 * 256 * 4);
    int black = 0, q, u;
    if (dir && !mg_path_stat(dir, &st, NULL)) mg_path_mkdirs(dir);
    folder = dir && mg_path_stat(dir, &st, NULL);
    if (data) {
        size_t size = 0;
        char *text_u;
        fs = land_read(folder ? dir : NULL, data, "fs.glsl", &fs_size, say, user);
        own_fs = fs != NULL;
        vs = land_read(folder ? dir : NULL, data, "vs.glsl", &size, say, user);
        text_u = land_read(folder ? dir : NULL, data, "uniforms.txt", &size, say, user);
        if (text_u) {
            char *at, *end;
            {
                at = strstr(text_u, "FP_Buffer0");
                for (u = 0, at = at ? at + 10 : NULL; at && u < 28; u++) {
                    float v = strtof(at, &end);
                    if (end == at) break;
                    buffer[u] = v;
                    at = end;
                }
                at = strstr(text_u, "fog");
                for (u = 0, at = at ? at + 3 : NULL; at && u < 4; u++) {
                    float v = strtof(at, &end);
                    if (end == at) break;
                    fog[u] = v;
                    at = end;
                }
                own_uniforms = true;
                free(text_u);
            }
        }
    }
    if (!own_fs) {
        fs = mg_strdup(k_land_fs);
        fs_size = fs ? strlen(fs) : 0;
    }
    snprintf(text, sizeof(text), "gles-landscape: the fragment shader %s, the vertex shader of the game's way %s, the uniforms %s",
             own_fs ? "given (probe-draw\\fs.glsl or probe-draw-fs.glsl)" : "built in", vs ? "given (probe-draw\\vs.glsl or probe-draw-vs.glsl)" : "built in",
             own_uniforms ? "given (probe-draw\\uniforms.txt or probe-draw-uniforms.txt)" : "built in");
    say(user, text);
    if (!fs || !px) {
        say(user, "gles-landscape: not run (no memory)");
        free(fs);
        free(px);
        free(dir);
        return -1;
    }
    tex[0] = land_texture(g, 0, 512, 5, 5, false);
    tex[1] = land_texture(g, 2, 256, 0, 0, true);
    tex[2] = land_texture(g, 3, 256, 0, 0, true);
    tex[3] = land_texture(g, 1, 1024, 6, 6, false);
    if (!tex[0] || !tex[1] || !tex[2] || !tex[3]) {
        say(user, "gles-landscape: not run (no memory for its textures)");
        black = -1;
        goto done;
    }
    g->GenTextures(1, &target);
    g->BindTexture(0x0DE1, target);
    g->TexImage2D(0x0DE1, 0, 0x8058, 256, 256, 0, 0x1908, 0x1401, NULL);
    g->GenFramebuffers(1, &fbo);
    g->BindFramebuffer(0x8D40, fbo);
    g->FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
    g->GenBuffers(1, &buffer_name);
    for (t = 0; t < MG_COUNT(k_terms); t++) {
        const char *expr = k_terms[t].expr, *at = strstr(fs, k_out), *src_c;
        char *src, log[300] = "";
        u32 vsh, fsh, prog;
        i32 ok = 0;
        double sum[4][4];
        u32 i, e;
        bool dark = true;
        if (expr && k_terms[t].alt && !strstr(fs, "inliner_7_result")) expr = k_terms[t].alt;
        if (expr && !at) {
            snprintf(text, sizeof(text), "gles-landscape-%s: not drawn (the shader's last line is not \"%s\")", k_terms[t].name, k_out);
            say(user, text);
            continue;
        }
        src = (char *)malloc(fs_size + 200);
        if (!src) break;
        if (expr) {
            memcpy(src, fs, (size_t)(at - fs));
            snprintf(src + (at - fs), fs_size + 200 - (size_t)(at - fs), "(out_FragColor0 = %s);%s", expr, at + strlen(k_out));
        } else {
            memcpy(src, fs, fs_size + 1);
        }
        src_c = src;
        vsh = g->CreateShader(0x8B31);
        fsh = g->CreateShader(0x8B30);
        {
            const char *vs = k_land_vs;
            g->ShaderSource(vsh, 1, &vs, NULL);
        }
        g->ShaderSource(fsh, 1, &src_c, NULL);
        g->CompileShader(vsh);
        g->CompileShader(fsh);
        g->GetShaderiv(fsh, 0x8B81, &ok);
        if (!ok) g->GetShaderInfoLog(fsh, (i32)sizeof(log), NULL, log);
        prog = g->CreateProgram();
        g->AttachShader(prog, vsh);
        g->AttachShader(prog, fsh);
        g->BindAttribLocation(prog, 0, "p");
        g->LinkProgram(prog);
        g->GetProgramiv(prog, 0x8B82, &ok);
        g->DeleteShader(vsh);
        g->DeleteShader(fsh);
        free(src);
        if (!ok) {
            snprintf(text, sizeof(text), "gles-landscape-%s: not drawn (the program did not link%s%s)", k_terms[t].name, log[0] ? ": " : "", log);
            say(user, text);
            g->DeleteProgram(prog);
            black++;
            continue;
        }
        g->UseProgram(prog);
        for (u = 0; u < 4; u++) {
            char name[32];
            snprintf(name, sizeof(name), "FragmentTexture%d", u);
            g->ActiveTexture(0x84C0 + (u32)u);
            g->BindTexture(0x0DE1, tex[u]);
            g->Uniform1i(g->GetUniformLocation(prog, name), u);
        }
        g->ActiveTexture(0x84C0);
        g->Uniform4fv(g->GetUniformLocation(prog, "FP_Buffer0"), 7, buffer);
        g->Uniform4fv(g->GetUniformLocation(prog, "fog"), 1, fog);
        g->BindFramebuffer(0x8D40, fbo);
        for (q = 0; q < 4; q++) {
            g->Viewport((q & 1) * 128, (q >> 1) * 128, 128, 128);
            g->Uniform2f(g->GetUniformLocation(prog, "tiling"), k_tiling[q], k_tiling[q]);
            dc_quad(g, buffer_name, -1.0f, 1.0f);
        }
        memset(px, 0, 256 * 256 * 4);
        g->PixelStorei(0x0D05, 1);
        g->ReadPixels(0, 0, 256, 256, 0x1908, 0x1401, px);
        e = g->GetError();
        memset(sum, 0, sizeof(sum));
        for (i = 0; i < 256 * 256; i++) {
            int quarter = (i % 256 >= 128) + (i / 256 >= 128) * 2, c;
            for (c = 0; c < 4; c++) sum[quarter][c] += px[i * 4 + c];
        }
        for (q = 0; q < 4; q++)
            if (sum[q][0] / 16384 >= 3 || sum[q][1] / 16384 >= 3 || sum[q][2] / 16384 >= 3) dark = false;
        if (dark || e) black++;
        snprintf(text, sizeof(text),
                 "gles-landscape-%s: %s (means by tiling 1/8/64/512: %.0f %.0f %.0f | %.0f %.0f %.0f | %.0f %.0f %.0f | %.0f %.0f %.0f; glGetError 0x%x)",
                 k_terms[t].name, dark ? "BLACK" : e ? "WRONG" : "right", sum[0][0] / 16384, sum[0][1] / 16384, sum[0][2] / 16384, sum[1][0] / 16384,
                 sum[1][1] / 16384, sum[1][2] / 16384, sum[2][0] / 16384, sum[2][1] / 16384, sum[2][2] / 16384, sum[3][0] / 16384, sum[3][1] / 16384,
                 sum[3][2] / 16384, (unsigned)e);
        say(user, text);
        if (folder && (own_fs || own_uniforms)) {
            path = mg_sprintf("%s/probe-landscape-%s.bmp", dir, k_terms[t].name);
            if (path) land_bmp(path, px, 256, 256);
            free(path);
            path = NULL;
        }
        g->UseProgram(0);
        g->DeleteProgram(prog);
    }
    {
        /* The game's way with the values the game's own draw read on the phone, or those given. */
        static const float k_game_fp[28] = { 0.64f, 0.59904f, 0.384f, 0.15f, 1.0f, 0.870588f, 0.694118f, 0.0f, 0.898039f, 0.827451f, 0.729412f, 0.0f,
                                             1.0f, 0.898039f, 0.729412f, 0.0f, 0.480117f, 0.295f, 0.121144f, 0.28f, 0.35f, 0.365f, 0.35f, 0.35f,
                                             0.0625933f, 0.08f, 0.12f, 0.184855f };
        int game = land_game(g, say, user, tex, fbo, px, vs, own_fs ? fs : NULL, own_uniforms ? buffer : k_game_fp, dir,
                             folder && (own_fs || own_uniforms || vs));
        black += game < 0 ? 1 : game;
        black += vtf_lod_check(g, say, user);
        black += vtf_attr_checks(g, say, user);
        black += stream_checks(g, say, user);
        black += land_state(g, say, user, tex, vs, own_fs ? fs : NULL, own_uniforms ? buffer : k_game_fp);
    }
done:
    for (u = 4; u >= 0; u--) {
        g->ActiveTexture(0x84C0 + (u32)u);
        g->BindTexture(0x0DE1, 0);
    }
    g->BindFramebuffer(0x8D40, 0);
    if (fbo) g->DeleteFramebuffers(1, &fbo);
    if (target) g->DeleteTextures(1, &target);
    if (buffer_name) g->DeleteBuffers(1, &buffer_name);
    g->DeleteTextures(4, tex);
    g->PixelStorei(0x0CF5, 1);
    g->PixelStorei(0x0D05, 4);
    while (g->GetError()) {}
    free(fs);
    free(vs);
    free(px);
    free(dir);
    return black;
}

/* The colours of the mip checks' five levels: red, green, blue, white, grey, as RGB 4-bit, 5/6/5-bit and 8-bit. */
static const u8 k_mip_rgb[5][3] = { { 255, 0, 0 }, { 0, 255, 0 }, { 0, 0, 255 }, { 255, 255, 255 }, { 132, 130, 132 } };

/* A level's texel in a 16-bit format (kind 1 RGBA4444, 2 RGB565, 3 RGBA5551), opaque. */
static u16 mip_texel(int kind, const u8 rgb[3])
{
    if (kind == 1) return (u16)((rgb[0] >> 4) << 12 | (rgb[1] >> 4) << 8 | (rgb[2] >> 4) << 4 | 15);
    if (kind == 2) return (u16)((rgb[0] >> 3) << 11 | (rgb[1] >> 2) << 5 | (rgb[2] >> 3));
    return (u16)((rgb[0] >> 3) << 11 | (rgb[1] >> 3) << 6 | (rgb[2] >> 3) << 1 | 1);
}

/* What a level's texel reads back as, 0xRRGGBBAA, by the format (kind 0 RGBA8, 1-3 as mip_texel, 4 DXT5, 5 BC1: 5/6/5). */
static u32 mip_want(int kind, const u8 rgb[3])
{
    u32 r = rgb[0], g = rgb[1], b = rgb[2];
    if (kind == 1) {
        r = (r >> 4) * 17;
        g = (g >> 4) * 17;
        b = (b >> 4) * 17;
    } else if (kind >= 2) {
        r = (r >> 3) << 3 | (r >> 3) >> 2;
        g = kind == 3 ? ((g >> 3) << 3 | (g >> 3) >> 2) : ((g >> 2) << 2 | (g >> 2) >> 4);
        b = (b >> 3) << 3 | (b >> 3) >> 2;
    }
    return r << 24 | g << 16 | b << 8 | 255;
}

int mg_egl_draw_checks(void (*say)(void *user, const char *line), void *user)
{
    static const char *const quad_vs = "#version 300 es\nin vec2 p; out vec2 uv; void main() { uv = p * 0.5 + 0.5; gl_Position = vec4(p, 0.0, 1.0); }";
    static const char *const texel_fs = "#version 300 es\nprecision highp float; uniform sampler2D t; in vec2 uv; out vec4 o; void main() { o = texture(t, uv); }";
    static const char *const lod_fs = "#version 300 es\nprecision highp float; uniform sampler2D t; uniform float lod; out vec4 o;\n"
                                      "void main() { o = textureLod(t, vec2(0.5, 0.5), lod); }";
    static const char *const k_mip_names[6] = { "rgba8", "rgba4444", "rgb565", "rgba5551", "dxt5", "bc1" };
    static const char *const depth_vs = "#version 300 es\nin vec2 p; uniform float z; void main() { gl_Position = vec4(p, z, 1.0); }";
    static const char *const depth_fs = "#version 300 es\nprecision mediump float; out vec4 o; void main() { o = vec4(1.0); }";
    static const char *const shadow_fs = "#version 300 es\nprecision highp float; precision highp sampler2DArrayShadow;\n"
                                         "uniform sampler2DArrayShadow s; uniform float layer; uniform float ref; in vec2 uv; out vec4 o;\n"
                                         "void main() { float v = texture(s, vec4(uv, layer, ref)); o = vec4(v, v, v, 1.0); }";
    /* The texel formats: four texels each, as the app's bytes, and the colours they are (0xRRGGBBAA). */
    static const struct { const char *name; u32 format, type; u16 texels[4]; u32 want[4]; } k_texels[] = {
        { "rgba4444", 0x1908, 0x8033, { 0xF00F, 0x0F0F, 0x00FF, 0x842C }, { 0xFF0000FF, 0x00FF00FF, 0x0000FFFF, 0x884422CC } },
        { "rgb565", 0x1907, 0x8363, { 0xF800, 0x07E0, 0x001F, 0x8410 }, { 0xFF0000FF, 0x00FF00FF, 0x0000FFFF, 0x848284FF } },
        { "rgba5551", 0x1908, 0x8034, { 0xF801, 0x07C1, 0x003F, 0x8420 }, { 0xFF0000FF, 0x00FF00FF, 0x0000FFFF, 0x848484 << 8 } },
    };
    static const struct { u32 internal, format, type, attachment; const char *name; } k_depths[] = {
        { 0x81A5, 0x1902, 0x1403, 0x8D00, "DEPTH_COMPONENT16" },
        { 0x81A6, 0x1902, 0x1405, 0x8D00, "DEPTH_COMPONENT24" },
        { 0x8CAC, 0x1902, 0x1406, 0x8D00, "DEPTH_COMPONENT32F" },
        { 0x88F0, 0x84F9, 0x84FA, 0x821A, "DEPTH24_STENCIL8" },
    };
    /* Each layer read at a reference, left and right: whether the comparison holds (ref <= the depth). */
    static const struct { int layer; float ref; int left, right; } k_reads[] = {
        { 0, 0.1f, 1, 1 }, { 0, 0.4f, 0, 0 }, { 1, 0.4f, 0, 1 }, { 1, 0.2f, 1, 1 }, { 2, 0.7f, 1, 1 }, { 2, 0.9f, 0, 0 },
    };
    static const float k_clear[3] = { 0.2f, 0.5f, 0.8f };
    static const u8 k_rgba8[16] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 0x88, 0x44, 0x22, 0xCC };
    dc_gl g;
    void **slots = (void **)&g;
    u32 texel_program, depth_program, shadow_program, lod_program, buffer = 0, target = 0, fbo = 0, tex;
    char text[300];
    size_t i;
    int wrong = 0, k, n, layer;
    for (i = 0; i < MG_COUNT(k_dc_names); i++)
        if (!(slots[i] = angle(k_dc_names[i]))) {
            snprintf(text, sizeof(text), "gles-draw-checks: not run (no %s)", k_dc_names[i]);
            say(user, text);
            return -1;
        }
    while (g.GetError()) {}
    texel_program = dc_program(&g, quad_vs, texel_fs);
    depth_program = dc_program(&g, depth_vs, depth_fs);
    shadow_program = dc_program(&g, quad_vs, shadow_fs);
    lod_program = dc_program(&g, quad_vs, lod_fs);
    if (!texel_program || !depth_program || !shadow_program || !lod_program) {
        say(user, "gles-draw-checks: not run (its programs of OpenGL ES 3.00 did not link)");
        if (texel_program) g.DeleteProgram(texel_program);
        if (depth_program) g.DeleteProgram(depth_program);
        if (shadow_program) g.DeleteProgram(shadow_program);
        if (lod_program) g.DeleteProgram(lod_program);
        return -1;
    }
    g.GenBuffers(1, &buffer);
    g.GenFramebuffers(1, &fbo);
    g.GenTextures(1, &target);
    g.BindTexture(0x0DE1, target);
    g.TexImage2D(0x0DE1, 0, 0x8058, 16, 16, 0, 0x1908, 0x1401, NULL);
    g.PixelStorei(0x0CF5, 1);
    g.PixelStorei(0x0D05, 1);

    /* The texel formats, RGBA8 first: each texel of 2x2 drawn into a pixel of 2x2. */
    for (k = -1; k < (int)MG_COUNT(k_texels); k++) {
        u8 px[16];
        u32 got[4];
        bool bad = false;
        memset(px, 7, sizeof(px));
        g.GenTextures(1, &tex);
        g.BindTexture(0x0DE1, tex);
        if (k < 0) g.TexImage2D(0x0DE1, 0, 0x1908, 2, 2, 0, 0x1908, 0x1401, k_rgba8);
        else g.TexImage2D(0x0DE1, 0, (i32)k_texels[k].format, 2, 2, 0, k_texels[k].format, k_texels[k].type, k_texels[k].texels);
        g.TexParameteri(0x0DE1, 0x2801, 0x2600);
        g.TexParameteri(0x0DE1, 0x2800, 0x2600);
        g.BindFramebuffer(0x8D40, fbo);
        g.FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
        g.Viewport(0, 0, 2, 2);
        g.UseProgram(texel_program);
        g.ActiveTexture(0x84C0);
        g.BindTexture(0x0DE1, tex);
        g.Uniform1i(g.GetUniformLocation(texel_program, "t"), 0);
        dc_quad(&g, buffer, -1.0f, 1.0f);
        g.ReadPixels(0, 0, 2, 2, 0x1908, 0x1401, px);
        for (n = 0; n < 4; n++) {
            u32 want = k < 0 ? (u32)k_rgba8[n * 4] << 24 | (u32)k_rgba8[n * 4 + 1] << 16 | (u32)k_rgba8[n * 4 + 2] << 8 | k_rgba8[n * 4 + 3] : k_texels[k].want[n];
            int c;
            got[n] = (u32)px[n * 4] << 24 | (u32)px[n * 4 + 1] << 16 | (u32)px[n * 4 + 2] << 8 | px[n * 4 + 3];
            for (c = 0; c < 4; c++) {
                int d = (int)((got[n] >> (24 - 8 * c)) & 255) - (int)((want >> (24 - 8 * c)) & 255);
                if (d > 3 || d < -3) bad = true;
            }
        }
        if (bad) wrong++;
        snprintf(text, sizeof(text), "gles-sample-%s: %s (texels read back %08x %08x %08x %08x)", k < 0 ? "rgba8" : k_texels[k].name, bad ? "WRONG" : "right",
                 (unsigned)got[0], (unsigned)got[1], (unsigned)got[2], (unsigned)got[3]);
        say(user, text);
        g.DeleteTextures(1, &tex);
    }

    /*
     * A colour texture sampled through sampler2D with a comparison set (GL_TEXTURE_COMPARE_MODE GL_COMPARE_REF_TO_TEXTURE,
     * GL_LEQUAL): on the texture itself, then on a sampler object bound to its unit, as a game's shared sampler states
     * may carry one. OpenGL ES applies a comparison to depth textures alone: a colour texture reads its texels all the same.
     * ANGLE over Direct3D 11 gives the comparison to Direct3D's sampler whatever the texture is, and a driver may read a
     * colour texture through a comparison sampler as nothing.
     */
    for (k = 0; k < 2; k++) {
        u8 px[16];
        u32 got[4], sampler = 0;
        bool bad = false;
        memset(px, 7, sizeof(px));
        g.GenTextures(1, &tex);
        g.BindTexture(0x0DE1, tex);
        g.TexImage2D(0x0DE1, 0, 0x1908, 2, 2, 0, 0x1908, 0x1401, k_rgba8);
        g.TexParameteri(0x0DE1, 0x2801, 0x2600);
        g.TexParameteri(0x0DE1, 0x2800, 0x2600);
        if (k == 0) {
            g.TexParameteri(0x0DE1, 0x884C, 0x884E);
            g.TexParameteri(0x0DE1, 0x884D, 0x0203);
        } else {
            g.GenSamplers(1, &sampler);
            g.SamplerParameteri(sampler, 0x2801, 0x2600);
            g.SamplerParameteri(sampler, 0x2800, 0x2600);
            g.SamplerParameteri(sampler, 0x884C, 0x884E);
            g.SamplerParameteri(sampler, 0x884D, 0x0203);
        }
        g.BindFramebuffer(0x8D40, fbo);
        g.FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
        g.Viewport(0, 0, 2, 2);
        g.UseProgram(texel_program);
        g.ActiveTexture(0x84C0);
        g.BindTexture(0x0DE1, tex);
        if (sampler) g.BindSampler(0, sampler);
        g.Uniform1i(g.GetUniformLocation(texel_program, "t"), 0);
        dc_quad(&g, buffer, -1.0f, 1.0f);
        g.ReadPixels(0, 0, 2, 2, 0x1908, 0x1401, px);
        if (sampler) {
            g.BindSampler(0, 0);
            g.DeleteSamplers(1, &sampler);
        }
        for (n = 0; n < 4; n++) {
            got[n] = (u32)px[n * 4] << 24 | (u32)px[n * 4 + 1] << 16 | (u32)px[n * 4 + 2] << 8 | px[n * 4 + 3];
            if (memcmp(px + n * 4, k_rgba8 + n * 4, 4)) bad = true;
        }
        if (g.GetError()) bad = true;
        if (bad) wrong++;
        snprintf(text, sizeof(text), "gles-sample-compare-%s: %s (an RGBA8 texture with a comparison set%s, read back %08x %08x %08x %08x)",
                 k ? "sampler" : "texture", bad ? "WRONG" : "right", k ? " on its sampler object" : "", (unsigned)got[0], (unsigned)got[1], (unsigned)got[2],
                 (unsigned)got[3]);
        say(user, text);
        g.DeleteTextures(1, &tex);
        while (g.GetError()) {}
    }

    /*
     * Each format's mip levels: 16x16 down to 1x1, five levels each of one colour of its own (the app's own levels, as a
     * game uploads them -- DXT5 and BC1 as the core gives decoded ASTC to ANGLE), sampled at each level by textureLod with
     * NEAREST_MIPMAP_NEAREST. A level that reads back wrong is what a game sees where that level is drawn: far away.
     */
    for (k = 0; k < 6; k++) {
        u32 got[5];
        bool bad = false;
        int level;
        g.GenTextures(1, &tex);
        g.BindTexture(0x0DE1, tex);
        for (level = 0; level < 5; level++) {
            int side = 16 >> level, t;
            u8 data[16 * 16 * 4];
            if (k == 0) {
                for (t = 0; t < side * side; t++) {
                    memcpy(data + t * 4, k_mip_rgb[level], 3);
                    data[t * 4 + 3] = 255;
                }
                g.TexImage2D(0x0DE1, level, 0x1908, side, side, 0, 0x1908, 0x1401, data);
            } else if (k <= 3) {
                u16 v = mip_texel(k, k_mip_rgb[level]);
                for (t = 0; t < side * side; t++) memcpy(data + t * 2, &v, 2);
                g.TexImage2D(0x0DE1, level, k == 2 ? 0x1907 : 0x1908, side, side, 0, k == 2 ? 0x1907 : 0x1908, k == 1 ? 0x8033 : k == 2 ? 0x8363 : 0x8034,
                             data);
            } else {
                /* One colour a block: both ends that colour, every index 0 (DXT5's alpha 255 throughout). */
                u16 c = mip_texel(2, k_mip_rgb[level]);
                int blocks = side >= 4 ? (side / 4) * (side / 4) : 1, size = k == 4 ? 16 : 8;
                for (t = 0; t < blocks; t++) {
                    u8 *b = data + t * size;
                    memset(b, 0, (size_t)size);
                    if (k == 4) {
                        b[0] = b[1] = 255;
                        b += 8;
                    }
                    b[0] = b[2] = (u8)c;
                    b[1] = b[3] = (u8)(c >> 8);
                }
                g.CompressedTexImage2D(0x0DE1, level, k == 4 ? 0x83F3 : 0x83F0, side, side, 0, blocks * size, data);
            }
        }
        g.BindFramebuffer(0x8D40, fbo);
        g.FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
        g.UseProgram(lod_program);
        g.ActiveTexture(0x84C0);
        g.BindTexture(0x0DE1, tex);
        g.Uniform1i(g.GetUniformLocation(lod_program, "t"), 0);
        /* Point sampled (NEAREST_MIPMAP_NEAREST), then filtered (LINEAR_MIPMAP_LINEAR, as a game's ground is): a level of one colour reads as it either way. */
        for (int filtered = 0; filtered < 2; filtered++) {
            bad = false;
            g.TexParameteri(0x0DE1, 0x2801, filtered ? 0x2703 : 0x2700);
            g.TexParameteri(0x0DE1, 0x2800, filtered ? 0x2601 : 0x2600);
            for (level = 0; level < 5; level++) {
                u8 px[4] = { 7, 7, 7, 7 };
                u32 want = mip_want(k, k_mip_rgb[level]);
                int c;
                g.Viewport(0, 0, 16, 16);
                g.Uniform1f(g.GetUniformLocation(lod_program, "lod"), (float)level);
                dc_quad(&g, buffer, -1.0f, 1.0f);
                g.ReadPixels(8, 8, 1, 1, 0x1908, 0x1401, px);
                got[level] = (u32)px[0] << 24 | (u32)px[1] << 16 | (u32)px[2] << 8 | px[3];
                for (c = 0; c < 4; c++) {
                    int d = (int)((got[level] >> (24 - 8 * c)) & 255) - (int)((want >> (24 - 8 * c)) & 255);
                    if (d > 4 || d < -4) bad = true;
                }
            }
            if (g.GetError()) bad = true;
            if (bad) wrong++;
            snprintf(text, sizeof(text), "gles-mips-%s%s: %s (levels 16x16 to 1x1 read back %08x %08x %08x %08x %08x)", k_mip_names[k], filtered ? "-linear" : "",
                     bad ? "WRONG" : "right", (unsigned)got[0], (unsigned)got[1], (unsigned)got[2], (unsigned)got[3], (unsigned)got[4]);
            say(user, text);
        }
        g.DeleteTextures(1, &tex);
        while (g.GetError()) {}
    }

    /* The depth arrays: each layer its own depth, the middle one's left half nearer; then compared, left and right. */
    for (k = 0; k < (int)MG_COUNT(k_depths); k++) {
        u32 layers[3] = { 0, 0, 0 };
        u32 status[3] = { 0, 0, 0 }, made, e;
        char got[80] = "";
        bool bad = false;
        g.GenTextures(1, &tex);
        g.BindTexture(0x8C1A, tex);
        g.TexImage3D(0x8C1A, 0, (i32)k_depths[k].internal, 16, 16, 3, 0, k_depths[k].format, k_depths[k].type, NULL);
        g.TexParameteri(0x8C1A, 0x2801, 0x2601);
        g.TexParameteri(0x8C1A, 0x2800, 0x2601);
        g.TexParameteri(0x8C1A, 0x2802, 0x812F);
        g.TexParameteri(0x8C1A, 0x2803, 0x812F);
        g.TexParameteri(0x8C1A, 0x884C, 0x884E);
        g.TexParameteri(0x8C1A, 0x884D, 0x0203);
        made = g.GetError();
        g.GenFramebuffers(3, layers);
        for (layer = 0; layer < 3; layer++) {
            static const u32 none = 0;
            g.BindFramebuffer(0x8D40, layers[layer]);
            g.FramebufferTextureLayer(0x8D40, k_depths[k].attachment, tex, 0, layer);
            g.DrawBuffers(1, &none);
            status[layer] = g.CheckFramebufferStatus(0x8D40);
            g.Viewport(0, 0, 16, 16);
            g.DepthMask(1);
            g.ClearDepthf(k_clear[layer]);
            g.Clear(0x0100 | (k_depths[k].attachment == 0x821A ? 0x0400 : 0));
            if (layer == 1) {
                g.Enable(0x0B71);
                g.DepthFunc(0x0201);
                g.UseProgram(depth_program);
                g.Uniform1f(g.GetUniformLocation(depth_program, "z"), -0.4f);
                dc_quad(&g, buffer, -1.0f, 0.0f);
                g.Disable(0x0B71);
            }
        }
        g.BindFramebuffer(0x8D40, fbo);
        g.FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
        g.UseProgram(shadow_program);
        g.ActiveTexture(0x84C0);
        g.BindTexture(0x8C1A, tex);
        g.Uniform1i(g.GetUniformLocation(shadow_program, "s"), 0);
        for (n = 0; n < (int)MG_COUNT(k_reads); n++) {
            u8 left[4] = { 7, 7, 7, 7 }, right[4] = { 7, 7, 7, 7 };
            size_t used = strlen(got);
            g.Viewport(0, 0, 16, 16);
            g.ClearColor(0.5f, 0.5f, 0.5f, 1.0f);
            g.Clear(0x4000);
            g.Uniform1f(g.GetUniformLocation(shadow_program, "layer"), (float)k_reads[n].layer);
            g.Uniform1f(g.GetUniformLocation(shadow_program, "ref"), k_reads[n].ref);
            dc_quad(&g, buffer, -1.0f, 1.0f);
            g.ReadPixels(3, 8, 1, 1, 0x1908, 0x1401, left);
            g.ReadPixels(12, 8, 1, 1, 0x1908, 0x1401, right);
            if (left[0] != (k_reads[n].left ? 255 : 0) || right[0] != (k_reads[n].right ? 255 : 0)) bad = true;
            snprintf(got + used, sizeof(got) - used, "%s%02x/%02x", n ? " " : "", left[0], right[0]);
        }
        e = g.GetError();
        if (made || e || status[0] != 0x8CD5 || status[1] != 0x8CD5 || status[2] != 0x8CD5) bad = true;
        if (bad) wrong++;
        snprintf(text, sizeof(text), "gles-shadow-array-%s: %s (layers %x %x %x; compared, left/right: %s, should be ff/ff 00/00 00/ff ff/ff ff/ff 00/00; "
                 "glGetError 0x%x, 0x%x)", k_depths[k].name, bad ? "WRONG" : "right", (unsigned)status[0], (unsigned)status[1], (unsigned)status[2], got,
                 (unsigned)made, (unsigned)e);
        say(user, text);
        g.BindFramebuffer(0x8D40, 0);
        g.DeleteFramebuffers(3, layers);
        g.DeleteTextures(1, &tex);
        while (g.GetError()) {}
    }
    g.BindFramebuffer(0x8D40, 0);
    g.UseProgram(0);
    {
        int black = land_check(&g, say, user);
        wrong += black < 0 ? 1 : black;
    }
    g.DeleteFramebuffers(1, &fbo);
    g.DeleteTextures(1, &target);
    g.DeleteBuffers(1, &buffer);
    g.DeleteProgram(texel_program);
    g.DeleteProgram(depth_program);
    g.DeleteProgram(shadow_program);
    g.DeleteProgram(lod_program);
    g.PixelStorei(0x0CF5, 4);
    g.PixelStorei(0x0D05, 4);
    while (g.GetError()) {}
    return wrong;
}

/*
 * The cube checks (the flag probe-cube; the probe's, mg_egl_probe): Subway Surfers' reflective trains, drawn at its main
 * menu, hung the HP Elite x3's Adreno under ANGLE's Direct3D 11 (0.1.0.888/889: DXGI_ERROR_DEVICE_HUNG some 2.5 s after the
 * program's first draw, every context lost, every program after failing to link). The game's program is ordinary: a
 * vertex shader that bends the world (gl_Position.xy plus w squared times _BendX and _BendY) and passes on the camera's
 * offset reflected about a constant direction (_RefDir), unnormalized, a few hundred long; a fragment shader that reads a
 * 2D texture and a samplerCube with it -- the cube 256x256, one level, linear, ETC2 RGB8 given to ANGLE as
 * GL_COMPRESSED_RGB8_LOSSY_DECODE_ETC2_ANGLE (BC1 on the device; as the app gave it, decoded to RGBA8 by ANGLE, it hung too).
 * Here its pieces are drawn one at a time, the least likely to hang first, into a 64x64 framebuffer, each read back (the
 * draw waited for): a line before each draw, written out before it is made, so that the probe's step file ends with the one
 * that hung; then what it drew, or that the device is gone (and the next are not drawn). The flag probe-cube-skip-<name>
 * leaves a check out, to find what hangs after one that does. Not run without the flag probe-cube: a hang ends the device.
 * The shaders are of the same arithmetic as the game's, written here.
 */
typedef struct cube_gl {
    void (*GenTextures)(i32, u32 *);
    void (*DeleteTextures)(i32, const u32 *);
    void (*BindTexture)(u32, u32);
    void (*TexImage2D)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
    void (*CompressedTexImage2D)(u32, i32, u32, i32, i32, i32, i32, const void *);
    void (*TexStorage2D)(u32, i32, u32, i32, i32);
    void (*CompressedTexSubImage2D)(u32, i32, i32, i32, i32, i32, u32, i32, const void *);
    void (*TexParameteri)(u32, u32, i32);
    void (*GenerateMipmap)(u32);
    void (*GenFramebuffers)(i32, u32 *);
    void (*DeleteFramebuffers)(i32, const u32 *);
    void (*BindFramebuffer)(u32, u32);
    void (*FramebufferTexture2D)(u32, u32, u32, u32, i32);
    void (*Viewport)(i32, i32, i32, i32);
    void (*ClearColor)(float, float, float, float);
    void (*Clear)(u32);
    u32 (*CreateShader)(u32);
    void (*ShaderSource)(u32, i32, const char *const *, const i32 *);
    void (*CompileShader)(u32);
    u32 (*CreateProgram)(void);
    void (*AttachShader)(u32, u32);
    void (*BindAttribLocation)(u32, u32, const char *);
    void (*LinkProgram)(u32);
    void (*GetProgramiv)(u32, u32, i32 *);
    void (*UseProgram)(u32);
    void (*DeleteProgram)(u32);
    void (*DeleteShader)(u32);
    i32 (*GetUniformLocation)(u32, const char *);
    void (*Uniform1f)(i32, float);
    void (*Uniform1i)(i32, i32);
    void (*Uniform3f)(i32, float, float, float);
    void (*Uniform4fv)(i32, i32, const float *);
    void (*ActiveTexture)(u32);
    void (*VertexAttribPointer)(u32, i32, u32, u8, i32, const void *);
    void (*EnableVertexAttribArray)(u32);
    void (*DisableVertexAttribArray)(u32);
    void (*BindBuffer)(u32, u32);
    void (*DrawArrays)(u32, i32, i32);
    void (*ReadPixels)(i32, i32, i32, i32, u32, u32, void *);
    void (*PixelStorei)(u32, i32);
    u32 (*GetError)(void);
    void (*TexSubImage2D)(u32, i32, i32, i32, i32, i32, u32, u32, const void *);
    void (*GenBuffers)(i32, u32 *);
    void (*DeleteBuffers)(i32, const u32 *);
    void (*BufferData)(u32, intptr_t, const void *, u32);
} cube_gl;

static const char *const k_cube_names[] = {
    "glGenTextures", "glDeleteTextures", "glBindTexture", "glTexImage2D", "glCompressedTexImage2D", "glTexStorage2D", "glCompressedTexSubImage2D",
    "glTexParameteri", "glGenerateMipmap", "glGenFramebuffers", "glDeleteFramebuffers", "glBindFramebuffer", "glFramebufferTexture2D",
    "glViewport", "glClearColor", "glClear", "glCreateShader", "glShaderSource", "glCompileShader", "glCreateProgram", "glAttachShader",
    "glBindAttribLocation", "glLinkProgram", "glGetProgramiv", "glUseProgram", "glDeleteProgram", "glDeleteShader", "glGetUniformLocation",
    "glUniform1f", "glUniform1i", "glUniform3f", "glUniform4fv", "glActiveTexture", "glVertexAttribPointer", "glEnableVertexAttribArray",
    "glDisableVertexAttribArray", "glBindBuffer", "glDrawArrays", "glReadPixels", "glPixelStorei", "glGetError", "glTexSubImage2D",
    "glGenBuffers", "glDeleteBuffers", "glBufferData",
};

/* The game's way: the world bent, the camera's offset reflected about _RefDir (unnormalized), fog; `p` in clip space, w 1 to 3. */
static const char k_cube_bend_vs[] =
    "#version 300 es\n"
    "uniform vec3 camera; uniform vec3 refDir; uniform float bendX; uniform float bendY; uniform float lengthScale;\n"
    "in highp vec4 p; in highp vec4 uv0;\n"
    "out highp vec3 vUv; out mediump vec3 vRef;\n"
    "void main() {\n"
    "    vec4 c = vec4(p.xy * p.w, 0.5 * p.w, p.w);\n"
    "    float w2 = c.w * c.w;\n"
    "    gl_Position = vec4(c.x + w2 * bendX, c.y + w2 * bendY, c.zw);\n"
    "    vUv = vec3(uv0.xy, 0.5);\n"
    "    vec3 o = (vec3(p.x * 40.0, p.y * 40.0 - 33.8, 210.0) - camera) * lengthScale;\n"
    "    float d = dot(o, refDir);\n"
    "    vRef = refDir * -(d + d) + o;\n"
    "}\n";
/* Its fragment shader's arithmetic: the cube read with the reflection, scaled by the 2D texture's brightness, fog mixed in. */
static const char k_cube_fs[] =
    "#version 300 es\n"
    "uniform mediump vec4 fogColor; uniform mediump vec4 refColor;\n"
    "uniform mediump sampler2D mainTex; uniform mediump samplerCube refCube;\n"
    "in highp vec3 vUv; in mediump vec3 vRef;\n"
    "layout(location = 0) out mediump vec4 o;\n"
    "void main() {\n"
    "    mediump vec4 r = texture(refCube, vRef) * refColor;\n"
    "    mediump vec4 t = texture(mainTex, vUv.xy);\n"
    "    mediump float b = (t.x + t.y + t.z) * 0.495;\n"
    "    mediump vec4 c = r * b + t;\n"
    "    o = vec4(mix(fogColor.xyz, c.xyz, clamp(vUv.z, 0.0, 1.0)), c.w);\n"
    "}\n";
/* The same without the cube: the 2D texture and the fog alone. */
static const char k_cube_fs_2d[] =
    "#version 300 es\n"
    "uniform mediump vec4 fogColor; uniform mediump sampler2D mainTex;\n"
    "in highp vec3 vUv; in mediump vec3 vRef;\n"
    "layout(location = 0) out mediump vec4 o;\n"
    "void main() { mediump vec4 t = texture(mainTex, vUv.xy); o = vec4(mix(fogColor.xyz, t.xyz, clamp(vUv.z, 0.0, 1.0)), t.w); }\n";

enum { CUBE_NONE, CUBE_RGBA8, CUBE_BC1, CUBE_ETC2_LOSSY, CUBE_ETC2 };

static const struct {
    const char *name;
    int cube;        /* the cube's format (CUBE_NONE: the 2D shader) */
    int size;        /* its size */
    bool mips;       /* every level, trilinear */
    bool storage;    /* glTexStorage2D and a part of each face, as Unity makes it; else glTexImage2D/glCompressedTexImage2D */
    float length;    /* how long the reflection is: 1 as the game has it, else scaled (0.005: about one) */
    float bend;      /* _BendX and _BendY */
} k_cube_checks[] = {
    { "2d", CUBE_NONE, 0, false, false, 1.0f, 0.0f },
    { "2d-bent", CUBE_NONE, 0, false, false, 1.0f, -0.002f },
    { "rgba8-1x1", CUBE_RGBA8, 1, false, false, 1.0f, 0.0f },
    { "rgba8-256-short", CUBE_RGBA8, 256, false, false, 0.005f, 0.0f },
    { "rgba8-256", CUBE_RGBA8, 256, false, false, 1.0f, 0.0f },
    { "rgba8-256-mips", CUBE_RGBA8, 256, true, false, 1.0f, 0.0f },
    { "rgba8-256-storage", CUBE_RGBA8, 256, false, true, 1.0f, 0.0f },
    { "bc1-256", CUBE_BC1, 256, false, false, 1.0f, 0.0f },
    { "bc1-256-storage", CUBE_BC1, 256, false, true, 1.0f, 0.0f },
    { "etc2-lossy-256-storage", CUBE_ETC2_LOSSY, 256, false, true, 1.0f, 0.0f },
    { "etc2-256-storage", CUBE_ETC2, 256, false, true, 1.0f, 0.0f },
    { "game", CUBE_ETC2_LOSSY, 256, false, true, 1.0f, -0.002f },
};

/* A cube of `size` in the check's format bound to unit 1, a face a colour of its own; 0 where it could not be made. */
static u32 cube_make(const cube_gl *g, int kind, int size, bool mips, bool storage)
{
    static const u32 k_face_rgb[6] = { 0xC04040, 0x40C040, 0x4040C0, 0xC0C040, 0x40C0C0, 0xC040C0 };
    const u32 format = kind == CUBE_RGBA8 ? 0x8058 : kind == CUBE_BC1 ? 0x83F0 : kind == CUBE_ETC2_LOSSY ? 0x9695 : 0x9274;
    const int levels = mips ? (size >= 256 ? 9 : 1) : 1;
    u32 tex = 0;
    int face, level;
    g->GenTextures(1, &tex);
    g->ActiveTexture(0x84C1);
    g->BindTexture(0x8513, tex);
    if (storage) g->TexStorage2D(0x8513, levels, format, size, size);
    for (face = 0; face < 6; face++) {
        for (level = 0; level < levels; level++) {
            const int s = size >> level > 0 ? size >> level : 1, blocks = ((s + 3) / 4) * ((s + 3) / 4);
            const u32 rgb = k_face_rgb[face];
            const u32 target = 0x8515 + (u32)face;
            if (kind == CUBE_RGBA8) {
                u8 *px = (u8 *)malloc((size_t)s * (size_t)s * 4);
                int i;
                if (!px) break;
                for (i = 0; i < s * s; i++) {
                    px[i * 4] = (u8)(rgb >> 16);
                    px[i * 4 + 1] = (u8)(rgb >> 8);
                    px[i * 4 + 2] = (u8)rgb;
                    px[i * 4 + 3] = (u8)((i & 1) ? 255 : 128);
                }
                if (storage) g->TexSubImage2D(target, level, 0, 0, s, s, 0x1908, 0x1401, px);
                else g->TexImage2D(target, level, 0x8058, s, s, 0, 0x1908, 0x1401, px);
                free(px);
            } else {
                u8 *data = (u8 *)malloc((size_t)blocks * 8);
                u32 seed = 0x2545F491u * (u32)(face + 1);
                int i, k;
                if (!data) break;
                for (i = 0; i < blocks; i++) {
                    u8 *b = data + i * 8;
                    if (kind == CUBE_BC1) {
                        /* Both colours the face's in RGB565, the indices any: a solid block. */
                        const u16 c = (u16)(((rgb >> 19) & 0x1F) << 11 | ((rgb >> 10) & 0x3F) << 5 | ((rgb >> 3) & 0x1F));
                        b[0] = b[2] = (u8)c;
                        b[1] = b[3] = (u8)(c >> 8);
                        for (k = 4; k < 8; k++) b[k] = 0;
                    } else {
                        /* Any eight bytes are a block of ETC2 RGB8: a varied one, as a picture's. */
                        for (k = 0; k < 8; k++) {
                            seed = seed * 1103515245u + 12345u;
                            b[k] = (u8)(seed >> 16);
                        }
                    }
                }
                if (storage) g->CompressedTexSubImage2D(target, level, 0, 0, s, s, format, blocks * 8, data);
                else g->CompressedTexImage2D(target, level, format, s, s, 0, blocks * 8, data);
                free(data);
            }
        }
    }
    g->TexParameteri(0x8513, 0x2801, mips ? 0x2703 : 0x2601);
    g->TexParameteri(0x8513, 0x2800, 0x2601);
    g->TexParameteri(0x8513, 0x2802, 0x812F);
    g->TexParameteri(0x8513, 0x2803, 0x812F);
    g->ActiveTexture(0x84C0);
    return tex;
}

/* Whether the device is gone: removed (its reason) or the context lost (GL_CONTEXT_LOST from glGetError). */
static u32 cube_device_gone(const cube_gl *g)
{
    u32 removed = mg_host_d3d11_removed_reason(g_d3d_device), e;
    if (removed) return removed;
    while ((e = g->GetError()) != 0)
        if (e == 0x0507) return 0x0507;
    return 0;
}

/*
 * The cube checks with the game's own program (the flag probe-cube, after those above). The checks above draw shaders of the
 * same arithmetic as Subway Surfers' reflective one, written here, and none hung the HP Elite x3 (0.1.0.899: all twelve drawn,
 * "game" too), while the game's own still did. Where the data folder's probe-cube\vs.glsl and fs.glsl (or its root's
 * probe-cube-vs.glsl and probe-cube-fs.glsl) hold the game's shaders as it gives them -- dump-shaders writes them, with
 * no-program-binary (Unity gives binaries otherwise), or they are taken from the game's shader bundle -- they are drawn as
 * trace-draws logged the game's first draw with them: the uniforms' values; in_POSITION0 and in_TEXCOORD0 of 3 and 2 floats
 * interleaved, 20 bytes a vertex, under 1986 indices of GL_UNSIGNED_SHORT (here a grid of ground before the logged camera);
 * a _MainTex of 512x512 and a _RefCube of 256x256, one level each (base and max level 0), ETC2 given as ANGLE's lossy decode
 * (BC1) by glTexStorage2D, linear, repeated and clamped; into 720x1280 with a depth buffer, depth test GL_LESS and its writes,
 * back faces culled, clockwise in front. In four ways, the least likely to hang first: the cube's read taken out
 * (given-nocube), read at level 0 (textureLod, given-lod0), as given (given), and the same program again loaded from its
 * binary, as Unity draws it from its shader cache (given-binary). Each as the checks above: a line before the draw, then
 * what it drew at (360,300) or that the device is gone. probe-cube-skip-given-<way> leaves one out.
 */
typedef struct cube_gl2 {
    void (*DrawElements)(u32, i32, u32, const void *);
    void (*GenRenderbuffers)(i32, u32 *);
    void (*DeleteRenderbuffers)(i32, const u32 *);
    void (*BindRenderbuffer)(u32, u32);
    void (*RenderbufferStorage)(u32, u32, i32, i32);
    void (*FramebufferRenderbuffer)(u32, u32, u32, u32);
    void (*Enable)(u32);
    void (*Disable)(u32);
    void (*DepthFunc)(u32);
    void (*DepthMask)(u8);
    void (*CullFace)(u32);
    void (*FrontFace)(u32);
    void (*GetShaderiv)(u32, u32, i32 *);
    void (*GetShaderInfoLog)(u32, i32, i32 *, char *);
    void (*GetProgramInfoLog)(u32, i32, i32 *, char *);
    void (*GetProgramBinary)(u32, i32, i32 *, u32 *, void *);
    void (*ProgramBinary)(u32, u32, const void *, i32);
} cube_gl2;

static const char *const k_cube_names2[] = {
    "glDrawElements", "glGenRenderbuffers", "glDeleteRenderbuffers", "glBindRenderbuffer", "glRenderbufferStorage", "glFramebufferRenderbuffer",
    "glEnable", "glDisable", "glDepthFunc", "glDepthMask", "glCullFace", "glFrontFace", "glGetShaderiv", "glGetShaderInfoLog", "glGetProgramInfoLog",
    "glGetProgramBinary", "glProgramBinary",
};

/* The uniforms of the game's first draw, as trace-draws logged them (count: 1 a float, 3 a vec3, 4 a vec4, 16 four vec4s). */
static const struct {
    const char *name;
    int count;
    float v[16];
} k_given_uniforms[] = {
    { "_Displacement", 1, { 0 } },
    { "_WorldSpaceCameraPos", 3, { 0.0f, 33.8f, 147.0f } },
    { "_ProjectionParams", 4, { 1.0f, 0.5f, 2000.0f, 0.0005f } },
    { "hlslcc_mtx4x4unity_ObjectToWorld", 16, { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 } },
    { "hlslcc_mtx4x4unity_MatrixVP", 16, { 2.63566f, 0, 0, 0, 0, 1.3794f, -0.366685f, -0.366501f, 0, 0.54336f, 0.930883f, 0.930418f, 0, -126.498f, -125.446f, -124.384f } },
    { "unity_FogParams", 4, { 0.0120112f, 0.0144269f, -0.00142857f, 1.42857f } },
    { "_BendY", 1, { 0 } },
    { "_BendX", 1, { 0 } },
    { "_RefDir", 3, { 1.0f, 0.0f, 0.0f } },
    { "unity_FogColor", 4, { 0.541176f, 0.129412f, 0.258824f, 1.0f } },
    { "_RefColor", 4, { 0.622642f, 0.622642f, 0.622642f, 1.0f } },
};

/* Whether `c` may be in a GLSL name. */
static bool cube_word_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

/*
 * The fragment shader with each read of its samplerCube changed: `how` 0 the read taken out (vec4(0.5)), 1 read at level 0
 * (textureLod(cube, direction, 0.0)). NULL where it has no samplerCube or no read of it.
 */
static char *cube_fs_variant(const char *fs, int how)
{
    const char *at = strstr(fs, "samplerCube"), *s;
    char name[64], *out;
    size_t n = 0, cap = strlen(fs) * 2 + 64, len = 0;
    int reads = 0;
    if (!at) return NULL;
    at += 11;
    while (*at == ' ' || *at == '\t') at++;
    while ((cube_word_char(at[n])) && n + 1 < sizeof(name)) n++;
    if (!n) return NULL;
    memcpy(name, at, n);
    name[n] = 0;
    out = (char *)malloc(cap);
    if (!out) return NULL;
    for (s = fs; *s;) {
        const char *open = NULL, *arg, *close;
        int depth = 0;
        if (s == fs || !(cube_word_char(s[-1]))) {
            if (!strncmp(s, "textureCube(", 12)) open = s + 11;
            else if (!strncmp(s, "texture(", 8)) open = s + 7;
        }
        if (open) {
            arg = open + 1;
            while (*arg == ' ' || *arg == '\t') arg++;
            if (strncmp(arg, name, n) || (cube_word_char(arg[n]))) open = NULL;
        }
        if (!open) {
            out[len++] = *s++;
            continue;
        }
        for (close = open; *close; close++) {
            if (*close == '(') depth++;
            else if (*close == ')' && --depth == 0) break;
        }
        if (!*close || len + (size_t)(close - open) + 32 >= cap) {
            free(out);
            return NULL;
        }
        if (how == 0) {
            memcpy(out + len, "vec4(0.5)", 9);
            len += 9;
        } else {
            memcpy(out + len, "textureLod", 10);
            len += 10;
            memcpy(out + len, open, (size_t)(close - open));
            len += (size_t)(close - open);
            memcpy(out + len, ", 0.0)", 6);
            len += 6;
        }
        reads++;
        s = close + 1;
    }
    out[len] = 0;
    if (!reads) {
        free(out);
        return NULL;
    }
    return out;
}

/* The game's program from its two shaders, its attributes at 0 and 1 as the game's draw had them; 0 where it did not link (said). */
static u32 cube_given_program(const cube_gl *g, const cube_gl2 *h, const char *vs, const char *fs, const char *check, void (*say)(void *user, const char *line),
                              void *user)
{
    u32 v = g->CreateShader(0x8B31), f = g->CreateShader(0x8B30), p;
    i32 ok = 0, n = 0;
    char log[300], text[500];
    g->ShaderSource(v, 1, &vs, NULL);
    g->ShaderSource(f, 1, &fs, NULL);
    g->CompileShader(v);
    g->CompileShader(f);
    p = g->CreateProgram();
    g->AttachShader(p, v);
    g->AttachShader(p, f);
    g->BindAttribLocation(p, 0, "in_POSITION0");
    g->BindAttribLocation(p, 1, "in_TEXCOORD0");
    g->LinkProgram(p);
    g->GetProgramiv(p, 0x8B82, &ok);
    if (!ok) {
        log[0] = 0;
        h->GetShaderiv(v, 0x8B81, &ok);
        if (!ok) h->GetShaderInfoLog(v, (i32)sizeof(log) - 1, &n, log);
        else {
            h->GetShaderiv(f, 0x8B81, &ok);
            if (!ok) h->GetShaderInfoLog(f, (i32)sizeof(log) - 1, &n, log);
            else h->GetProgramInfoLog(p, (i32)sizeof(log) - 1, &n, log);
        }
        log[n > 0 && n < (i32)sizeof(log) ? n : 0] = 0;
        snprintf(text, sizeof(text), "gles-cube-%s: not drawn, its program did not link: %s", check, log[0] ? log : "(no log)");
        say(user, text);
        g->DeleteProgram(p);
        p = 0;
    }
    g->DeleteShader(v);
    g->DeleteShader(f);
    return p;
}

/* The checks with the game's own program: how many were drawn, -1 where one hung the device (and the rest were not drawn). */
static int cube_given_checks(const cube_gl *g, void (*say)(void *user, const char *line), void *user)
{
    enum { W = 720, H = 1280, NX = 13, NZ = 27, INDICES = 1986 };
    static const char *const k_ways[] = { "given-nocube", "given-lod0", "given", "given-binary" };
    const char *data = megler_data_dir();
    char *dir = data ? mg_sprintf("%s/probe-cube", data) : NULL, *vs = NULL, *fs = NULL, text[400], skip[64];
    cube_gl2 h;
    void **slots = (void **)&h;
    mg_stat st;
    size_t size = 0, i;
    u32 main_tex = 0, cube = 0, target = 0, depth = 0, fbo = 0, buffers[2] = { 0, 0 }, linked = 0;
    float *verts = NULL;
    u16 *indices = NULL;
    u8 *blocks = NULL;
    int drawn = 0, way;
    for (i = 0; i < MG_COUNT(k_cube_names2); i++)
        if (!(slots[i] = angle(k_cube_names2[i]))) {
            snprintf(text, sizeof(text), "gles-cube-given: not run (no %s)", k_cube_names2[i]);
            say(user, text);
            free(dir);
            return 0;
        }
    if (dir && !mg_path_stat(dir, &st, NULL)) mg_path_mkdirs(dir);
    if (data) {
        const char *folder = dir && mg_path_stat(dir, &st, NULL) ? dir : NULL;
        vs = probe_file_read(folder, data, "probe-cube", "gles-cube-given", "vs.glsl", &size, say, user);
        fs = probe_file_read(folder, data, "probe-cube", "gles-cube-given", "fs.glsl", &size, say, user);
    }
    free(dir);
    if (!vs || !fs) {
        say(user, "gles-cube-given: not drawn (the game's shaders were not given: probe-cube\\vs.glsl and fs.glsl in the data folder, or probe-cube-vs.glsl "
                  "and probe-cube-fs.glsl in its root)");
        free(vs);
        free(fs);
        return 0;
    }
    verts = (float *)malloc(sizeof(float) * 5 * (NX + 1) * (NZ + 1));
    indices = (u16 *)malloc(sizeof(u16) * 6 * NX * NZ);
    blocks = (u8 *)malloc(128 * 128 * 8);
    if (!verts || !indices || !blocks) {
        say(user, "gles-cube-given: not run (no memory)");
        drawn = 0;
        goto done;
    }
    /* Ground before the logged camera (at 0, 33.8, 147, looking down +z): x from -20 to 20, z from 160 to 300, y 0. */
    {
        int x, z, k = 0;
        for (z = 0; z <= NZ; z++)
            for (x = 0; x <= NX; x++) {
                float *v = verts + 5 * (z * (NX + 1) + x);
                v[0] = -20.0f + 40.0f * (float)x / NX;
                v[1] = 0.0f;
                v[2] = 160.0f + 140.0f * (float)z / NZ;
                v[3] = (float)x / NX;
                v[4] = (float)z / NZ;
            }
        for (z = 0; z < NZ; z++)
            for (x = 0; x < NX; x++) {
                const u16 a = (u16)(z * (NX + 1) + x), b = (u16)(a + 1), c = (u16)(a + NX + 1), d = (u16)(c + 1);
                indices[k++] = a, indices[k++] = c, indices[k++] = b, indices[k++] = b, indices[k++] = c, indices[k++] = d;
            }
    }
    /* The textures: the cube on unit 1 (cube_make, as the checks above), _MainTex on unit 0. */
    cube = cube_make(g, CUBE_ETC2_LOSSY, 256, false, true);
    g->ActiveTexture(0x84C1);
    g->TexParameteri(0x8513, 0x813C, 0);
    g->TexParameteri(0x8513, 0x813D, 0);
    g->ActiveTexture(0x84C0);
    {
        u32 seed = 0x9E3779B9u;
        for (i = 0; i < 128 * 128 * 8; i++) {
            seed = seed * 1103515245u + 12345u;
            blocks[i] = (u8)(seed >> 16);
        }
    }
    g->GenTextures(1, &main_tex);
    g->BindTexture(0x0DE1, main_tex);
    g->TexStorage2D(0x0DE1, 1, 0x9695, 512, 512);
    g->CompressedTexSubImage2D(0x0DE1, 0, 0, 0, 512, 512, 0x9695, 128 * 128 * 8, blocks);
    g->TexParameteri(0x0DE1, 0x2801, 0x2601);
    g->TexParameteri(0x0DE1, 0x2800, 0x2601);
    g->TexParameteri(0x0DE1, 0x2802, 0x2901);
    g->TexParameteri(0x0DE1, 0x2803, 0x2901);
    g->TexParameteri(0x0DE1, 0x813C, 0);
    g->TexParameteri(0x0DE1, 0x813D, 0);
    /* The target, 720x1280 with a depth buffer. */
    g->GenTextures(1, &target);
    g->BindTexture(0x0DE1, target);
    g->TexImage2D(0x0DE1, 0, 0x8058, W, H, 0, 0x1908, 0x1401, NULL);
    h.GenRenderbuffers(1, &depth);
    h.BindRenderbuffer(0x8D41, depth);
    h.RenderbufferStorage(0x8D41, 0x81A5, W, H);
    g->GenFramebuffers(1, &fbo);
    g->BindFramebuffer(0x8D40, fbo);
    g->FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
    h.FramebufferRenderbuffer(0x8D40, 0x8D00, 0x8D41, depth);
    g->BindTexture(0x0DE1, main_tex);
    g->GenBuffers(2, buffers);
    g->BindBuffer(0x8892, buffers[0]);
    g->BufferData(0x8892, (intptr_t)(sizeof(float) * 5 * (NX + 1) * (NZ + 1)), verts, 0x88E4);
    g->BindBuffer(0x8893, buffers[1]);
    g->BufferData(0x8893, (intptr_t)(sizeof(u16) * INDICES), indices, 0x88E4);
    g->VertexAttribPointer(0, 3, 0x1406, 0, 20, NULL);
    g->VertexAttribPointer(1, 2, 0x1406, 0, 20, (const void *)(uintptr_t)12);
    g->EnableVertexAttribArray(0);
    g->EnableVertexAttribArray(1);
    for (way = 0; way < (int)MG_COUNT(k_ways); way++) {
        const char *check = k_ways[way];
        char *variant = way < 2 ? cube_fs_variant(fs, way) : NULL;
        u32 p = 0, gone;
        u8 px[4] = { 0, 0, 0, 0 };
        snprintf(skip, sizeof(skip), "probe-cube-skip-%s", check);
        if (mg_flag(skip)) {
            snprintf(text, sizeof(text), "gles-cube-%s: left out (the flag %s)", check, skip);
            say(user, text);
            free(variant);
            continue;
        }
        if (way < 2 && !variant) {
            snprintf(text, sizeof(text), "gles-cube-%s: not drawn (the fragment shader given reads no samplerCube by texture())", check);
            say(user, text);
            continue;
        }
        if (way == 3) {
            /* The program of "given" again, from its binary: as Unity loads it from its shader cache. */
            i32 length = 0, got = 0, ok = 0;
            u32 format = 0;
            u8 *bytes;
            if (!linked) linked = cube_given_program(g, &h, vs, fs, check, say, user);
            if (!linked) continue;
            g->GetProgramiv(linked, 0x8741, &length);
            bytes = length > 0 ? (u8 *)malloc((size_t)length) : NULL;
            if (bytes) h.GetProgramBinary(linked, length, &got, &format, bytes);
            p = g->CreateProgram();
            if (bytes && got > 0) h.ProgramBinary(p, format, bytes, got);
            free(bytes);
            g->GetProgramiv(p, 0x8B82, &ok);
            if (!ok) {
                snprintf(text, sizeof(text), "gles-cube-%s: not drawn, the program's binary (%d bytes, format 0x%x) did not load", check, (int)got, (unsigned)format);
                say(user, text);
                g->DeleteProgram(p);
                continue;
            }
        } else {
            p = cube_given_program(g, &h, vs, variant ? variant : fs, check, say, user);
            free(variant);
            if (!p) continue;
            if (way == 2 && !linked) linked = p;
        }
        g->BindFramebuffer(0x8D40, fbo);
        g->Viewport(0, 0, W, H);
        g->ClearColor(0, 0, 0, 1);
        g->Clear(0x4000 | 0x100);
        h.Enable(0x0B71);
        h.DepthFunc(0x0201);
        h.DepthMask(1);
        h.Enable(0x0B44);
        h.CullFace(0x0405);
        h.FrontFace(0x0900);
        g->UseProgram(p);
        for (i = 0; i < MG_COUNT(k_given_uniforms); i++) {
            const i32 at = g->GetUniformLocation(p, k_given_uniforms[i].name);
            const float *v = k_given_uniforms[i].v;
            if (at < 0) continue;
            if (k_given_uniforms[i].count == 1) g->Uniform1f(at, v[0]);
            else if (k_given_uniforms[i].count == 3) g->Uniform3f(at, v[0], v[1], v[2]);
            else g->Uniform4fv(at, k_given_uniforms[i].count / 4, v);
        }
        g->Uniform1i(g->GetUniformLocation(p, "_MainTex"), 0);
        g->Uniform1i(g->GetUniformLocation(p, "_RefCube"), 1);
        snprintf(text, sizeof(text), "gles-cube-%s: drawing (if this is the last line, the draw hung the device)", check);
        say(user, text);
        h.DrawElements(0x0004, INDICES, 0x1403, NULL);
        g->PixelStorei(0x0D05, 1);
        g->ReadPixels(360, 300, 1, 1, 0x1908, 0x1401, px);
        h.Disable(0x0B71);
        h.Disable(0x0B44);
        if (p != linked) g->DeleteProgram(p);
        gone = cube_device_gone(g);
        if (gone) {
            snprintf(text, sizeof(text), "gles-cube-%s: HUNG the device (%s 0x%x); the checks after it are not drawn", check, gone == 0x0507 ? "GL_CONTEXT_LOST" : "removed",
                     (unsigned)gone);
            say(user, text);
            drawn = -1;
            goto done;
        }
        snprintf(text, sizeof(text), "gles-cube-%s: drawn, at (360,300) %02x%02x%02x%02x", check, px[0], px[1], px[2], px[3]);
        say(user, text);
        drawn++;
    }
done:
    if (linked) g->DeleteProgram(linked);
    g->DisableVertexAttribArray(0);
    g->DisableVertexAttribArray(1);
    g->BindBuffer(0x8892, 0);
    g->BindBuffer(0x8893, 0);
    if (buffers[0]) g->DeleteBuffers(2, buffers);
    g->BindFramebuffer(0x8D40, 0);
    if (fbo) g->DeleteFramebuffers(1, &fbo);
    if (depth) h.DeleteRenderbuffers(1, &depth);
    if (target) g->DeleteTextures(1, &target);
    if (main_tex) g->DeleteTextures(1, &main_tex);
    if (cube) g->DeleteTextures(1, &cube);
    free(verts);
    free(indices);
    free(blocks);
    free(vs);
    free(fs);
    return drawn;
}

int mg_egl_cube_checks(void (*say)(void *user, const char *line), void *user)
{
    cube_gl g;
    void **slots = (void **)&g;
    char text[400], skip[64];
    u32 target = 0, fbo = 0, main_tex = 0, programs[2] = { 0, 0 }, buffers[2] = { 0, 0 };
    size_t i;
    int drawn = 0;
    for (i = 0; i < MG_COUNT(k_cube_names); i++)
        if (!(slots[i] = angle(k_cube_names[i]))) {
            snprintf(text, sizeof(text), "gles-cube: not run (no %s)", k_cube_names[i]);
            say(user, text);
            return -1;
        }
    /* The framebuffer, 64x64 RGBA8, and the game's 2D texture: 64x64, a grey ramp. */
    g.GenTextures(1, &target);
    g.BindTexture(0x0DE1, target);
    g.TexImage2D(0x0DE1, 0, 0x8058, 64, 64, 0, 0x1908, 0x1401, NULL);
    g.GenFramebuffers(1, &fbo);
    g.BindFramebuffer(0x8D40, fbo);
    g.FramebufferTexture2D(0x8D40, 0x8CE0, 0x0DE1, target, 0);
    {
        u8 *px = (u8 *)malloc(64 * 64 * 4);
        int k;
        if (px) {
            for (k = 0; k < 64 * 64; k++) px[k * 4] = px[k * 4 + 1] = px[k * 4 + 2] = (u8)(64 + (k & 127)), px[k * 4 + 3] = 255;
            g.GenTextures(1, &main_tex);
            g.BindTexture(0x0DE1, main_tex);
            g.TexImage2D(0x0DE1, 0, 0x8058, 64, 64, 0, 0x1908, 0x1401, px);
            g.TexParameteri(0x0DE1, 0x2801, 0x2601);
            g.TexParameteri(0x0DE1, 0x2800, 0x2601);
            free(px);
        }
    }
    for (i = 0; i < 2; i++) {
        const char *vs = k_cube_bend_vs, *fs = i ? k_cube_fs : k_cube_fs_2d;
        u32 v = g.CreateShader(0x8B31), f = g.CreateShader(0x8B30), p;
        i32 linked = 0;
        g.ShaderSource(v, 1, &vs, NULL);
        g.ShaderSource(f, 1, &fs, NULL);
        g.CompileShader(v);
        g.CompileShader(f);
        p = g.CreateProgram();
        g.AttachShader(p, v);
        g.AttachShader(p, f);
        g.BindAttribLocation(p, 0, "p");
        g.BindAttribLocation(p, 1, "uv0");
        g.LinkProgram(p);
        g.GetProgramiv(p, 0x8B82, &linked);
        g.DeleteShader(v);
        g.DeleteShader(f);
        if (linked) programs[i] = p;
        else g.DeleteProgram(p);
    }
    if (!programs[0] || !programs[1] || !main_tex) {
        say(user, "gles-cube: not run (its programs did not link)");
        drawn = -1;
    }
    for (i = 0; drawn >= 0 && i < MG_COUNT(k_cube_checks); i++) {
        /* A strip over the whole picture, w from 1 to 3 down it, as far ground is; the texture coordinates over it. */
        static const float k_verts[4 * 4] = { -1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 3, 1, 1, 0, 3 };
        static const float k_uvs[4 * 4] = { 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 1, 1, 0, 0 };
        static const float k_fog[4] = { 0.54f, 0.13f, 0.26f, 1.0f }, k_ref[4] = { 0.62f, 0.62f, 0.62f, 1.0f };
        const bool cube = k_cube_checks[i].cube != CUBE_NONE;
        const u32 p = programs[cube ? 1 : 0];
        u32 tex = 0, gone;
        u8 px[4] = { 0, 0, 0, 0 };
        snprintf(skip, sizeof(skip), "probe-cube-skip-%s", k_cube_checks[i].name);
        if (mg_flag(skip)) {
            snprintf(text, sizeof(text), "gles-cube-%s: left out (the flag %s)", k_cube_checks[i].name, skip);
            say(user, text);
            continue;
        }
        if (cube) tex = cube_make(&g, k_cube_checks[i].cube, k_cube_checks[i].size, k_cube_checks[i].mips, k_cube_checks[i].storage);
        g.BindFramebuffer(0x8D40, fbo);
        g.Viewport(0, 0, 64, 64);
        g.ClearColor(0, 0, 0, 1);
        g.Clear(0x4000);
        g.UseProgram(p);
        g.Uniform3f(g.GetUniformLocation(p, "camera"), 0.0f, 33.8f, 147.0f);
        g.Uniform3f(g.GetUniformLocation(p, "refDir"), 1.0f, 0.0f, 0.0f);
        g.Uniform1f(g.GetUniformLocation(p, "bendX"), k_cube_checks[i].bend);
        g.Uniform1f(g.GetUniformLocation(p, "bendY"), k_cube_checks[i].bend);
        g.Uniform1f(g.GetUniformLocation(p, "lengthScale"), k_cube_checks[i].length);
        g.Uniform4fv(g.GetUniformLocation(p, "fogColor"), 1, k_fog);
        g.Uniform4fv(g.GetUniformLocation(p, "refColor"), 1, k_ref);
        g.Uniform1i(g.GetUniformLocation(p, "mainTex"), 0);
        g.Uniform1i(g.GetUniformLocation(p, "refCube"), 1);
        g.ActiveTexture(0x84C0);
        g.BindTexture(0x0DE1, main_tex);
        if (!buffers[0]) {
            g.GenBuffers(2, buffers);
            g.BindBuffer(0x8892, buffers[0]);
            g.BufferData(0x8892, (intptr_t)sizeof(k_verts), k_verts, 0x88E4);
            g.BindBuffer(0x8892, buffers[1]);
            g.BufferData(0x8892, (intptr_t)sizeof(k_uvs), k_uvs, 0x88E4);
        }
        g.BindBuffer(0x8892, buffers[0]);
        g.VertexAttribPointer(0, 4, 0x1406, 0, 0, NULL);
        g.BindBuffer(0x8892, buffers[1]);
        g.VertexAttribPointer(1, 4, 0x1406, 0, 0, NULL);
        g.BindBuffer(0x8892, 0);
        g.EnableVertexAttribArray(0);
        g.EnableVertexAttribArray(1);
        /* (Written out before the draw: where the device hangs, the probe's step file ends here.) */
        snprintf(text, sizeof(text), "gles-cube-%s: drawing (if this is the last line, the draw hung the device)", k_cube_checks[i].name);
        say(user, text);
        g.DrawArrays(0x0005, 0, 4);
        g.PixelStorei(0x0D05, 1);
        g.ReadPixels(32, 32, 1, 1, 0x1908, 0x1401, px);
        g.DisableVertexAttribArray(0);
        g.DisableVertexAttribArray(1);
        if (tex) g.DeleteTextures(1, &tex);
        gone = cube_device_gone(&g);
        if (gone) {
            snprintf(text, sizeof(text), "gles-cube-%s: HUNG the device (%s 0x%x); the checks after it are not drawn", k_cube_checks[i].name,
                     gone == 0x0507 ? "GL_CONTEXT_LOST" : "removed", (unsigned)gone);
            say(user, text);
            return -1;
        }
        snprintf(text, sizeof(text), "gles-cube-%s: drawn, the middle %02x%02x%02x%02x", k_cube_checks[i].name, px[0], px[1], px[2], px[3]);
        say(user, text);
        drawn++;
    }
    for (i = 0; i < 2; i++)
        if (programs[i]) g.DeleteProgram(programs[i]);
    if (buffers[0]) g.DeleteBuffers(2, buffers);
    g.BindFramebuffer(0x8D40, 0);
    g.DeleteFramebuffers(1, &fbo);
    g.DeleteTextures(1, &target);
    if (main_tex) g.DeleteTextures(1, &main_tex);
    g.UseProgram(0);
    /* (Then the game's own program, where it is given.) */
    if (drawn >= 0) {
        const int given = cube_given_checks(&g, say, user);
        drawn = given < 0 ? -1 : drawn + given;
    }
    g.UseProgram(0);
    while (g.GetError()) {}
    return drawn;
}

static void (*g_probe_line)(const char *fmt, ...);
static void probe_said(void *user, const char *text)
{
    (void)user;
    g_probe_line("%s", text);
}

/* ------------------------------------------------------------------ probe */

void mg_egl_probe(void (*line)(const char *fmt, ...))
{
    EGLDisplay d = (line("angle: trying (if this is the last line, ANGLE ended the process while making its display)"), display());
    fn_query_string qs = A(fn_query_string, "eglQueryString");
    fn_choose_config choose = A(fn_choose_config, "eglChooseConfig");
    fn_create_context create = A(fn_create_context, "eglCreateContext");
    fn_destroy_context destroy = A(fn_destroy_context, "eglDestroyContext");
    fn_pbuffer pbuffer = A(fn_pbuffer, "eglCreatePbufferSurface");
    fn_destroy_surface destroy_surface = A(fn_destroy_surface, "eglDestroySurface");
    fn_make_current current = A(fn_make_current, "eglMakeCurrent");
    fn_gl_get_string gs = A(fn_gl_get_string, "glGetString");
    fn_gl_get_integerv gi = A(fn_gl_get_integerv, "glGetIntegerv");
    int version;
    if (!d || !qs || !choose || !create || !pbuffer || !current || !gs) {
        line("angle: NOT AVAILABLE (%s)", g_lib_egl || g_provider ? "no display could be made" : "its DLLs did not load");
        return;
    }
    line("angle: %s, EGL %d.%d, vendor %s", g_how, g_major, g_minor, qs(d, EGL_VENDOR));
    if (g_d3d_level) line("d3d-feature-level: %d_%d", g_d3d_level >> 12, (g_d3d_level >> 8) & 15);
    else line("d3d-feature-level: unknown");
    {
        /* What the window surface rests on: a surface over a texture of the shell's, and a context that goes with any configuration. */
        const char *egl_ext = qs(d, EGL_EXTENSIONS);
        line("egl-texture-surface: %s", egl_ext && strstr(egl_ext, "EGL_ANGLE_d3d_texture_client_buffer") ? "yes" : "NO (EGL_ANGLE_d3d_texture_client_buffer is missing)");
        line("egl-no-config-context: %s", egl_ext && strstr(egl_ext, "EGL_KHR_no_config_context") ? "yes" : "no");
    }
    /* The newest OpenGL ES the device gives a context for. */
    for (version = 3; version >= 2; version--) {
        EGLint cfg_attribs[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, 0, EGL_RED_SIZE, 8, EGL_NONE };
        EGLint ctx_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 0, EGL_NONE };
        EGLint size[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
        EGLConfig config = NULL;
        EGLint n = 0;
        EGLContext ctx;
        EGLSurface surf;
        cfg_attribs[3] = version == 3 ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_ES2_BIT;
        ctx_attribs[1] = version;
        if (!choose(d, cfg_attribs, &config, 1, &n) || n < 1) continue;
        line("gles: trying an OpenGL ES %d context", version);
        ctx = create(d, config, NULL, ctx_attribs);
        if (!ctx) continue;
        surf = pbuffer(d, config, size);
        if (surf && current(d, surf, surf, ctx)) {
            const char *ext = (const char *)gs(GL_EXTENSIONS);
            int max_texture = 0;
            if (gi) gi(GL_MAX_TEXTURE_SIZE, &max_texture);
            line("gles: %s", (const char *)gs(GL_VERSION));
            line("gles-renderer: %s", (const char *)gs(GL_RENDERER));
            line("gles-max-texture: %d", max_texture);
            if (ext) {
                line("gles-etc1: %s", strstr(ext, "GL_OES_compressed_ETC1_RGB8_texture") ? "yes" : "no");
                line("gles-dxt: %s", strstr(ext, "GL_EXT_texture_compression_dxt1") ? "yes" : "no");
                line("gles-astc: %s", strstr(ext, "GL_KHR_texture_compression_astc_ldr") ? "yes" : "no");
                line("gles-depth-texture: %s", strstr(ext, "GL_OES_depth_texture") || version >= 3 ? "yes" : "no");
                line("gles-npot: %s", strstr(ext, "GL_OES_texture_npot") || version >= 3 ? "yes" : "no");
            }
            /* What it draws from 16-bit textures and a shadow map's depth array (mg_egl_draw_checks): not on the tests' stand-in, which draws no shaders. */
            if (version >= 3 && gs(GL_RENDERER) && !strstr((const char *)gs(GL_RENDERER), "stand-in")) {
                g_probe_line = line;
                line("gles-draw-checks: %d wrong", mg_egl_draw_checks(probe_said, NULL));
                /* (And the cube checks, which may hang the device: only under the flag probe-cube.) */
                if (mg_flag("probe-cube")) line("gles-cube: %d drawn", mg_egl_cube_checks(probe_said, NULL));
            }
            current(d, NULL, NULL, NULL);
            if (destroy_surface) destroy_surface(d, surf);
            if (destroy) destroy(d, ctx);
            return;
        }
        if (surf && destroy_surface) destroy_surface(d, surf);
        if (destroy) destroy(d, ctx);
    }
    line("gles: no OpenGL ES context could be made");
}
