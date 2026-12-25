/*
 * Running one app.
 *
 * Starting an app is: open its APKs, read what its manifest says it is, pick
 * the driver that plays the part of its Java side (drivers/), and let that
 * load the native libraries and run them on threads of their own. From then
 * on this file only passes things along: input in, the end of the app out.
 */
#include "mg_run.h"

#include <stdio.h>

#include "../adb/mg_adbd.h"
#include "../apk/mg_apk.h"
#include "../bionic/mg_bionic.h"
#include "../bionic/mg_fd.h"
#include "../drivers/mg_driver.h"
#include "../mg_core.h"
#include "../host/mg_host.h"
#include "../ld/mg_ld.h"
#include "../ndk/mg_audio.h"
#include "../ndk/mg_egl.h"
#include "../ndk/mg_sensors.h"
#include "mg_bluetooth.h"
#include "mg_cpu.h"
#include "mg_nfc.h"

static megler_run_config g_config;
static char *g_apk_path;
/* The app's splits as one list, what megler_run_config gave in a folder and as paths (g_config.split_apks points here). */
static char **g_splits;
static int g_nsplits;
static char g_error[400];
static volatile i32 g_active, g_ended, g_frames;
/* What mg_run_set_paused was last told (mg_run_paused). */
static volatile i32 g_paused;
static const mg_driver *g_driver;
static unsigned g_gamepad_buttons;
static volatile i32 g_gamepad_connected;
static volatile i32 g_gamepad_requested;
static megler_gamepad_request_fn g_gamepad_request_host;
static float g_gamepad_axes[8];
const int mg_gamepad_axis_ids[8] = { 0, 1, 11, 14, 17, 18, 15, 16 }; /* X/Y, Z/RZ, triggers, hat */
static bool g_started_once;

void mg_run_set_error(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_error, sizeof(g_error), fmt, ap);
    va_end(ap);
    mg_err("run: %s", g_error);
}

const char *mg_run_last_error(void) { return g_error; }
const megler_run_config *mg_run_config(void) { return &g_config; }

/* ------------------------------------------------------ the surface (mg_run.h) */

static mg_lock g_surface_lock = MG_LOCK_NAMED("the surface's lock");
static mg_surface g_surface;
/* The last orientation a game asked for (megler_display_host.orientation), said once for each change; -2: none said yet. */
static volatile i32 g_requested = -2;

void mg_run_surface(mg_surface *out)
{
    mg_lock_acquire(&g_surface_lock);
    *out = g_surface;
    mg_lock_release(&g_surface_lock);
}

void mg_run_surface_start(int width, int height, int density_dpi, int rotation)
{
    mg_lock_acquire(&g_surface_lock);
    g_surface.width = width;
    g_surface.height = height;
    g_surface.density_dpi = density_dpi;
    g_surface.rotation = rotation & 3;
    mg_lock_release(&g_surface_lock);
}

void mg_run_set_surface(int width, int height, int density_dpi, int rotation)
{
    mg_surface was;
    bool changed;
    if (width <= 0 || height <= 0) return;
    rotation &= 3;
    mg_lock_acquire(&g_surface_lock);
    was = g_surface;
    if (density_dpi <= 0) density_dpi = was.density_dpi;
    changed = width != was.width || height != was.height || density_dpi != was.density_dpi || rotation != was.rotation;
    if (changed) {
        g_surface.width = width;
        g_surface.height = height;
        g_surface.density_dpi = density_dpi;
        g_surface.rotation = rotation;
        g_surface.seq++;
    }
    mg_lock_release(&g_surface_lock);
    if (!changed) return;
    mg_info("run: the surface is %dx%d at %d dpi, turned %d degrees (it was %dx%d at %d dpi, %d)", width, height, density_dpi, rotation * 90, was.width,
            was.height, was.density_dpi, was.rotation * 90);
    if (g_active && g_driver && g_driver->resize) g_driver->resize();
}

void mg_run_orientation_requested(int requested)
{
    const megler_display_host *d = &g_config.display;
    if (mg_atomic_xchg(&g_requested, requested) == requested) return;
    mg_info("run: the app asks for the screen held %d (Android's SCREEN_ORIENTATION_*)%s", requested, d->orientation ? "" : "; the shell takes no such request");
    if (d->orientation) d->orientation(d->user, requested);
}
bool mg_run_active(void) { return g_active != 0; }
bool mg_run_over(void) { return g_ended != 0; }
bool mg_run_paused(void) { return g_paused != 0; }
u32 mg_run_frames(void) { return (u32)g_frames; }
void mg_run_count_frame(void) { mg_atomic_add(&g_frames, 1); }

/*
 * "Not running" first, then the shell is told (megler.h says so of megler_running). The other order would have the shell told
 * of an end while megler_running() still answered true: the core's own app test asks exactly that after on_exit, and
 * megler_storage_check would refuse a shell that went to it on being told. Whoever polls megler_running instead has to wait
 * for on_exit before reading what on_exit stores; that is the one moment this order leaves open.
 */
/* A crash's report ends the run: nothing more of the core's is asked for then (the processor's profile's last lines). */
static volatile i32 g_crashing;

void mg_run_ended(int status, const char *reason)
{
    if (mg_atomic_xchg(&g_ended, 1)) return;
    /* The processor's profile's last window and the whole run's line (run/mg_cpu.c). */
    if (!g_crashing) mg_cpu_end();
    /* What the app wrote into shared file mappings reaches the files (bionic/mg_libc_mem.c). */
    mg_mem_write_back();
    mg_atomic_xchg(&g_active, 0);
    /* The phone's sensors no longer read for it (ndk/mg_sensors.c). */
    mg_sensors_end();
    /* Its Bluetooth scan stopped and its connections closed (run/mg_bluetooth.c). */
    mg_bluetooth_end();
    /* Its tags no longer read, its transceives failed (run/mg_nfc.c). */
    mg_nfc_end();
    mg_info("run: the app has ended (status %d%s%s)", status, reason ? ", " : "", reason ? reason : "");
    /* (A fault of a thread that runs on as the process ends after a clean exit is then no crash of the app's: mg_core.h.) */
    if (status == 0 && !reason) mg_core_app_ended_cleanly();
    if (g_config.on_exit) g_config.on_exit(g_config.user, status, reason);
}

/* ------------------------------------------------------ the battery (mg_run.h) */

/* A full, healthy lithium battery on mains power, at a full cell's voltage and at room temperature. */
static const mg_battery k_battery_default = { 100, 100, 5, 1, 2, 4200, 250, true, "Li-ion" };
static mg_battery g_battery;
static bool g_battery_set;
static volatile i32 g_battery_changes;
static mg_lock g_battery_lock = MG_LOCK_INIT;

void mg_battery_read(mg_battery *out)
{
    mg_lock_acquire(&g_battery_lock);
    *out = g_battery_set ? g_battery : k_battery_default;
    mg_lock_release(&g_battery_lock);
}

void mg_battery_set(const mg_battery *now)
{
    mg_battery was;
    const mg_battery *is;
    mg_lock_acquire(&g_battery_lock);
    was = g_battery_set ? g_battery : k_battery_default;
    g_battery_set = now != NULL;
    if (now) {
        g_battery = *now;
        /* A scale of nothing would be divided by; the text is the caller's and may not end. */
        if (g_battery.scale <= 0) g_battery.scale = 100;
        g_battery.technology[sizeof(g_battery.technology) - 1] = 0;
    }
    is = g_battery_set ? &g_battery : &k_battery_default;
    /* What an app is told of when it changes (mg_run.h). Being set to what it is already is no change, however often. */
    if (is->level != was.level || is->scale != was.scale || is->status != was.status || is->plugged != was.plugged) mg_atomic_add(&g_battery_changes, 1);
    mg_lock_release(&g_battery_lock);
}

u32 mg_battery_changes(void) { return (u32)g_battery_changes; }

/* ------------------------------------------------- the sound's output (mg_run.h) */

static mg_audio_output g_audio_output = { 2, 2, "" };
static int g_audio_output_next_id = 100;
static volatile i32 g_audio_output_changes;
static mg_lock g_audio_output_lock = MG_LOCK_INIT;

void mg_audio_output_read(mg_audio_output *out)
{
    mg_lock_acquire(&g_audio_output_lock);
    *out = g_audio_output;
    mg_lock_release(&g_audio_output_lock);
}

bool mg_audio_output_set(int type, const char *name)
{
    char text[sizeof(g_audio_output.name)];
    bool changed;
    mg_strlcpy(text, name ? name : "", sizeof(text));
    /* (The phone's own loudspeaker has no name an app is told: Android's getProductName of it is the phone's model.) */
    if (type == 2) text[0] = 0;
    mg_lock_acquire(&g_audio_output_lock);
    changed = type != g_audio_output.type || strcmp(text, g_audio_output.name) != 0;
    if (changed) {
        g_audio_output.type = type;
        g_audio_output.id = type == 2 ? 2 : g_audio_output_next_id++;
        mg_strlcpy(g_audio_output.name, text, sizeof(g_audio_output.name));
        mg_atomic_add(&g_audio_output_changes, 1);
    }
    mg_lock_release(&g_audio_output_lock);
    return changed;
}

u32 mg_audio_output_changes(void) { return (u32)g_audio_output_changes; }

/* ------------------------------------------------- Windows' volume (mg_run.h) */

static mg_media_volume g_media_volume;
static volatile i32 g_media_volume_changes;
static mg_lock g_media_volume_lock = MG_LOCK_INIT;

void mg_media_volume_read(mg_media_volume *out)
{
    mg_lock_acquire(&g_media_volume_lock);
    *out = g_media_volume;
    mg_lock_release(&g_media_volume_lock);
}

bool mg_media_volume_set(float level, bool muted, bool settable)
{
    mg_media_volume now;
    bool changed;
    memset(&now, 0, sizeof(now));
    /* (NaN is no level either: not followed.) */
    now.followed = level >= 0;
    if (now.followed) {
        now.level = level > 1 ? 1 : level;
        now.muted = muted;
        now.settable = settable;
    }
    mg_lock_acquire(&g_media_volume_lock);
    changed = now.followed != g_media_volume.followed || now.level != g_media_volume.level || now.muted != g_media_volume.muted ||
              now.settable != g_media_volume.settable;
    if (changed) {
        g_media_volume = now;
        mg_atomic_add(&g_media_volume_changes, 1);
    }
    mg_lock_release(&g_media_volume_lock);
    return changed;
}

u32 mg_media_volume_changes(void) { return (u32)g_media_volume_changes; }

/* ----------------------------------------------------- the SIM (mg_run.h) */

static mg_cellular g_cellular;
static mg_lock g_cellular_lock = MG_LOCK_INIT;

void mg_cellular_read(mg_cellular *out)
{
    mg_lock_acquire(&g_cellular_lock);
    *out = g_cellular;
    mg_lock_release(&g_cellular_lock);
}

void mg_cellular_set(const mg_cellular *now)
{
    mg_lock_acquire(&g_cellular_lock);
    if (now) g_cellular = *now;
    else memset(&g_cellular, 0, sizeof(g_cellular));
    g_cellular.operator_name[sizeof(g_cellular.operator_name) - 1] = 0;
    g_cellular.mcc_mnc[sizeof(g_cellular.mcc_mnc) - 1] = 0;
    mg_lock_release(&g_cellular_lock);
}

/* --------------------------------------------------- the network (mg_run.h) */

/* The Internet over a Wi-Fi network that is not metered, Android's first netId: what apps were told before the shell watched. */
static const mg_network k_network_default = { MEGLER_NETWORK_INTERNET, MEGLER_NETWORK_WIFI, false, false, 100 };
static mg_network g_network = { MEGLER_NETWORK_INTERNET, MEGLER_NETWORK_WIFI, false, false, 100 };
static volatile i32 g_network_changes;
static mg_lock g_network_lock = MG_LOCK_INIT;

void mg_network_read(mg_network *out)
{
    mg_lock_acquire(&g_network_lock);
    *out = g_network;
    mg_lock_release(&g_network_lock);
}

void mg_network_set(const mg_network *now)
{
    mg_network is = now ? *now : k_network_default;
    if (is.access < MEGLER_NETWORK_NONE) is.access = MEGLER_NETWORK_NONE;
    if (is.access > MEGLER_NETWORK_INTERNET) is.access = MEGLER_NETWORK_INTERNET;
    if (is.transport < MEGLER_NETWORK_WIFI || is.transport > MEGLER_NETWORK_ETHERNET) is.transport = MEGLER_NETWORK_WIFI;
    mg_lock_acquire(&g_network_lock);
    if (is.access == MEGLER_NETWORK_NONE) {
        /* No network: the one there was is what the app lost (its broadcast names it). */
        is.transport = g_network.transport;
        is.metered = g_network.metered;
        is.roaming = g_network.roaming;
        is.net_id = g_network.net_id;
    } else {
        /* One after none, or over another transport, is another network, as on Android: Wi-Fi's place taken by the cellular
           network's is no change of the Wi-Fi's capabilities. */
        is.net_id = g_network.access == MEGLER_NETWORK_NONE || is.transport != g_network.transport ? g_network.net_id + 1 : g_network.net_id;
    }
    if (is.access != g_network.access || is.transport != g_network.transport || is.metered != g_network.metered || is.roaming != g_network.roaming ||
        is.net_id != g_network.net_id)
        mg_atomic_add(&g_network_changes, 1);
    g_network = is;
    mg_lock_release(&g_network_lock);
}

u32 mg_network_changes(void) { return (u32)g_network_changes; }

/* ------------------------------------------------- started again (mg_run.h) */

static volatile i32 g_restart;
static char g_restart_for[200];

void mg_run_restart_asked(const char *activity)
{
    mg_strlcpy(g_restart_for, activity ? activity : "", sizeof(g_restart_for));
    mg_atomic_xchg(&g_restart, 1);
    /* (And the process ends at once after the shell's on_exit: the next one waits for it to be gone. mg_bionic.h.) */
    mg_atomic_xchg(&mg_guest_exit_now, 1);
    mg_info("run: the app ends to be started again, a new process, for %s (megler_restart_asked)", g_restart_for[0] ? g_restart_for : "its activities");
}

bool mg_run_restart_wanted(void) { return g_restart != 0; }

static void on_guest_exit(int status) { mg_run_ended(status, NULL); }
static void on_crash(const char *report)
{
    mg_atomic_xchg(&g_crashing, 1);
    mg_run_ended(-1, report);
}

/* ------------------------------------------------- the app's files
 *
 * The shell's storage host (megler.h) is the owner of the host layer's foreign
 * roots: link n is root n. The flags, kinds and errors of the two are the
 * same numbers, so a call passes through as it is. One thing is decided
 * here: a link the shell did not mark writable is not written to, whoever
 * asks -- the libc, or a part of the layer that goes to the host layer
 * itself.
 */
/* (Each of the two against the number itself: one enumeration compared with another draws a warning from MSVC, cast or not.) */
#define BOTH(a, b, n) ((a) == (n) && (b) == (n))
_Static_assert(BOTH(MEGLER_STORAGE_READ, MG_O_READ, 1) && BOTH(MEGLER_STORAGE_WRITE, MG_O_WRITE, 2) && BOTH(MEGLER_STORAGE_CREATE, MG_O_CREATE, 4) &&
               BOTH(MEGLER_STORAGE_TRUNCATE, MG_O_TRUNC, 8) && BOTH(MEGLER_STORAGE_APPEND, MG_O_APPEND, 16) && BOTH(MEGLER_STORAGE_EXCLUSIVE, MG_O_EXCL, 32),
               "megler.h's storage flags are the host layer's");
_Static_assert(BOTH(MEGLER_STORAGE_FILE, MG_FOREIGN_FILE, 0) && BOTH(MEGLER_STORAGE_FOLDER, MG_FOREIGN_DIR, 1) && BOTH(MEGLER_STORAGE_ANY, MG_FOREIGN_ANY, 2),
               "megler.h's storage kinds are the host layer's");
_Static_assert(BOTH(MEGLER_STORAGE_OK, MG_E_OK, 0) && BOTH(MEGLER_STORAGE_NOT_FOUND, MG_E_NOENT, 1) && BOTH(MEGLER_STORAGE_DENIED, MG_E_ACCESS, 2) &&
               BOTH(MEGLER_STORAGE_EXISTS, MG_E_EXIST, 3) && BOTH(MEGLER_STORAGE_NOT_A_FOLDER, MG_E_NOTDIR, 4) && BOTH(MEGLER_STORAGE_IS_A_FOLDER, MG_E_ISDIR, 5) &&
               BOTH(MEGLER_STORAGE_FULL, MG_E_NOSPC, 6) && BOTH(MEGLER_STORAGE_FAILED, MG_E_IO, 7) && BOTH(MEGLER_STORAGE_INVALID, MG_E_INVAL, 8) &&
               BOTH(MEGLER_STORAGE_NOT_EMPTY, MG_E_NOTEMPTY, 9) && BOTH(MEGLER_STORAGE_BUSY, MG_E_BUSY, 10) && BOTH(MEGLER_STORAGE_OTHER_DEVICE, MG_E_XDEV, 11),
               "megler.h's storage errors are the host layer's");
#undef BOTH

static megler_storage_host g_storage;
static megler_storage_link g_links[MEGLER_STORAGE_MAX_LINKS];
static char *g_link_names[MEGLER_STORAGE_MAX_LINKS];

/* A link the shell gave and this layer took (one with a name that could not be is not there, whatever its number). */
static bool link_there(int link) { return link >= 0 && link < g_storage.link_count && g_links[link].name; }
static bool link_writable(int link) { return link_there(link) && g_links[link].writable; }

/* What a change to a link is refused with before the shell is asked, or 0. */
static int link_refuses(int link, bool has_function)
{
    if (!link_there(link)) return MG_E_NOENT;
    return link_writable(link) && has_function ? 0 : MG_E_ACCESS;
}

static MG_HOSTCB void *storage_open(void *user, int link, const char *path, int flags, int kind, int *err)
{
    bool changes = kind == MG_FOREIGN_FILE && (flags & (MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC | MG_O_APPEND));
    (void)user;
    *err = changes ? link_refuses(link, true) : link_there(link) ? 0 : MG_E_NOENT;
    return *err ? NULL : g_storage.open(g_storage.user, link, path, flags, kind, err);
}

static MG_HOSTCB bool storage_mkdir(void *user, int link, const char *path, int *err)
{
    (void)user;
    *err = link_refuses(link, g_storage.make_folder != NULL);
    return !*err && g_storage.make_folder(g_storage.user, link, path, err);
}

static MG_HOSTCB bool storage_remove(void *user, int link, const char *path, bool dir, int *err)
{
    (void)user;
    *err = link_refuses(link, g_storage.remove != NULL);
    return !*err && g_storage.remove(g_storage.user, link, path, dir, err);
}

static MG_HOSTCB bool storage_rename(void *user, int from_link, const char *from, int to_link, const char *to, int *err)
{
    (void)user;
    *err = link_refuses(from_link, g_storage.rename != NULL);
    if (!*err) *err = link_refuses(to_link, true);
    return !*err && g_storage.rename(g_storage.user, from_link, from, to_link, to, err);
}

/*
 * A thumbnail asked of the shell, which answers on a thread of its own when it has one (megler_storage_host.thumbnail):
 * the caller waits for it here, for so long. Two hold the request -- the caller and the shell's answer to come -- and
 * the last of them to let go frees it, so an answer that comes after the caller stopped waiting finds it still there.
 */
typedef struct thumb_request {
    mg_lock lock;
    mg_cond cond;
    volatile i32 holders;
    bool answered;
    int status;
    void *data;
    size_t size;
} thumb_request;

static void thumb_let_go(thumb_request *r)
{
    if (mg_atomic_add(&r->holders, -1) != 0) return;
    free(r->data);
    free(r);
}

static MEGLER_CB void thumb_answer(void *core, int status, const void *data, size_t size)
{
    thumb_request *r = (thumb_request *)core;
    void *copy = NULL;
    if (status == MEGLER_STORAGE_OK && data && size) {
        copy = malloc(size);
        if (copy) memcpy(copy, data, size);
        else status = MEGLER_STORAGE_FULL;
    } else if (status == MEGLER_STORAGE_OK) {
        status = MEGLER_STORAGE_FAILED;
    }
    mg_lock_acquire(&r->lock);
    if (!r->answered) {
        r->answered = true;
        r->status = status;
        r->data = copy;
        r->size = copy ? size : 0;
        copy = NULL;
        mg_cond_broadcast(&r->cond);
    }
    mg_lock_release(&r->lock);
    free(copy);
    thumb_let_go(r);
}

bool mg_run_storage_thumbnail(const char *host_path, int size, int mode, unsigned timeout_ms, void **data, size_t *len, int *status)
{
    const char *p = host_path ? host_path + sizeof(MG_FOREIGN_PREFIX) - 1 : NULL;
    thumb_request *r;
    int link = 0, digits = 0;
    u64 until;
    bool got;
    *data = NULL;
    *len = 0;
    *status = MEGLER_STORAGE_INVALID;
    if (!host_path || !mg_path_is_foreign(host_path)) return false;
    /* "megler-link:/<link>/<path in it>" (host/mg_host.h) */
    for (; *p >= '0' && *p <= '9' && digits < 6; p++, digits++) link = link * 10 + (*p - '0');
    if (!digits || *p != '/' || !p[1] || !g_storage.thumbnail || !link_there(link)) return false;
    r = (thumb_request *)mg_alloc(sizeof(*r));
    mg_lock_init(&r->lock);
    mg_cond_init(&r->cond);
    r->holders = 2;
    if (!g_storage.thumbnail(g_storage.user, link, p + 1, size, mode, thumb_answer, r)) {
        /* (Nobody is to answer: the shell's hold goes with the caller's.) */
        *status = MEGLER_STORAGE_FAILED;
        mg_atomic_add(&r->holders, -1);
        thumb_let_go(r);
        return false;
    }
    until = mg_time_monotonic_ns() + (u64)timeout_ms * 1000000ull;
    mg_lock_acquire(&r->lock);
    while (!r->answered) {
        u64 now = mg_time_monotonic_ns();
        if (now >= until) break;
        mg_cond_wait_ns(&r->cond, &r->lock, until - now);
    }
    got = r->answered;
    if (got) {
        *status = r->status;
        *data = r->data;
        *len = r->size;
        r->data = NULL;
    } else {
        *status = MEGLER_STORAGE_BUSY;
    }
    mg_lock_release(&r->lock);
    thumb_let_go(r);
    return got && *status == MEGLER_STORAGE_OK && *data;
}

/* Whether a link's name can be a folder of /sdcard: one part of a path, and not the folder the apps' own parts are in. */
static bool link_name_ok(const char *name)
{
    static const char android[] = "android";
    size_t n = name ? strlen(name) : 0, i;
    bool is_android = n == sizeof(android) - 1;
    if (!n || n > 200 || !strcmp(name, ".") || !strcmp(name, "..")) return false;
    for (i = 0; i < n; i++) {
        char c = name[i];
        if (c == '/' || c == '\\' || c == ':' || (unsigned char)c < 32) return false;
        if (is_android && (c | 32) != android[i]) is_android = false;
    }
    return !is_android;
}

void mg_run_storage(const char *data_dir, const megler_storage_host *storage)
{
    static const mg_foreign foreign = { NULL, storage_open, storage_mkdir, storage_remove, storage_rename };
    mg_fs_link links[MEGLER_STORAGE_MAX_LINKS];
    char *shared = mg_sprintf("%s/sdcard", data_dir);
    int i, k, n = 0;
    mg_foreign_set(NULL);
    for (i = 0; i < MEGLER_STORAGE_MAX_LINKS; i++) {
        free(g_link_names[i]);
        g_link_names[i] = NULL;
    }
    memset(&g_storage, 0, sizeof(g_storage));
    memset(g_links, 0, sizeof(g_links));
    if (storage && storage->links && storage->link_count > 0 && storage->open) {
        g_storage = *storage;
        if (g_storage.link_count > MEGLER_STORAGE_MAX_LINKS) {
            mg_warn("storage: %d links were given and %d is as many as there can be: the rest are left out", g_storage.link_count, MEGLER_STORAGE_MAX_LINKS);
            g_storage.link_count = MEGLER_STORAGE_MAX_LINKS;
        }
        g_storage.links = g_links;
        for (i = 0; i < g_storage.link_count; i++) {
            const char *name = storage->links[i].name, *taken = NULL;
            /* (A link that is left out keeps its number: the numbers are the shell's.) */
            if (!link_name_ok(name)) {
                mg_warn("storage: link %d is left out: \"%s\" cannot be the name of a folder in the shared storage", i, name ? name : "");
                continue;
            }
            /* The shared storage does not tell A from a: nor may two links' names differ in that alone. */
            for (k = 0; k < n && !taken; k++) {
                const char *other = links[k].name;
                size_t a = strlen(name), b = 0;
                if (a != strlen(other)) continue;
                while (b < a && (name[b] == other[b] || ((name[b] ^ other[b]) == 32 && (name[b] | 32) >= 'a' && (name[b] | 32) <= 'z'))) b++;
                if (b == a) taken = other;
            }
            if (taken) {
                mg_warn("storage: link %d (\"%s\") is left out: link \"%s\" has that name already", i, name, taken);
                continue;
            }
            g_link_names[i] = mg_strdup(name);
            g_links[i].name = g_link_names[i];
            g_links[i].writable = storage->links[i].writable;
            links[n].name = g_link_names[i];
            links[n].root = i;
            links[n].read_only = !g_links[i].writable;
            n++;
        }
        if (n) mg_foreign_set(&foreign);
    }
    mg_fs_shared_storage(shared, links, n);
    for (i = 0; i < n; i++) mg_info("storage: /sdcard/%s is a folder of the phone's own (link %d%s)", links[i].name, links[i].root, links[i].read_only ? ", to read only" : "");
    free(shared);
}

/* What is in a folder besides one name: counted, the first few named. */
typedef struct left_behind {
    int count;
    char names[160];
} left_behind;

static MG_HOSTCB void left_one(const char *name, bool is_dir, void *user)
{
    left_behind *l = (left_behind *)user;
    size_t at = strlen(l->names);
    (void)is_dir;
    if (!strcmp(name, "Android")) return;
    if (l->count++ < 6 && at + strlen(name) + 3 < sizeof(l->names)) snprintf(l->names + at, sizeof(l->names) - at, "%s%s", at ? ", " : "", name);
}

/*
 * The other apps that have run here, each with a folder in <data dir>/apps: their own parts of the shared storage are where
 * this app finds them, as on Android 9, where an app with the storage permission reaches every app's Android/data and
 * Android/obb (Android 11 stopped that). A file manager puts a file where a game looks for one: Asphalt 9 reads its
 * qaTestingConfigs.txt in its own two folders. The names of folders that cannot be a package's are passed over. They are
 * looked for when the app first asks for a path that may be in one of them, or lists Android/data or Android/obb
 * (mg_fs_other_apps): a phone on which 155 apps had run spent a tenth of a second on them at every app's start, and their
 * mounts left none for the app's APK (0.1.0.696).
 */
typedef struct other_apps {
    const char *data_dir;
    int count;
} other_apps;

static MG_HOSTCB void other_app(const char *name, bool is_dir, void *user)
{
    other_apps *o = (other_apps *)user;
    const char *c;
    char *own;
    if (!is_dir || name[0] == '.' || !name[0]) return;
    for (c = name; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '_')) return;
    own = mg_run_own_storage(o->data_dir, name);
    mg_fs_other_app(name, own);
    free(own);
    o->count++;
}

char *mg_run_own_storage(const char *data_dir, const char *package) { return mg_sprintf("%s/apps/%s/sdcard", data_dir, package); }

/* mg_fs_other_apps' `find`: `user` is the storage's folder, a copy of the name kept for it. */
static void other_apps_find(void *user)
{
    other_apps others;
    char *apps;
    others.data_dir = (const char *)user;
    others.count = 0;
    apps = mg_sprintf("%s/apps", others.data_dir);
    mg_path_list(apps, other_app, &others, NULL);
    free(apps);
    if (others.count > 1)
        mg_info("storage: the own parts of %d other app(s) are in /sdcard/Android/data and obb, as on Android 9 (looked for now: a path asked for one)",
                others.count - 1);
}

/*
 * The services every app shares -- microG, which Android runs once for all apps -- keep their data in one folder beside the
 * shared storage, <storage_dir>/services/data, which is /data/megler-services to every app: microG's state as an app hosts it
 * (megler.MicroG) and the accounts (megler.Accounts) are there. The service's own package, run as an app (microG's
 * settings), has that folder for its private files, so that what it is set to there is what every app's microG finds: device
 * registration turned on, the check-in's Android ID, the accounts it signed in.
 */
#define SERVICES_GUEST "/data/megler-services"
/*
 * And the folder an app's requests for its feature modules go to the Play Store in, and the Play Store's answers come back
 * in (megler.PlaySplits, docs/PLAY-FEATURE-DELIVERY.md): <storage_dir>/services/play-splits, the same to every app
 * whichever Google Play services it is run with -- the app may be on microG and the Play Store is not.
 */
#define PLAY_SPLITS_GUEST "/data/megler-play-splits"
static bool service_package(const char *package)
{
    return !strcmp(package, "com.google.android.gms") || !strcmp(package, "com.google.android.gsf") ||
           (g_config.gms_package && !strcmp(package, g_config.gms_package));
}

/*
 * microG's services keep theirs apart, <storage_dir>/services/data-microg: an app set to microG instead of Google's own
 * (the shell's Google Services setting) runs microG, whose databases and preferences have the same names as Google's and
 * other contents. Set by mg_run from the services' APK (or microG's own, run as an app).
 */
static bool g_services_microg;

static const char *services_folder(void) { return g_services_microg ? "data-microg" : "data"; }

/* The host folder of an app's private files (/data/data/<package>), malloc'd: its own, or the services' shared one's part. */
static char *internal_dir(const char *data_dir, const char *storage_dir, const char *package)
{
    return service_package(package) ? mg_sprintf("%s/services/%s/%s", storage_dir, services_folder(), package) : mg_sprintf("%s/apps/%s/data", data_dir, package);
}

/* A folder and everything in it. */
struct tree {
    const char *path;
    int files, failed;
};

static void remove_tree(const char *path, struct tree *t);

static MG_HOSTCB void remove_entry(const char *name, bool is_dir, void *user)
{
    struct tree *t = (struct tree *)user;
    char *path = mg_sprintf("%s/%s", t->path, name);
    if (is_dir) remove_tree(path, t);
    else if (mg_path_remove(path, NULL)) t->files++;
    else t->failed++;
    free(path);
}

static void remove_tree(const char *path, struct tree *t)
{
    const char *outer = t->path;
    t->path = path;
    mg_path_list(path, remove_entry, t, NULL);
    t->path = outer;
    if (!mg_path_rmdir(path, NULL)) t->failed++;
}

/*
 * Clearing an app's data, asked for by megler_ask_clear_data (a file named after the package in the shared storage's folder
 * clear-data): done now, before the app's folders are set up and anything of it is open, as Android's "Clear storage" is
 * done with the app stopped. Its private folder goes, and its own Android/data folder in the shared storage; its Android/obb
 * stays, as on Android. Then the ask goes.
 */
/* Whether megler_ask_clear_data (folder clear-data) or megler_ask_clear_cache (clear-cache) asked it of the app's next start. */
static bool asked_at_start(const char *storage_dir, const char *folder, const char *package)
{
    char *ask;
    mg_stat st;
    bool there;
    if (!package || !package[0] || strchr(package, '/')) return false;
    ask = mg_sprintf("%s/%s/%s", storage_dir, folder, package);
    there = mg_path_stat(ask, &st, NULL);
    free(ask);
    return there;
}

bool mg_run_clear_data_asked(const char *storage_dir, const char *package) { return asked_at_start(storage_dir, "clear-data", package); }
bool mg_run_clear_cache_asked(const char *storage_dir, const char *package) { return asked_at_start(storage_dir, "clear-cache", package); }

/*
 * Google's own Play services keep each Google account's sign-in (its long-lived token) in their private files, while the
 * account itself is in the services' shared accounts (megler.Accounts: <storage_dir>/services/data/accounts), which are not
 * the package's data. With the files cleared the account stayed, and every request for a token of it was answered "sign in
 * again" -- on Android a notification that leads to the sign-in, here nothing: the Play Store said "Authentication is
 * required" for good, with nowhere to sign in (a Lumia 950, 0.1.0.699). So the Google accounts go with the data: a file
 * beside the accounts' says so, and megler.Accounts takes them out when it first reads the accounts. microG keeps the
 * sign-in in the account itself (its password): its accounts stay good, and stay.
 */
#define GOOGLE_SIGNED_OUT "google-signed-out"
static void sign_google_accounts_out(const char *storage_dir)
{
    char *accounts = mg_sprintf("%s/services/data/accounts/accounts.json", storage_dir);
    char *mark = mg_sprintf("%s/services/data/accounts/" GOOGLE_SIGNED_OUT, storage_dir);
    mg_stat st;
    if (mg_path_stat(accounts, &st, NULL)) {
        if (mg_file_write_all(mark, "1", 1)) mg_info("run: Google Play services' data was cleared: the Google accounts are signed out with it (%s)", mark);
        else mg_warn("run: Google Play services' data was cleared, and %s could not be written: the Google accounts stay, signed in no more", mark);
    }
    free(accounts);
    free(mark);
}

/*
 * The keys Google Play services make in Android's key store (megler.KeyStoreProvider) are kept with the services' data, in
 * their folder of the services' shared one: one store for the services in every app's process, as their data is one. They
 * were kept in the store of whichever app's process had made them: the services in another app found the encrypted data
 * and not its key ("Keystore cannot load the key with ID: mobstore_encrypt", in users' logs of 681 to 699). Data begun that
 * way still has its keys in the apps' own stores, and megler.KeyStoreProvider looks there too for as long as that data
 * lives. This mark says the data here was begun with the shared store: it is written when the services' folder is not
 * there -- at the first start of anything, and when Clear Data has just removed it (mg_run_clear_data_if_asked, which
 * mg_run_files calls first) -- and, beside that folder and not in it, it stays. With it the shared store is the only one
 * the services have, and a key left in an app's store by data that was cleared since is never taken for the new data's.
 */
#define KEYSTORE_SHARED ".megler-keystore-shared"
void mg_run_services_key_store(const char *storage_dir)
{
    char *services = mg_sprintf("%s/services/%s", storage_dir, services_folder());
    char *gms = mg_sprintf("%s/com.google.android.gms", services), *mark = mg_sprintf("%s/" KEYSTORE_SHARED, services);
    mg_stat st;
    if (!mg_path_stat(gms, &st, NULL) && !mg_path_stat(mark, &st, NULL)) {
        if (mg_path_mkdirs(services) && mg_file_write_all(mark, "1", 1)) mg_info("run: Google Play services' data begins here: their keys are the shared key store's and no app's (%s)", mark);
        else mg_warn("run: %s could not be written: Google Play services' key store goes on looking in the apps' own", mark);
    }
    free(services);
    free(gms);
    free(mark);
}

bool mg_run_clear_data_if_asked(const char *data_dir, const char *storage_dir, const char *package)
{
    char *ask = mg_sprintf("%s/clear-data/%s", storage_dir, package), *internal, *own, *external, *jit;
    struct tree t;
    mg_stat st;
    if (!mg_path_stat(ask, &st, NULL)) {
        free(ask);
        return false;
    }
    internal = internal_dir(data_dir, storage_dir, package);
    own = mg_run_own_storage(storage_dir, package);
    external = mg_sprintf("%s/Android/data/%s", own, package);
    jit = mg_sprintf("%s/apps/%s/jit-cache", data_dir, package);
    memset(&t, 0, sizeof(t));
    if (mg_path_stat(internal, &st, NULL)) remove_tree(internal, &t);
    if (mg_path_stat(external, &st, NULL)) remove_tree(external, &t);
    if (mg_path_stat(jit, &st, NULL)) remove_tree(jit, &t);
    mg_path_remove(ask, NULL);
    if (t.failed) mg_warn("run: the app's data was cleared, as asked, but for %d file(s) or folder(s) that could not be removed (%d files removed)", t.failed, t.files);
    else mg_info("run: the app's data was cleared, as asked: %d files removed from %s, %s and %s", t.files, internal, external, jit);
    free(jit);
    if (!strcmp(package, "com.google.android.gms") && !g_services_microg) sign_google_accounts_out(storage_dir);
    free(ask);
    free(internal);
    free(own);
    free(external);
    return true;
}

/*
 * Clearing an app's cache, asked for by megler_ask_clear_cache (a file named after the package in the shared storage's folder
 * clear-cache), as Android's "Clear cache" does it: what is in the app's private cache and code_cache folders goes, and in
 * its own Android/data/<package>/cache of the shared storage; the folders stay, and so does everything else of the app's.
 * Done now, before anything of the app is open. Then the ask goes.
 */
bool mg_run_clear_cache_if_asked(const char *data_dir, const char *storage_dir, const char *package)
{
    char *ask = mg_sprintf("%s/clear-cache/%s", storage_dir, package), *internal, *own, *dirs[4];
    struct tree t;
    mg_stat st;
    size_t i;
    if (!mg_path_stat(ask, &st, NULL)) {
        free(ask);
        return false;
    }
    internal = internal_dir(data_dir, storage_dir, package);
    own = mg_run_own_storage(storage_dir, package);
    dirs[0] = mg_sprintf("%s/cache", internal);
    dirs[1] = mg_sprintf("%s/code_cache", internal);
    dirs[2] = mg_sprintf("%s/Android/data/%s/cache", own, package);
    /* And the code the JIT kept of its last runs (dvm/mg_dvm_jit_cache.c): Android's Clear cache takes its compiled code too. */
    dirs[3] = mg_sprintf("%s/apps/%s/jit-cache", data_dir, package);
    memset(&t, 0, sizeof(t));
    for (i = 0; i < MG_COUNT(dirs); i++) {
        if (mg_path_stat(dirs[i], &st, NULL) && st.is_dir) {
            /* What is in it, each entry as remove_tree removes a folder's (the folder itself is not listed again). */
            t.path = dirs[i];
            mg_path_list(dirs[i], remove_entry, &t, NULL);
        }
    }
    mg_path_remove(ask, NULL);
    if (t.failed) mg_warn("run: the app's cache was cleared, as asked, but for %d file(s) or folder(s) that could not be removed (%d files removed)", t.failed, t.files);
    else mg_info("run: the app's cache was cleared, as asked: %d files removed from %s, %s, %s and %s", t.files, dirs[0], dirs[1], dirs[2], dirs[3]);
    free(ask);
    free(internal);
    free(own);
    for (i = 0; i < MG_COUNT(dirs); i++) free(dirs[i]);
    return true;
}

#if defined(MEGLER_INTEGRITY_TOOLS) && MEGLER_INTEGRITY_TOOLS
/*
 * The Integrity device profile (megler.IntegrityProfile): opt-in, per app or a global default, chosen in Megler's Settings.
 * The choice is a file named after the package (or ".default" for the global one) in the shared storage's folder "integrity",
 * whose text is the name of a profile carried in the package under profiles/pif, or "off". At the app's start the chosen
 * template is copied into its data as ".pif-selected.json", which IntegrityProfile reads (a pif.json the user put there wins).
 * It is identity only -- Build fields and properties, for BASIC -- not the key attestation. Only in a build made with
 * MEGLER_INTEGRITY_TOOLS=1, whose framework has IntegrityProfile (tools/build-framework.sh); every other build, a release's
 * among them, has neither this nor the Settings' choice.
 */
static char *read_small(const char *path)
{
    size_t n = 0;
    u8 *b = mg_file_read_all(path, &n);
    char *s;
    if (!b) return NULL;
    while (n > 0 && (b[n - 1] == '\n' || b[n - 1] == '\r' || b[n - 1] == ' ' || b[n - 1] == '\t')) n--;
    s = (char *)mg_alloc(n + 1);
    memcpy(s, b, n);
    s[n] = 0;
    free(b);
    return s;
}

/* A profile name may name a file under profiles/pif, so only letters, digits and -_. , and never "..". */
static bool safe_profile_name(const char *s)
{
    size_t i;
    if (!s || !s[0]) return false;
    for (i = 0; s[i]; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-' || s[i] == '_' || s[i] == '.'))
            return false;
    return strstr(s, "..") == NULL;
}

static void integrity_apply(const char *storage_dir, const char *package, const char *internal)
{
    char *path, *name, *src, *dst;
    size_t n = 0;
    u8 *b;
    if (!storage_dir || !storage_dir[0] || !package || !package[0] || strchr(package, '/')) return;
    dst = mg_sprintf("%s/.pif-selected.json", internal);
    path = mg_sprintf("%s/integrity/%s", storage_dir, package);
    name = read_small(path);
    free(path);
    if (!name) {
        path = mg_sprintf("%s/integrity/.default", storage_dir);
        name = read_small(path);
        free(path);
    }
    if (!name || !strcmp(name, "off") || !safe_profile_name(name)) {
        mg_path_remove(dst, NULL);
        free(name);
        free(dst);
        return;
    }
    src = mg_sprintf("%s/profiles/pif/%s.json", megler_package_dir(), name);
    b = mg_file_read_all(src, &n);
    if (b) {
        mg_path_mkdirs(internal);
        if (mg_file_write_all(dst, b, n)) mg_info("integrity: profile %s applied to %s", name, package);
        else mg_warn("integrity: could not write %s", dst);
        free(b);
    } else {
        mg_warn("integrity: profile %s has no file at %s; not applied", name, src);
        mg_path_remove(dst, NULL);
    }
    free(src);
    free(name);
    free(dst);
}

/* Megler's Settings set it (ui/SettingsScreen.cpp): the choice above, written or removed in the shared storage. */
void megler_set_integrity_profile(const char *package, const char *name)
{
    const char *storage = megler_storage_dir();
    char *dir, *path;
    if (!storage || !storage[0] || (package && strchr(package, '/'))) return;
    dir = mg_sprintf("%s/integrity", storage);
    mg_path_mkdirs(dir);
    path = mg_sprintf("%s/%s", dir, (package && package[0]) ? package : ".default");
    if (!name || !name[0]) mg_path_remove(path, NULL);
    else mg_file_write_all(path, name, strlen(name));
    free(dir);
    free(path);
}
#endif

void mg_run_files(const char *data_dir, const char *storage_dir, const char *package, const megler_storage_host *storage)
{
    char *services = mg_sprintf("%s/services/%s", storage_dir, services_folder());
    char *internal;
    static char *others_dir;           /* the storage's folder as other_apps_find is told it */
    char *own = mg_run_own_storage(storage_dir, package), *was;
    left_behind left;
    mg_run_clear_data_if_asked(data_dir, storage_dir, package);
    mg_run_clear_cache_if_asked(data_dir, storage_dir, package);
    mg_run_services_key_store(storage_dir);
    internal = internal_dir(data_dir, storage_dir, package);
#if defined(MEGLER_INTEGRITY_TOOLS) && MEGLER_INTEGRITY_TOOLS
    integrity_apply(storage_dir, package, internal);
#endif
    mg_fs_configure(package, internal, own);
    mg_path_mkdirs(services);
    mg_fs_mount(SERVICES_GUEST, services);
    free(services);
    services = mg_sprintf("%s/services/play-splits", storage_dir);
    mg_path_mkdirs(services);
    mg_fs_mount(PLAY_SPLITS_GUEST, services);
    free(services);
    mg_run_storage(storage_dir, storage);
    was = others_dir;
    others_dir = mg_strdup(storage_dir);
    mg_fs_other_apps(other_apps_find, others_dir);
    free(was);
    /*
     * Until the storage was shared every app had a whole one to itself, in the folder its own part is still kept in. What an app put
     * there outside Android/data and Android/obb is still on the disk and no longer in /sdcard. Nothing is moved; it is said.
     */
    memset(&left, 0, sizeof(left));
    if (mg_path_list(own, left_one, &left, NULL) && left.count)
        mg_warn("storage: %d thing(s) this app kept in a storage of its own are not in the shared one, where it now looks: %s%s (still in %s)", left.count, left.names,
                left.count > 6 ? ", ..." : "", own);
    free(internal);
    free(own);
}

/* The splits megler_run_config names, in its folder (sorted by name) and then in its list, each once, into g_splits. */
static void gather_splits(const megler_run_config *config)
{
    char **listed = NULL;
    int n = mg_apk_list_splits(config->splits_dir, &listed), i, k;
    g_splits = (char **)mg_alloc(sizeof(char *) * (size_t)(n + (config->split_count > 0 ? config->split_count : 0) + 1));
    g_nsplits = 0;
    for (i = 0; i < n; i++) g_splits[g_nsplits++] = listed[i];
    free(listed);
    for (i = 0; i < config->split_count; i++) {
        if (!config->split_apks || !config->split_apks[i]) continue;
        for (k = 0; k < g_nsplits && strcmp(g_splits[k], config->split_apks[i]); k++) { }
        if (k == g_nsplits) g_splits[g_nsplits++] = mg_strdup(config->split_apks[i]);
    }
}

/* A computer's adb key the user has not allowed yet: the shell's question (megler_system_host.adb_key). */
static int ask_adb_key(void *user, const char *fingerprint, const char *comment)
{
    (void)user;
    if (!g_config.system.adb_key) return MG_ADBD_KEY_REFUSED;
    switch (g_config.system.adb_key(g_config.system.user, fingerprint, comment)) {
    case 2: return MG_ADBD_KEY_ALLOWED;
    case 1: return MG_ADBD_KEY_ALLOWED_ONCE;
    default: return MG_ADBD_KEY_REFUSED;
    }
}

/* adb install's APK handed to the shell's installer, as an app hands one (megler_system_host.install_apk). */
static bool install_for_adb(void *user, const char *host_path, const char *name)
{
    (void)user;
    return g_config.system.install_apk && g_config.system.install_apk(g_config.system.user, host_path, name);
}

/* The flag address-reserve-<MB>: each reserve of addresses that many megabytes (1 to 512); address-reserves-<N>: N of them (0 to 4). */
static void reserve_size_flag(const char *rest, void *user)
{
    long n = strtol(rest, NULL, 10);
    if (n > 0 && n <= 512) *(int *)user = (int)n;
}

/* The flag bitmap-region-<MB>: the bitmaps' region that many megabytes (0 to 512; 0: none). */
static void region_size_flag(const char *rest, void *user)
{
    char *end = NULL;
    long n = strtol(rest, &end, 10);
    if (end != rest && n >= 0 && n <= 512) *(int *)user = (int)n;
}

/* The flag stack-cap-kb-<N>: native threads' stacks of at most N KB where they asked for up to 1 MB (64 to 1024). */
static void stack_cap_flag(const char *rest, void *user)
{
    char *end = NULL;
    long n = strtol(rest, &end, 10);
    if (end != rest && n >= 64 && n <= 1024) *(int *)user = (int)n;
}

static void reserve_count_flag(const char *rest, void *user)
{
    char *end = NULL;
    long n = strtol(rest, &end, 10);
    if (end != rest && n >= 0 && n <= 4) *(int *)user = (int)n;
}

bool mg_run_start(const megler_run_config *config)
{
    static mg_apk_info info;
    int i;
    g_error[0] = 0;
    if (g_started_once) {
        mg_run_set_error("an app has already run in this process; close Megler and open it again to start another");
        return false;
    }
    if (!mg_core_can_run()) {
        mg_run_set_error("Android code cannot run: executable memory was refused (is the codeGeneration capability granted?)");
        return false;
    }
    if (!config || !config->apk_path) {
        mg_run_set_error("no APK given");
        return false;
    }
    mg_apk_free_list(g_splits, g_nsplits);
    gather_splits(config);
    if (!mg_apk_read_app(config->apk_path, (const char *const *)g_splits, g_nsplits, config->splits_dir, &info)) {
        mg_run_set_error("%s", info.error[0] ? info.error : "the APK cannot be read");
        return false;
    }
    if (!info.runnable) {
        mg_run_set_error("%s", info.reason);
        mg_apk_info_free(&info);
        return false;
    }
    g_driver = mg_driver_find(info.engine);
    if (!g_driver) {
        mg_run_set_error("no driver yet for this kind of app (%s)", info.engine);
        mg_apk_info_free(&info);
        return false;
    }
    g_started_once = true;
    g_config = *config;
    g_apk_path = mg_strdup(config->apk_path);
    g_config.apk_path = g_apk_path;
    g_config.gms_apk_path = config->gms_apk_path ? mg_strdup(config->gms_apk_path) : NULL;
    g_config.gms_splits_dir = config->gms_apk_path && config->gms_splits_dir && config->gms_splits_dir[0] ? mg_strdup(config->gms_splits_dir) : NULL;
    g_config.gms_package = config->gms_package && config->gms_package[0] ? mg_strdup(config->gms_package) : NULL;
    /*
     * A microG of another name (gms_package: MicroG RE) is microG's whatever its APK has: the shell hosts no other under another
     * name (megler_run_config.gms_package). MicroG RE 6.1.4 has no file under org/microg/, and its data went to Google's own
     * folder. The app's own APK says so by its manifest too (mg_apk_info.microg_components); Google's own APK, given at every
     * start, is not read for it (its manifest is a megabyte).
     */
    {
        const bool variant = g_config.gms_package && strcmp(g_config.gms_package, "com.google.android.gms") != 0;
        g_services_microg = (config->gms_apk_path && (variant || mg_apk_is_microg(config->gms_apk_path))) ||
                            ((!strcmp(info.package, "com.google.android.gms") || (g_config.gms_package && !strcmp(info.package, g_config.gms_package))) &&
                             (info.microg_components || mg_apk_is_microg(config->apk_path)));
    }
    if (g_config.gms_package) mg_info("run: Google Play services go by %s in this app", g_config.gms_package);
    if (g_services_microg) mg_info("run: Google Play services are microG's: their data is the shared folder's services/data-microg");
    g_config.gsf_apk_path = config->gsf_apk_path ? mg_strdup(config->gsf_apk_path) : NULL;
    /* Which OpenGL ES the app is to draw with, before anything of it is loaded (the string is the caller's: not kept). */
    mg_egl_choose(config->gles);
    g_config.gles = NULL;
    /* The host's fonts are the caller's until this returns (megler.h), and read by the driver on the app's thread: kept. */
    g_config.host_fonts = NULL;
    g_config.host_font_count = 0;
    if (config->host_fonts && config->host_font_count > 0) {
        int count = config->host_font_count > 64 ? 64 : config->host_font_count, kept = 0;
        megler_host_font *fonts = (megler_host_font *)mg_alloc((size_t)count * sizeof(*fonts));
        for (i = 0; i < count; i++) {
            if (!config->host_fonts[i].path || !config->host_fonts[i].langs) continue;
            fonts[kept].path = mg_strdup(config->host_fonts[i].path);
            fonts[kept].index = config->host_fonts[i].index;
            fonts[kept].langs = mg_strdup(config->host_fonts[i].langs);
            kept++;
        }
        g_config.host_fonts = fonts;
        g_config.host_font_count = kept;
    }
    /*
     * The drivers see the splits as one list, of those the reading took (a split of another app is no split of this one),
     * in the order of info.splits, which names them.
     */
    g_config.split_apks = (const char *const *)g_splits;
    g_config.split_count = 0;
    for (i = 0; i < g_nsplits; i++) {
        mg_apk_info *part = (mg_apk_info *)mg_alloc(sizeof(*part));
        if (g_config.split_count >= MG_APK_MAX_SPLITS) {
            /* (said: an app that misses a feature module it has asks the Play Store for it at every start, issue #76) */
            mg_warn("run: the app has more than %d splits, as many as it is run with: %s is left out", MG_APK_MAX_SPLITS, g_splits[i]);
            free(g_splits[i]);
        } else if (mg_apk_read_info(g_splits[i], part) && !strcmp(part->package, info.package) && part->split[0])
            g_splits[g_config.split_count++] = g_splits[i];
        else free(g_splits[i]);
        free(part);
    }
    g_nsplits = g_config.split_count;

    if (!mg_ld_add_apk(config->apk_path)) {
        mg_run_set_error("the APK cannot be opened");
        mg_apk_info_free(&info);
        return false;
    }
    for (i = 0; i < g_config.split_count; i++) mg_ld_add_apk(g_config.split_apks[i]);
    if (g_config.split_count) {
        char names[3000];      /* (an app may have scores of splits: TikTok Lite 48 has some forty) */
        size_t at = 0;
        names[0] = 0;
        for (i = 0; i < info.nsplits && at + 4 < sizeof(names); i++) at += (size_t)snprintf(names + at, sizeof(names) - at, "%s%s", i ? ", " : "", info.splits[i]);
        mg_info("run: the app is in %d APKs, its base and the split%s %s", g_config.split_count + 1, g_config.split_count == 1 ? "" : "s", names);
    }

    /* The phone's sensors, for its SensorManager and its native code's ASensorManager (ndk/mg_sensors.c). */
    mg_sensors_set_host(&g_config.sensors);
    /* The phone's Bluetooth LE radio, for its android.bluetooth (run/mg_bluetooth.c). */
    mg_bluetooth_set_host(&g_config.bluetooth);
    /* The phone's NFC, for its android.nfc: tags read, card emulation (run/mg_nfc.c). */
    mg_nfc_set_host(&g_config.nfc);
    /* Each app gets its own Android data directories under ours, and all of them one shared storage. */
    mg_run_files(megler_data_dir(), megler_storage_dir(), info.package, &g_config.storage);
    /* adb's daemon (docs/ADB.md), which listens while USB debugging is on: the app's files are in place, its code not started yet. */
    mg_adbd_start_for_app(info.package, g_config.apps_dir, ask_adb_key, NULL, install_for_adb, NULL);

    mg_guest_exit_hook = on_guest_exit;
    mg_core_set_crash_hook(on_crash);
    /* The surface the drivers read from now on: the config's until megler_set_surface says otherwise. */
    mg_run_surface_start(config->width, config->height, config->density_dpi, config->rotation);
    g_gamepad_buttons = g_gamepad_connected ? MEGLER_PAD_CONNECTED : 0;
    memset(g_gamepad_axes, 0, sizeof(g_gamepad_axes));
    mg_atomic_xchg(&g_active, 1);
    mg_info("run: %s (%s) with the %s driver, %dx%d at %d dpi, turned %d degrees", info.package, info.label[0] ? info.label : "no label", g_driver->name,
            config->width, config->height, config->density_dpi, (config->rotation & 3) * 90);
    mg_bionic_hang_watch_start();
    /* Where the process's time goes, every thread of it, always (run/mg_cpu.c; the flag no-cpu leaves it off). */
    mg_cpu_start();
    if (mg_flag("trace-cpu")) mg_bionic_cpu_trace_start();
    if (mg_flag("trace-native-stacks")) mg_bionic_native_stacks_start();
    if (mg_flag("trace-profile")) mg_bionic_profile_start();
    /* (On by itself where some cores are faster than others -- a phone's big and little clusters --, the flag no-fast-cores
       keeping it off; the flag fast-cores starts it anyway.) */
    if (mg_flag("fast-cores") || (!mg_flag("no-fast-cores") && mg_host_has_fast_cores())) mg_bionic_fast_cores_start();
    /*
     * An app's thread that waits 100 ms for a core, every one taken by threads above it, is lifted until it has run: Windows
     * runs only the highest ready threads, where Linux gives each a share (mg_host.h, mg_thread_watch_starved; Windows only;
     * the flag no-starved-watch keeps it off).
     */
    if (mg_app_threads_give_way() && !mg_flag("no-starved-watch")) mg_thread_watch_starved(100000000ull);
    /* (The flag no-thread-priorities: every thread at the process's priority, where the host's are strict -- QNX.) */
    if (mg_flag("no-thread-priorities")) mg_thread_priorities_off();
    if (mg_flag("trace-waits")) mg_bionic_waits_start();
    /*
     * Addresses kept in reserve for an allocation that finds no room, in a 32-bit process (mg_host.h): two stretches of 48 MB
     * (Asphalt 9's buffers of Mesa's that found none were 32 and 40 MB), taken before the app has made anything; the flag
     * address-reserve-<MB> takes another size, address-reserves-<N> another number (to 4), no-address-reserve none.
     */
    /* The core's big blocks (bitmaps' pixels) at the top of the free addresses (mg_base.c, "big blocks"); big-blocks-low: the heap's. */
    mg_big_set_high(!mg_flag("big-blocks-low"));
    /*
     * And their region for bitmaps' pixels of 1 MB or more (mg_base.c, "the bitmaps' region"): bitmap-region-<MB>, 0 for
     * none; bitmap-region-from-<MB>, the live pixels in such blocks from which it is reserved (0: at the first block).
     */
    {
        int mb = 64, from = 16;
        mg_flags_each("bitmap-region-", region_size_flag, &mb);
        mg_flags_each("bitmap-region-from-", region_size_flag, &from);
        mg_big_set_region((u32)mb, (u32)from);
    }
    /*
     * And the threads' stacks' region (mg_base.c, "the threads' stacks' region"; bionic/mg_pthread.c, region_main): a guest
     * thread's stack from pieces of 16 MB at the top of the free addresses, not Windows' own at the bottom among the heap's
     * blocks. Off (0.1.0.943: Facebook's largest free stretches came out smaller with it): stack-region turns
     * it on, 256 MB; stack-region-<MB>, the most it holds (0 to 512); no-stack-region or 0, none;
     * stack-region-keep-<MB>, what of the largest free stretch a piece of it must leave free (0 to 512; 48).
     */
    {
        int mb = (int)mg_stack_region_size(), keep = (int)mg_stack_region_keep();
        if (!mb && mg_flag("stack-region")) mb = 256;
        mg_flags_each("stack-region-", region_size_flag, &mb);
        mg_flags_each("stack-region-keep-", region_size_flag, &keep);
        if (mg_flag("no-stack-region")) mb = 0;
        mg_stack_region_set((u32)mb);
        mg_stack_region_set_keep((u32)keep);
    }
    /*
     * And the cap on a native thread's stack (bionic/mg_pthread.c, stack_capped): stack-cap-kb-<N>, N KB (64 to 1024; 384 in a
     * 32-bit process), no-stack-cap none.
     */
    {
        int kb = (int)mg_pthread_stack_cap();
        mg_flags_each("stack-cap-kb-", stack_cap_flag, &kb);
        if (mg_flag("no-stack-cap")) kb = 0;
        mg_pthread_set_stack_cap((u32)kb);
    }
    if (sizeof(void *) == 4 && !mg_flag("no-address-reserve")) {
        int mb = 48, count = 2;
        mg_flags_each("address-reserve-", reserve_size_flag, &mb);
        mg_flags_each("address-reserves-", reserve_count_flag, &count);
        if (mb > 0 && count > 0) {
            mg_host_reserve_want((u32)count, (u32)mb);
            mg_host_reserve_refill();
        }
    }
    if (!g_driver->start(&g_config, &info)) {
        mg_atomic_xchg(&g_active, 0);
        if (!g_error[0]) mg_run_set_error("the app did not start");
        mg_apk_info_free(&info);
        return false;
    }
    mg_apk_info_free(&info);
    return true;
}

void mg_run_touch(int phase, int pointer_id, float x, float y)
{
    if (g_active && g_driver && g_driver->touch) g_driver->touch(phase, pointer_id, x, y);
}

void mg_run_key(int android_keycode, bool down)
{
    if (g_active && g_driver && g_driver->key) g_driver->key(android_keycode, down);
}

/* The host sends snapshots on its input thread. Report edges and changed axes in order. */
void mg_run_gamepad(unsigned buttons, float lx, float ly, float rx, float ry, float lt, float rt)
{
    static const int keycodes[] = { 108, 109, 96, 97, 99, 100, 19, 20, 21, 22, 102, 103, 106, 107 };
    const float axes[] = { lx, ly, rx, ry, lt, rt,
        (float)(!!(buttons & MEGLER_PAD_RIGHT) - !!(buttons & MEGLER_PAD_LEFT)),
        (float)(!!(buttons & MEGLER_PAD_DOWN) - !!(buttons & MEGLER_PAD_UP)) };
    const int id = MEGLER_DEVICE_ID_GAMEPADS;
    const unsigned changed = buttons ^ g_gamepad_buttons;
    const bool connected = (buttons & MEGLER_PAD_CONNECTED) != 0;
    if (connected && !g_gamepad_connected)
        mg_run_input_device(id, MEGLER_DEVICE_GAMEPAD, true, "Xbox Controller", 0, 0);
    for (unsigned i = 0; i < MG_COUNT(keycodes); ++i) {
        const unsigned bit = 1u << i;
        if (changed & bit) mg_run_device_key(id, keycodes[i], (buttons & bit) != 0, 0);
    }
    if (memcmp(axes, g_gamepad_axes, sizeof(axes))) {
        mg_run_gamepad_axes(id, axes);
        memcpy(g_gamepad_axes, axes, sizeof(axes));
    }
    if (!connected && g_gamepad_connected)
        mg_run_input_device(id, MEGLER_DEVICE_GAMEPAD, false, "", 0, 0);
    mg_atomic_xchg(&g_gamepad_connected, connected);
    g_gamepad_buttons = buttons;
}

bool mg_run_gamepad_connected(void) { return g_gamepad_connected != 0; }

/* Whether the app is told it has android.hardware.gamepad (PackageManager.hasSystemFeature): where the shell follows a
 * controller itself and asks to be told of an app that wants one (megler_set_gamepad_request_host: the Xbox's), whether
 * one is connected; anywhere else always, as before PR #124. */
bool mg_run_gamepad_feature(void) { return !g_gamepad_request_host || g_gamepad_connected; }

void megler_set_gamepad_request_host(megler_gamepad_request_fn notify)
{
    g_gamepad_request_host = notify;
    mg_atomic_xchg(&g_gamepad_requested, 0);
}

void mg_run_gamepad_request(void)
{
    if (g_gamepad_request_host && !mg_atomic_xchg(&g_gamepad_requested, 1))
        g_gamepad_request_host();
}

/* A keyboard's key with its meta state: to a driver that takes one; any other has the key alone. */
void mg_run_key_meta(int android_keycode, bool down, int meta_state)
{
    if (!g_active || !g_driver) return;
    if (g_driver->key_meta) g_driver->key_meta(android_keycode, down, meta_state);
    else if (g_driver->key) g_driver->key(android_keycode, down);
}

void mg_run_mouse(int what, float x, float y, float amount)
{
    if (g_active && g_driver && g_driver->mouse) g_driver->mouse(what, x, y, amount);
}

/*
 * The shell's input devices (megler_input_device): kept here, across runs, so that an app that starts later finds those said
 * before it; a change is the driver's news (devices_changed), which the Java driver passes to InputDevice's list. A game
 * controller's axes as last said are kept with it.
 */
#define MAX_DEVICES 16
typedef struct run_device {
    int id, kind, vendor, product;
    char name[128];
    float axes[MEGLER_GAMEPAD_AXES];
} run_device;
static mg_lock g_device_lock = MG_LOCK_NAMED("the input devices' lock");
static run_device g_devices[MAX_DEVICES];
static int g_ndevices;

static const char *device_kind(int kind)
{
    return kind == MEGLER_DEVICE_KEYBOARD ? "keyboard" : kind == MEGLER_DEVICE_MOUSE ? "mouse" : kind == MEGLER_DEVICE_GAMEPAD ? "game controller" : "device";
}

void mg_run_input_device(int id, int kind, bool present, const char *name, int vendor, int product)
{
    int i, at = -1;
    bool changed = false;
    char clean[128];
    if (id < 2 || kind < MEGLER_DEVICE_KEYBOARD || kind > MEGLER_DEVICE_GAMEPAD) return;
    /* (A name is one field of a line: no tabs or line ends in it.) */
    mg_strlcpy(clean, name && name[0] ? name : device_kind(kind), sizeof(clean));
    for (i = 0; clean[i]; i++)
        if (clean[i] == '\t' || clean[i] == '\n' || clean[i] == '\r') clean[i] = ' ';
    mg_lock_acquire(&g_device_lock);
    for (i = 0; i < g_ndevices; i++)
        if (g_devices[i].id == id) at = i;
    if (!present) {
        if (at >= 0) {
            memmove(g_devices + at, g_devices + at + 1, sizeof(g_devices[0]) * (size_t)(g_ndevices - at - 1));
            g_ndevices--;
            changed = true;
        }
    } else if (at < 0) {
        if (g_ndevices < MAX_DEVICES) {
            run_device *d = &g_devices[g_ndevices++];
            memset(d, 0, sizeof(*d));
            d->id = id;
            d->kind = kind;
            d->vendor = vendor;
            d->product = product;
            mg_strlcpy(d->name, clean, sizeof(d->name));
            changed = true;
        }
    } else {
        run_device *d = &g_devices[at];
        if (d->kind != kind || d->vendor != vendor || d->product != product || strcmp(d->name, clean)) {
            d->kind = kind;
            d->vendor = vendor;
            d->product = product;
            mg_strlcpy(d->name, clean, sizeof(d->name));
            changed = true;
        }
    }
    mg_lock_release(&g_device_lock);
    if (!changed) return;
    mg_info("input: %s %d (%s, %04x:%04x) %s", device_kind(kind), id, clean, (unsigned)vendor & 0xffff, (unsigned)product & 0xffff,
            present ? "is there" : "went");
    if (g_active && g_driver && g_driver->devices_changed) g_driver->devices_changed();
}

char *mg_run_input_devices(void)
{
    char *out, *p;
    int i;
    size_t size = 1;
    mg_lock_acquire(&g_device_lock);
    for (i = 0; i < g_ndevices; i++) size += 64 + strlen(g_devices[i].name);
    out = p = (char *)mg_alloc(size);
    *p = 0;
    for (i = 0; i < g_ndevices; i++)
        p += snprintf(p, size - (size_t)(p - out), "%d\t%d\t%d\t%d\t%s\n", g_devices[i].id, g_devices[i].kind, g_devices[i].vendor, g_devices[i].product,
                      g_devices[i].name);
    mg_lock_release(&g_device_lock);
    return out;
}

void mg_run_device_key(int device_id, int android_keycode, bool down, int meta_state)
{
    if (!g_active || !g_driver) return;
    if (g_driver->device_key) g_driver->device_key(device_id, android_keycode, down, meta_state);
    else mg_run_key_meta(android_keycode, down, meta_state);
}

void mg_run_gamepad_axes(int device_id, const float *axes)
{
    int i;
    bool known = false;
    if (!axes) return;
    mg_lock_acquire(&g_device_lock);
    for (i = 0; i < g_ndevices; i++)
        if (g_devices[i].id == device_id && g_devices[i].kind == MEGLER_DEVICE_GAMEPAD) {
            memcpy(g_devices[i].axes, axes, sizeof(g_devices[i].axes));
            known = true;
        }
    mg_lock_release(&g_device_lock);
    if (known && g_active && g_driver && g_driver->gamepad_axes) g_driver->gamepad_axes(device_id);
}

bool mg_run_gamepad_axes_now(int device_id, float *axes)
{
    int i;
    bool known = false;
    mg_lock_acquire(&g_device_lock);
    for (i = 0; i < g_ndevices; i++)
        if (g_devices[i].id == device_id && g_devices[i].kind == MEGLER_DEVICE_GAMEPAD) {
            memcpy(axes, g_devices[i].axes, sizeof(g_devices[i].axes));
            known = true;
        }
    mg_lock_release(&g_device_lock);
    return known;
}

int mg_run_back(unsigned quiet_ms, unsigned max_ms)
{
    if (g_active && g_driver && g_driver->back) return g_driver->back(quiet_ms, max_ms);
    mg_run_key(4, true);
    mg_run_key(4, false);
    return MEGLER_BACK_TAKEN;
}

/*
 * The system timer's finer tick wanted while the app is seen, or heard within the last 5 s (mg_host_timer_fine): a phone's
 * tick is every process's, a suspended one's too, and Megler's apps in the background held it at 1 ms for as long as they
 * were kept. Android gives a background app's timers 50 ms of slack. Asked at a pause or a resume, by the processor's
 * profile once a second while the app rests, and by the mixer when the app is heard while paused.
 */
void mg_run_timer_check(void)
{
    static volatile i32 told = -1;
    const i32 want = !g_paused || mg_audio_heard_within(5000);
    if (mg_atomic_xchg(&told, want) != want) mg_host_timer_fine(want != 0);
}

void mg_run_set_paused(bool paused)
{
    /* Android hands an app in the background no sensor events: the phone's are stopped meanwhile. */
    mg_sensors_set_paused(paused);
    mg_atomic_xchg(&g_paused, paused ? 1 : 0);
    mg_run_timer_check();
    if (g_active && g_driver && g_driver->set_paused) g_driver->set_paused(paused);
}

void mg_run_set_focused(bool focused)
{
    if (g_active && g_driver && g_driver->set_focused) g_driver->set_focused(focused);
}

void mg_run_stop(void)
{
    if (!g_active) return;
    if (g_driver && g_driver->stop) g_driver->stop();
    else mg_run_ended(0, mg_run_stopped_reason());
}

/* mg_run_stop_because's reason: written once (g_stop_reason_set 1 while it is, 2 after). */
static char g_stop_reason[400];
static volatile i32 g_stop_reason_set;

void mg_run_stop_because(const char *why)
{
    if (!g_active) return;
    if (mg_atomic_cas(&g_stop_reason_set, 0, 1) == 0) {
        mg_strlcpy(g_stop_reason, why && why[0] ? why : "stopped", sizeof(g_stop_reason));
        mg_atomic_xchg(&g_stop_reason_set, 2);
        mg_run_set_error("%s", g_stop_reason);
    }
    mg_run_stop();
}

const char *mg_run_stopped_reason(void) { return g_stop_reason_set == 2 ? g_stop_reason : "stopped"; }
