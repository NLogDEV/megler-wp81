/*
 * The driver for an app that is Java: an Activity, views, no engine.
 *
 * Unlike the other drivers this one plays no Java part in C. It starts the
 * Dalvik runtime (dvm/) on Android's libcore, puts the Java framework and the
 * app's own DEX files after it, and calls megler.AppRunner.run on a thread that
 * stands for Android's main thread. The framework is core/framework's
 * (tools/build-framework.sh): android.* in Java, which does in the app's own
 * process what Android does in system_server -- the Application, the
 * activity stack, the main Looper, views measured, laid out and drawn into a
 * bitmap. What it cannot do in Java it asks of megler.* classes' native
 * methods. This file is megler.Native: the log, the APK's files, the screen's
 * size, input, the end of the app. megler.Gfx, the drawing, is mg_java_gfx.c;
 * OpenGL ES and EGL, and a GLSurfaceView's thread, mg_java_gl.c.
 *
 * Everything the runtime needs to start is in one folder laid out like
 * Android's /system, the "Android root" (tools/dvm-android-root.sh):
 * megler_run_config.android_root, or the folder `android` in the package.
 *
 * Input is not delivered: it is asked for. The framework's main loop calls
 * pollInput between messages (every 8 ms at most), so megler_touch and the
 * rest only queue here, and everything that happens to the app happens on its
 * main thread. Stopping is the same: a flag the next poll sees, which
 * finishes every activity; the framework then calls exit, and the main loop
 * is told to end.
 */
#include <stdarg.h>
#include <stdio.h>

#include "../artvm/mg_artvm.h"
#include "../bionic/mg_bionic.h"
#include "../bionic/mg_fd.h"
#include "../dvm/mg_dvm_internal.h"
#include "../host/mg_host.h"
#include "../mg_core.h"
#ifdef MG_WP81
#include "../dvm/mg_wp81_start.h"
#include "../../include/megler_wp81_graphics.h"
#endif
#include "../ld/mg_ld.h"
#include "../ndk/mg_audio.h"
#include "../ndk/mg_egl.h"
#include "../ndk/mg_mic.h"
#include "../ndk/mg_ndk.h"
#include "../run/mg_run.h"
#include "../run/mg_cpu.h"
#include "../run/mg_ipc.h"
#include "../zip/mg_zip.h"
#include "mg_driver.h"
#include "../adb/mg_adbd.h"
#include "../apk/mg_arsc.h"
#include "mg_java.h"
#include "mg_java_gfx.h"
#include "mg_java_gl.h"

#define MAX_EVENTS 256
/*
 * The app's splits are APKs 2 on, as many as MG_APK_MAX_SPLITS (Native.splitPaths names them, and the framework's Resources
 * looks in them). There were ten: TikTok Lite from Google Play is installed with ten, and the feature module Play Store adds
 * to it (with the module's own splits for the processor, the language and the density) was left out, or the density's
 * pictures of it (issue #6); then 32, and TikTok Lite 48 has more (issue #76).
 */
#define FIRST_SPLIT_APK 2
#define MAX_SPLITS MG_APK_MAX_SPLITS
/*
 * The APKs after the splits (FIRST_LIBRARY_APK) are those the framework adds (addApk): Google Play services' and its framework's for an app
 * that hosts them, the resource archives each keeps for the language (locale-filtered-resources), and the WebView's. Play
 * Store with Google Play services hosted took the four of 16 there were before the WebView's, and its sign-in page had no
 * WebView. And Google Play services' splits (mount_gms_splits) and the modules it loads (Cronet, the ads, the maps,
 * Vision's): Play Store took 17 of the 20 there were on a Lumia 650 (0.1.0.684) before Google Play services' splits were
 * added too. Thirty-six places for them.
 */
#define MAX_APKS (FIRST_SPLIT_APK + MAX_SPLITS + 36)
/* Google Play services' splits an app that hosts them reads (mount_gms_splits): a bundle from Play Store has a few. */
#define MAX_GMS_SPLITS 12

/* When the app's main thread began (main_thread): its first frame's time is said from there (mg_dvm_jit_cache_first_frame). */
static u64 g_java_started_ns;

/* The phases of an event as megler.AppRunner.deliver reads them. */
enum { EV_DOWN = 0, EV_MOVE = 1, EV_UP = 2, EV_CANCEL = 3, EV_KEY = 4, EV_BACK = 5, EV_HOST_PAUSE = 6, EV_TEXT = 7, EV_INSETS = 8, EV_PHONE = 10, EV_SURFACE = 11,
       EV_PICKED = 12, EV_MEMORY = 13, EV_MOUSE = 14, EV_DEVICES = 15, EV_JOY = 16 };

#define MAX_TEXT 512
#define MAX_PHONE 64
#define MAX_PICKED 16

static struct {
    const megler_run_config *config;
    char *root;                        /* the Android root, a host path */
    char activity[200], application[200], package[128];
    char guest_apk[400];               /* the APK's path as the app sees it */
    bool apache_http;                  /* the app gets Android's legacy Apache HTTP client (org.apache.http.legacy): see apache_http_wanted */
    bool test_base;                    /* the app gets android.test.base (JUnit 3's junit.framework, android.test): see test_base_wanted */
    bool platform_app;                 /* an app of the platform's own (sharedUserId android.uid.system): see add_platform_framework */
    int min_sdk;                       /* the oldest Android the app runs on, its manifest's minSdkVersion (0: it names none) */
    /*
     * The app's splits (megler_run_config.split_apks, as many as there is room for): their names from their manifests
     * ("config.armeabi_v7a"), their paths as the app sees them (Native.splitPaths), and whether they have code.
     */
    int nsplits;
    char split_names[MAX_SPLITS][96];
    char *guest_splits[MAX_SPLITS];
    bool split_code[MAX_SPLITS];
    /* The feature splits of an app with android:isolatedSplits, which are not on its class path: each has a loader of its own. */
    bool split_isolated[MAX_SPLITS];
    /*
     * Google Play services' splits, for an app that hosts them (megler_run_config.gms_splits_dir): their paths as the app
     * sees them, beside GmsCore.apk (Native.gmsSplitPaths), which megler.MicroG adds to their resources.
     */
    int ngms_splits;
    char *gms_guest_splits[MAX_GMS_SPLITS];
    mg_thread *main;
    /*
     * The APKs by the framework's numbers: 0 the app's, 1 the platform's resources, 2 on the app's splits, after them the shared
     * libraries the framework adds while the app runs (Native.addApk: Android's WebView). The framework looks for a split's
     * files in the app's splits alone.
     */
    mg_zip apk[MAX_APKS];
    bool apk_open[MAX_APKS];
    char *apk_path[MAX_APKS];
    mg_lock lock;
    i32 events[MAX_EVENTS * 4];
    u64 event_ms[MAX_EVENTS];
    int nevents;
    volatile i32 stop, exited, ended;
    int end_status;
    char end_reason[1600];
    mg_jobj *clipboard;
#ifdef MG_WP81
    mg_jobj *camera_listing;
    u64 camera_listed_ns;
#endif
    mg_java_stats stats;
    /*
     * What the shell's keyboard has sent and the app has not taken yet, oldest first: "t<text>" typed text, "d" Backspace,
     * "e" Enter, "h" the keyboard was put away -- the letters megler.InputMethods reads. One EV_TEXT event is queued for
     * each, and each such event takes one, so that text and the keys that go as key events stay in the order they were sent.
     */
    char *text[MAX_TEXT];
    int ntext;
    /*
     * The phone's text messages and calls the app has not taken yet, oldest first (megler_sms_received, megler_call_logged):
     * "s<ms>\n<from>\n<text>" and "c<ms>\n<type>\n<seconds>\n<number>", as megler.Phone reads them. One EV_PHONE event each.
     */
    char *phone[MAX_PHONE];
    int nphone;
    /*
     * The answers of the phone's picker and camera the app has not taken yet (megler_pick_done): "<id>\n<status>\n" and the
     * name of each file followed by '\n', as Native.pickAnswer hands them to megler.Pickers. One EV_PICKED event each.
     */
    char *picked[MAX_PICKED];
    int npicked;
    /* The requests of folders asked of the shell (Native_pick), whose answer is a path, not a file's name: their ids, a ring. */
    unsigned folder_picks[MAX_PICKED];
    int nfolder_picks;
    volatile i32 keyboard_height;      /* pixels of the surface's bottom the keyboard covers */
    volatile i32 enter_newline;        /* the field the keyboard was last shown for takes Enter as a new line */
    /* The battery as the app was last told of it by a broadcast (at the start: as it was then), and the core's count of its changes at that time. */
    mg_battery battery;
    u32 battery_changes;
    /* The network as the app was last told of it (at the start: as it was then), and the core's count of its changes at that time. */
    mg_network network;
    u32 network_changes;
    /* The sound's output as the app was last told of it (at the start: as it was then), and the core's count of its changes then. */
    mg_audio_output audio_output;
    u32 audio_output_changes;
    /* Windows' volume as the app was last told of it (Native.mediaVolume at its start, then media_volume_news). */
    u32 media_volume_changes;
    /* The surface's change (mg_surface.seq) the app was last told of, by an EV_SURFACE event; and the orientation it last asked the shell for (-2: none yet). */
    u32 surface_seq;
    volatile i32 orientation;
    /* Android's Display size (Settings.Secure display_density_forced, megler.Screen): the density the app is told in place of
       the surface's, 0 for the surface's own (Native.setDensityDpi). */
    volatile i32 forced_dpi;
} J;

/* The density the app is told: Display size's, else the surface's (160 where it says none). */
static int told_dpi(const mg_surface *s)
{
    int forced = J.forced_dpi;
    return forced > 0 ? forced : s->density_dpi > 0 ? s->density_dpi : 160;
}

static i32 bits_of(float f)
{
    i32 v;
    memcpy(&v, &f, 4);
    return v;
}

static const char *text_of(mg_jobj *s)
{
    const char *t = mg_dvm_string_utf8(s);
    return t ? t : "";
}

/* ----------------------------------------------------------- megler.Native */

#define N(name) static void name(mg_jcall *c)

/* The phone's look (megler_set_theme): its accent colour, 0 for none, and whether it is dark. */
static volatile i32 g_theme_accent, g_theme_night;

/*
 * log(int priority, String tag, String msg): Android's priorities, 2 verbose to 7 assert, as logcat letters them. A line of
 * the layer's log holds 1 KB, and a message with a stack trace is longer: it goes in pieces, each cut at the end of one of its
 * lines, the first with the tag; at most 64. Cut at 1 KB, Yandex Maps' crash said its cause's class and half its message and
 * not one of its frames (package 507).
 */
N(Native_log)
{
    static const char letters[] = "??VDIWEF";
    int priority = c->args[0].i, level = priority >= 6 ? MG_LOG_ERROR : priority == 5 ? MG_LOG_WARN : MG_LOG_INFO, piece = 0;
    const char *tag = text_of(c->args[1].l), *msg = text_of(c->args[2].l);
    char letter = priority >= 2 && priority <= 7 ? letters[priority] : 'I';
    size_t len = strlen(msg), at = 0;
    do {
        size_t n = len - at;
        if (n > 900) {
            size_t cut = 900;
            while (cut > 0 && msg[at + cut] != '\n') cut--;
            n = cut ? cut : 900;
        }
        if (!piece) mg_log(level, "%c/%s: %.*s", letter, tag, (int)n, msg + at);
        else mg_log(level, "%.*s", (int)n, msg + at);
        at += n;
        if (at < len && msg[at] == '\n') at++;
    } while (at < len && ++piece < 64);
}

static mg_jobj *bytes_of(const u8 *data, size_t size)
{
    mg_jobj *a = mg_dvm_new_array("[B", (i32)size);
    if (a && size) memcpy(a->u.arr.data, data, size);
    return a;
}

/* A file of one of the APKs, whole; null when it is not there. */
/*
 * Files of the APKs read lately, kept inflated (at most KEPT_BYTES in all, each at most KEPT_ONE): a list inflates the
 * same row's layout and drawables for every row it shows, and each was found, read and inflated again -- AIDA64's page
 * of a dozen rows read 17,000 files. The Java side has a new array each time all the same.
 */
#define KEPT_FILES 256
#define KEPT_BYTES (4u << 20)
#define KEPT_ONE (256u << 10)
static struct { const mg_zip_entry *e; u8 *data; size_t size; u32 used; } g_kept_files[KEPT_FILES];
static size_t g_kept_bytes;
static u32 g_kept_clock;
static mg_lock g_kept_lock = MG_LOCK_INIT;

static mg_jobj *apk_file(int apk, const char *path)
{
    const mg_zip_entry *e;
    size_t size = 0;
    u8 *data;
    mg_jobj *a;
    int i, free_at = -1, oldest = 0;
    if (apk < 0 || apk >= MAX_APKS || !J.apk_open[apk]) return NULL;
    e = mg_zip_find(&J.apk[apk], path);
    if (!e) return NULL;
    mg_lock_acquire(&g_kept_lock);
    for (i = 0; i < KEPT_FILES; i++) {
        if (g_kept_files[i].e == e) {
            g_kept_files[i].used = ++g_kept_clock;
            a = bytes_of(g_kept_files[i].data, g_kept_files[i].size);
            mg_lock_release(&g_kept_lock);
            return a;
        }
    }
    mg_lock_release(&g_kept_lock);
    data = mg_zip_read(&J.apk[apk], e, 256u << 20, &size);
    if (!data) return NULL;
    a = bytes_of(data, size);
    if (size > KEPT_ONE) {
        free(data);
        return a;
    }
    mg_lock_acquire(&g_kept_lock);
    /* (The least lately used go until there is room: a slot and the bytes.) */
    for (;;) {
        free_at = -1;
        for (i = 0; i < KEPT_FILES; i++) {
            if (!g_kept_files[i].e) {
                if (free_at < 0) free_at = i;
            } else if (g_kept_files[i].used < g_kept_files[oldest].used || !g_kept_files[oldest].e) {
                oldest = i;
            }
        }
        if (free_at >= 0 && g_kept_bytes + size <= KEPT_BYTES) break;
        if (!g_kept_files[oldest].e) break;
        g_kept_bytes -= g_kept_files[oldest].size;
        free(g_kept_files[oldest].data);
        g_kept_files[oldest].e = NULL;
        g_kept_files[oldest].data = NULL;
    }
    if (free_at >= 0 && g_kept_bytes + size <= KEPT_BYTES) {
        g_kept_files[free_at].e = e;
        g_kept_files[free_at].data = data;
        g_kept_files[free_at].size = size;
        g_kept_files[free_at].used = ++g_kept_clock;
        g_kept_bytes += size;
        data = NULL;
    }
    mg_lock_release(&g_kept_lock);
    free(data);
    return a;
}

/*
 * A file of an APK as a descriptor and where in it the file starts, packed
 * as the framework unpacks it: descriptor << 40 | offset. Only a file that is
 * stored, not deflated, can be read that way; -1 otherwise.
 */
static i64 apk_fd(int apk, const char *path)
{
    const mg_zip_entry *e;
    u64 offset = 0;
    int fd;
    if (apk < 0 || apk >= MAX_APKS || !J.apk_open[apk]) return -1;
    e = mg_zip_find(&J.apk[apk], path);
    if (!e || !mg_zip_stored_at(&J.apk[apk], e, &offset)) return -1;
    fd = mg_fd_open_host(J.apk_path[apk], MG_O_READ);
    if (fd < 0) return -1;
    return ((i64)fd << 40) | (i64)offset;
}

static i64 apk_length(int apk, const char *path)
{
    const mg_zip_entry *e = apk >= 0 && apk < MAX_APKS && J.apk_open[apk] ? mg_zip_find(&J.apk[apk], path) : NULL;
    return e ? (i64)e->usize : -1;
}

/*
 * The APK's entry an asset path names: "x" is assets/x. A path that begins with "/" is from the APK's root instead: the
 * framework's AssetManager.openNonAsset and openNonAssetFd pass "/" and the path (SoLoader reads lib/<abi>/ so;
 * Chromium's ApkAssets opens "assets/icudtl.dat" so). Those were looked for under assets/ -- assets/lib/...,
 * assets/assets/icudtl.dat -- and never found.
 */
static char *asset_name(mg_jobj *path)
{
    const char *p = text_of(path);
    if (*p == '/') {
        while (*p == '/') p++;
        return mg_strdup(p);
    }
    return mg_sprintf("assets/%s", p);
}

/*
 * Which of the app's APKs has an entry: the base, else the first split that has it. An app in several APKs has assets in
 * its splits too -- an asset pack is a split of assets alone -- and AssetManager finds them there as it finds the base's,
 * as on Android, whose AssetManager has every split of the app among its APKs. (Android looks in the last added first;
 * a name in two of the app's APKs is no app's intent, and the base's is taken.) -1 when none has it.
 */
static int app_apk_with(const char *name)
{
    int i;
    if (J.apk_open[0] && mg_zip_find(&J.apk[0], name)) return 0;
    for (i = 0; i < J.nsplits; i++)
        if (J.apk_open[FIRST_SPLIT_APK + i] && mg_zip_find(&J.apk[FIRST_SPLIT_APK + i], name)) return FIRST_SPLIT_APK + i;
    return -1;
}

N(Native_readAsset)
{
    char *name = asset_name(c->args[0].l);
    c->ret.l = apk_file(app_apk_with(name), name);
    free(name);
}

N(Native_assetFd)
{
    char *name = asset_name(c->args[0].l);
    c->ret.j = apk_fd(app_apk_with(name), name);
    free(name);
}

/*
 * (String name) -> long[] { descriptor of the APK, where the entry's deflated bytes begin, how many }: an asset the APK
 * deflates, which AssetManager.open inflates as it is read (InflatedAssetStream) rather than whole into a byte[] -- WhatsApp
 * opened five of 20 MB as it started, and the arrays stayed, held through stale words of stacks. null for any other.
 */
N(Native_assetDeflated)
{
    char *name = asset_name(c->args[0].l);
    int apk = app_apk_with(name);
    const mg_zip_entry *e = apk >= 0 && apk < MAX_APKS && J.apk_open[apk] ? mg_zip_find(&J.apk[apk], name) : NULL;
    u64 at = 0;
    c->ret.l = NULL;
    if (e && e->method == 8 && mg_zip_data_at(&J.apk[apk], e, &at)) {
        int fd = mg_fd_open_host(J.apk_path[apk], MG_O_READ);
        mg_jobj *a = fd >= 0 ? mg_dvm_new_array("[J", 3) : NULL;
        if (a) {
            i64 *v = (i64 *)a->u.arr.data;
            v[0] = fd;
            v[1] = (i64)at;
            v[2] = (i64)e->csize;
            c->ret.l = a;
        } else if (fd >= 0) {
            mg_fd_close(fd);
        }
    }
    free(name);
}

N(Native_assetLength)
{
    char *name = asset_name(c->args[0].l);
    c->ret.j = apk_length(app_apk_with(name), name);
    free(name);
}

typedef struct asset_list {
    const char *dir;                   /* "assets/sub/" */
    size_t dir_len;
    char **names;
    int n, cap;
} asset_list;

/* An entry under the folder: its own name if it is a file there, the name of the folder it is in if it lies deeper; each once. */
static void list_one(const mg_zip_entry *e, void *user)
{
    asset_list *l = (asset_list *)user;
    const char *rest = e->name + l->dir_len, *slash = strchr(rest, '/');
    size_t len = slash ? (size_t)(slash - rest) : strlen(rest);
    int i;
    if (!len) return;
    for (i = 0; i < l->n; i++)
        if (strlen(l->names[i]) == len && !memcmp(l->names[i], rest, len)) return;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 32;
        l->names = (char **)mg_realloc(l->names, sizeof(char *) * (size_t)l->cap);
    }
    l->names[l->n] = (char *)mg_alloc(len + 1);
    memcpy(l->names[l->n], rest, len);
    l->names[l->n++][len] = 0;
}

/* megler.Native.dnsServers: the phone's name servers (mg_net_dns_servers), for LinkProperties.getDnsServers. */
N(Native_dnsServers)
{
    char servers[8][48];
    int n = mg_net_dns_servers(servers, 8), i;
    mg_jobj *a = mg_dvm_new_array("[Ljava/lang/String;", n);
    for (i = 0; a && i < n; i++) a->u.oarr.v[i] = mg_dvm_new_string(servers[i]);
    c->ret.l = a;
}

N(Native_listAssets)
{
    asset_list l;
    char *dir = asset_name(c->args[0].l), *prefix;
    size_t n = strlen(dir);
    mg_jobj *a;
    int i;
    while (n && dir[n - 1] == '/') dir[--n] = 0;
    prefix = mg_sprintf("%s/", dir);
    memset(&l, 0, sizeof(l));
    l.dir = prefix;
    l.dir_len = strlen(prefix);
    /* The base's, then what the splits have besides, each name once (list_one sees to that). */
    if (J.apk_open[0]) mg_zip_each(&J.apk[0], prefix, list_one, &l);
    for (i = 0; i < J.nsplits; i++)
        if (J.apk_open[FIRST_SPLIT_APK + i]) mg_zip_each(&J.apk[FIRST_SPLIT_APK + i], prefix, list_one, &l);
    a = mg_dvm_new_array("[Ljava/lang/String;", l.n);
    for (i = 0; i < l.n; i++) {
        if (a) a->u.oarr.v[i] = mg_dvm_new_string(l.names[i]);
        free(l.names[i]);
    }
    free(l.names);
    free(prefix);
    free(dir);
    c->ret.l = a;
}

N(Native_readApkFile) { c->ret.l = apk_file(c->args[0].i, text_of(c->args[1].l)); }

/*
 * A file of an APK that is stored, not deflated, viewed where it lies in the APK -- read only, never copied -- as a direct
 * java.nio.ByteBuffer; NULL for one that is deflated, empty, or cannot be viewed (the caller reads it then). An app built
 * for Android 11 or later stores its resources.arsc, and Spotify's is 49.8 MB: read into a byte[], it was a fifth of the
 * heap on a Lumia 650, memory the phone did not have to spare, and the collector ran every second or two to keep the rest
 * within what was free (package 664). The view is kept for the process's life: Resources keeps its tables.
 */
/* (Their addresses, in KB: the memory census's views by kind. Never given back.) */
static volatile i32 g_apk_viewed_kb;

static mg_jobj *apk_view(int apk, const char *path)
{
    const mg_zip_entry *e;
    u64 offset = 0;
    mg_file *f;
    void *base = NULL;
    size_t mapped = 0;
    const u8 *b = NULL;
    int err = 0;
    if (apk < 0 || apk >= MAX_APKS || !J.apk_open[apk]) return NULL;
    e = mg_zip_find(&J.apk[apk], path);
    if (!e || !e->usize || e->usize > 0x7FFFFFFFu || !mg_zip_stored_at(&J.apk[apk], e, &offset)) return NULL;
    f = mg_file_open(J.apk_path[apk], MG_O_READ, &err);
    if (!f) return NULL;
    b = (const u8 *)mg_file_read_view(f, offset, (size_t)e->usize, &base, &mapped);
    mg_file_close(f);
    if (!b) {
        mg_warn("java: %s of %s could not be viewed where it is (error %d): it is read instead", path, J.apk_path[apk], err);
        return NULL;
    }
    mg_atomic_add(&g_apk_viewed_kb, (i32)(MG_ALIGN_UP(mapped, (size_t)65536) >> 10));
    mg_info("java: %s of %s viewed where it is in the APK, %.1f MB, not read into the heap", path, J.apk_path[apk], (double)e->usize / 1048576.0);
    return mg_jni_new_direct_buffer((void *)b, (i64)e->usize);
}

N(Native_mapApkFile) { c->ret.l = apk_view(c->args[0].i, text_of(c->args[1].l)); }

/*
 * readApkResourceTable(apk, languages): the APK's resources.arsc, cut down to the resources of no language and of
 * `languages` (mg_arsc_keep_languages), or whole where nothing goes or it cannot be cut; null when there is none. For
 * another package's resources in the app (Google Play services' 84 MB table, of which the phone's language and English
 * are a tenth: apk/mg_arsc.h says why).
 */
N(Native_readApkResourceTable)
{
    int apk = c->args[0].i, n = 0, i;
    mg_jobj *list = c->args[1].l;
    char names[8][8], joined[80];
    const char *langs[8], *file;
    const mg_zip_entry *e;
    size_t size = 0, cut_size = 0;
    u8 *data, *cut;
    char *kept = NULL;
    c->ret.l = NULL;
    if (apk < 0 || apk >= MAX_APKS || !J.apk_open[apk]) return;
    e = mg_zip_find(&J.apk[apk], "resources.arsc");
    if (!e) return;
    joined[0] = 0;
    for (i = 0; list && i < (int)list->u.oarr.len && n < 8; i++)
        if (list->u.oarr.v[i]) {
            const char *l = text_of(list->u.oarr.v[i]);
            size_t at = strlen(joined);
            if (!*l || strspn(l, "abcdefghijklmnopqrstuvwxyz") != strlen(l)) continue;
            mg_strlcpy(names[n], l, sizeof(names[n]));
            langs[n] = names[n];
            snprintf(joined + at, sizeof(joined) - at, "-%s", names[n]);
            n++;
        }
    file = strrchr(J.apk_path[apk], '/');
    if (!file) file = strrchr(J.apk_path[apk], '\\');
    file = file ? file + 1 : J.apk_path[apk];
    /*
     * The table cut down is kept beside the APK, named for the table's CRC-32 and the languages, and read from there the next
     * time, by every app: Google Play services' 84 MB were read and cut at every app's start (0.7 s on the phone), for the
     * same 9 MB each time. The APK is in the services' shared folder, which all of Megler's packages can write to.
     */
    if (e->usize >= (1u << 20) && n) {
        size_t have = 0;
        u8 *bytes;
        kept = mg_sprintf("%s.%08x%s.arsc", J.apk_path[apk], (unsigned)e->crc, joined);
        bytes = mg_file_read_all(kept, &have);
        if (bytes && have >= 12 && bytes[0] == 2 && bytes[1] == 0) {
            c->ret.l = bytes_of(bytes, have);
            mg_info("java: %s's resource table: %u KB with the languages the app has (%s), as cut before", file, (unsigned)(have >> 10), joined + 1);
            free(bytes);
            free(kept);
            return;
        }
        free(bytes);
    }
    if (!(data = mg_zip_read(&J.apk[apk], e, 256u << 20, &size))) {
        free(kept);
        return;
    }
    cut = size >= (1u << 20) && n ? mg_arsc_keep_languages(data, size, langs, n, &cut_size) : NULL;
    if (cut) {
        mg_info("java: %s's resource table: %u KB, %u KB with the languages the app has (%s)", file, (unsigned)(size >> 10), (unsigned)(cut_size >> 10),
                joined + 1);
        c->ret.l = bytes_of(cut, cut_size);
        if (kept) {
            /* Written aside and renamed: another app may read it meanwhile, or write it too. */
            char *part = mg_sprintf("%s.%u.part", kept, (unsigned)mg_thread_self_id());
            int err = 0;
            if (!mg_file_write_all(part, cut, cut_size) || !mg_path_rename(part, kept, &err)) mg_path_remove(part, &err);
            free(part);
        }
        free(cut);
    } else {
        c->ret.l = bytes_of(data, size);
    }
    free(data);
    free(kept);
}

#define FIRST_LIBRARY_APK (FIRST_SPLIT_APK + MAX_SPLITS)

static void open_apk(int index, const char *host_path);

/*
 * addApk(String path): a shared library's APK, which the framework's AssetManager adds to the app's resources and files
 * (addAssetPathAsSharedLibrary; the WebView's, /system/app/webview/webview.apk). The path is the app's, as Android names it;
 * the APK is opened as one more of the numbered APKs above, from FIRST_LIBRARY_APK on, and its number is the answer: the same number for a
 * path already open, -1 when it cannot be opened or there is no room.
 */
N(Native_addApk)
{
    const char *path = text_of(c->args[0].l);
    char *host = path[0] ? mg_fs_host_path(path) : NULL;
    int i, free_at = -1;
    c->ret.i = -1;
    if (!host) return;
    mg_lock_acquire(&J.lock);
    for (i = FIRST_LIBRARY_APK; i < MAX_APKS; i++) {
        if (J.apk_open[i] && !strcmp(J.apk_path[i], host)) {
            c->ret.i = i;
            break;
        }
        if (!J.apk_open[i] && free_at < 0) free_at = i;
    }
    if (c->ret.i < 0 && free_at >= 0) {
        open_apk(free_at, host);
        if (J.apk_open[free_at]) {
            c->ret.i = free_at;
            mg_info("java: %s is APK %d of the app's resources and files", path, free_at);
        }
    } else if (c->ret.i < 0) {
        mg_warn("java: %s cannot be added: all %d places for more APKs are taken", path, MAX_APKS - FIRST_LIBRARY_APK);
    }
    mg_lock_release(&J.lock);
    free(host);
}

/* listApkFiles(int apk, String prefix): what lies under the prefix ("assets/x/") in that APK, each name once (as listAssets). */
N(Native_listApkFiles)
{
    asset_list l;
    int apk = c->args[0].i, i;
    mg_jobj *a;
    memset(&l, 0, sizeof(l));
    l.dir = text_of(c->args[1].l);
    l.dir_len = strlen(l.dir);
    if (apk >= 0 && apk < MAX_APKS && J.apk_open[apk]) mg_zip_each(&J.apk[apk], l.dir, list_one, &l);
    a = mg_dvm_new_array("[Ljava/lang/String;", l.n);
    for (i = 0; i < l.n; i++) {
        if (a) a->u.oarr.v[i] = mg_dvm_new_string(l.names[i]);
        free(l.names[i]);
    }
    free(l.names);
    c->ret.l = a;
}
N(Native_apkFileFd) { c->ret.j = apk_fd(c->args[0].i, text_of(c->args[1].l)); }
N(Native_apkFileLength) { c->ret.j = apk_length(c->args[0].i, text_of(c->args[1].l)); }

/*
 * The APK as the app's own code names it: under /data/app/<package>-1, where Android installs an app, and readable there
 * (the folder the file is in on the host is mounted at that place), so that the class loader the framework makes over
 * it finds the APK's resources, and code that opens its own APK as a zip file can.
 */
N(Native_apkPath) { c->ret.l = mg_dvm_new_string(J.guest_apk); }

/* appLibraryPaths(): the app's shared libraries for its class loader ahead of its APK, under ART (artvm/mg_artvm.c); null under
   Megler's runtime, which has them in its one namespace. */
N(Native_appLibraryPaths)
{
    const char *libs = mg_artvm_routed() ? mg_artvm_app_libraries() : NULL;
    c->ret.l = libs ? mg_dvm_new_string(libs) : NULL;
}

N(Native_art) { c->ret.z = mg_artvm_routed(); }

/* setAppClassLoader(loader): the PathClassLoader the framework made for the app; the app's classes name it as theirs from now on. */
N(Native_setAppClassLoader) { mg_dvm_set_app_loader(c->args[0].l); }

/*
 * The splits as the app's own code names them, beside the base where Android installs them:
 * /data/app/<package>-1/split_<name>.apk (mount_apk). The framework makes ApplicationInfo.splitNames and splitSourceDirs
 * of these, and the app's class loader's path.
 */
N(Native_splitPaths)
{
    mg_jobj *a = mg_dvm_new_array("[Ljava/lang/String;", J.nsplits);
    int i;
    for (i = 0; a && i < J.nsplits; i++) a->u.oarr.v[i] = mg_dvm_new_string(J.guest_splits[i]);
    c->ret.l = a;
}

/*
 * Google Play services' splits as the app sees them, /system/priv-app/GmsCore/split_<name>.apk (mount_gms_splits), sorted by
 * name; none where they came in one APK. megler.MicroG adds them to their resources and names them in their ApplicationInfo.
 */
N(Native_gmsSplitPaths)
{
    mg_jobj *a = mg_dvm_new_array("[Ljava/lang/String;", J.ngms_splits);
    int i;
    for (i = 0; a && i < J.ngms_splits; i++) a->u.oarr.v[i] = mg_dvm_new_string(J.gms_guest_splits[i]);
    c->ret.l = a;
}

/*
 * Looper.prepare() and every turn of a message loop: the thread's native
 * looper, for native code that watches descriptors on its UI thread
 * (ALooper_forThread, ALooper_addFd). See ndk/mg_ndk.h. nativeLooperPoll
 * answers whether there is one, which is what makes an idle loop of a thread
 * other than the main one come round every 8 ms instead of sleeping.
 */
N(Native_looperPrepare) { (void)c; mg_looper_java_thread(); }
N(Native_looperPoll) { c->ret.z = mg_looper_poll_thread(); }
N(Native_nothing) { (void)c; }
N(Native_dataDir) { c->ret.l = mg_dvm_new_string(mg_fs_internal_dir()); }
N(Native_externalDir) { c->ret.l = mg_dvm_new_string(mg_fs_external_dir()); }
N(Native_packageName) { c->ret.l = mg_dvm_new_string(J.package); }
/* setProcessName(name): the Android process the app runs as, megler.Processes.own -- its first activity's -- which /proc/self's
   cmdline and status then say (mg_fs_set_process). */
N(Native_setProcessName)
{
    mg_fs_set_process(text_of(c->args[0].l));
    mg_info("java: the app runs as the process %s", text_of(c->args[0].l));
}
/*
 * processScope(scope, pid): one of the app's other processes (megler.Processes) has the class scope `scope`, whose native code
 * is the linker's scope of that number: getpid there answers `pid`, and exit and _exit there end that process alone
 * (mg_bionic_set_process); pid 0 forgets it. Such an end is told to megler.Processes.exited (process_exited).
 */
N(Native_processScope) { mg_bionic_set_process(mg_dvm_library_scope(c->args[0].i), c->args[1].i); }
/* processEnded(scope): that process has ended (megler.Processes.end); what it held goes back (mg_bionic_end_process). */
N(Native_processEnded) { mg_bionic_end_process(mg_dvm_library_scope(c->args[0].i)); }
/* fdProcess(fd, scope): the descriptor is that process's own from now on (mg_fd_set_process); scope 0, the app's. */
N(Native_fdProcess) { mg_fd_set_process(c->args[0].i, c->args[1].i > 0 ? mg_dvm_library_scope(c->args[1].i) : 0); }
/*
 * The code of one of the app's other processes called exit or _exit (mg_bionic.h, mg_process_exit_hook), on the thread that
 * called it, which never returns: megler.Processes.exited(scope, status) reports the process's death to those who had bound
 * its services, as Android does when such a process dies. A thread of the process's own native code is made one of the
 * runtime's to tell it (Chrome's renderer _exits on its IO thread when the browser lets it go).
 */
static void process_exited(int ld_scope, int status)
{
    mg_jvalue args[2];
    mg_gthread_self();
    mg_dvm_self();
    mg_dvm_thread_attach("process exit", NULL, true);
    args[0].j = 0;
    args[0].i = ld_scope;
    args[1].j = 0;
    args[1].i = status;
    if (!mg_dvm_call_static("megler/Processes", "exited", "(II)V", args, NULL)) {
        mg_warn("java: the end of the process of scope %d was not reported: %s", ld_scope,
                mg_dvm_pending() ? mg_dvm_class_name(mg_dvm_pending()) : "megler.Processes.exited did not run");
        mg_dvm_clear_pending();
    }
}
/* Whether the app is one of the platform's own (its manifest's sharedUserId is android.uid.system: Android's Settings), which
   counts on the platform's services being there (android.os.ServiceManager). */
N(Native_platformApp) { c->ret.z = J.platform_app; }
N(Native_adbSettingsChanged) { (void)c; mg_adbd_setting_changed(); }
/* Android's Settings revokes USB debugging's authorizations: an app of the platform's own alone (the framework asks for it so). */
N(Native_adbClearKeys)
{
    (void)c;
    if (J.platform_app) mg_adbd_clear_keys();
    else mg_warn("java: an app not of the platform's own asked to forget adb's keys: refused");
}
/* The package name the hosted Google Play services go by (megler_run_config.gms_package): a microG of another name, MicroG RE's. */
static const char *gms_package(void) { return J.config->gms_package ? J.config->gms_package : "com.google.android.gms"; }
N(Native_gmsPackage) { c->ret.l = mg_dvm_new_string(gms_package()); }
/*
 * The screen as it is now (mg_run_surface: megler_run_config's until megler_set_surface says otherwise), for DisplayMetrics,
 * Configuration, Display and the windows' layout; the framework asks again when an EV_SURFACE event says it changed.
 */
N(Native_screenWidth)
{
    mg_surface s;
    mg_run_surface(&s);
    c->ret.i = s.width;
}
N(Native_screenHeight)
{
    mg_surface s;
    mg_run_surface(&s);
    c->ret.i = s.height;
}
N(Native_density)
{
    mg_surface s;
    mg_run_surface(&s);
    c->ret.f = (float)told_dpi(&s) / 160.0f;
}
/* screenDpi(): the surface's own density, whatever Display size says (DisplayMetrics.DENSITY_DEVICE_STABLE, Display size's sizes). */
N(Native_screenDpi)
{
    mg_surface s;
    mg_run_surface(&s);
    c->ret.i = s.density_dpi > 0 ? s.density_dpi : 160;
}
/* setDensityDpi(dpi): Display size's density from now on, 0 for the surface's own (megler.Screen); native code's AConfiguration too. */
N(Native_setDensityDpi)
{
    mg_surface s;
    J.forced_dpi = c->args[0].i > 0 ? c->args[0].i : 0;
    mg_run_surface(&s);
    mg_configuration_set(s.width, s.height, told_dpi(&s));
}
/* displayRotation(): Display.getRotation's Surface.ROTATION_0 to _270, which way up the surface is drawn. */
N(Native_displayRotation)
{
    mg_surface s;
    mg_run_surface(&s);
    c->ret.i = s.rotation & 3;
}
N(Native_uptimeNanos) { c->ret.j = (i64)mg_time_monotonic_ns(); }
/* flag(name): a switch for trying something on the phone (mg_flag): a file of that name in the data folder's flags. */
N(Native_flag) { c->ret.z = mg_flag_kept(text_of(c->args[0].l)); }
N(Native_systemProperty)
{
    const char *name = c->args[0].l ? text_of(c->args[0].l) : NULL;
    const char *value = name ? mg_sysprop(name) : NULL;
    c->ret.l = value ? mg_dvm_new_string(value) : NULL;
}
N(Native_setSystemProperty)
{
    if (!c->args[0].l || !c->args[1].l) {
        mg_dvm_throw("java/lang/NullPointerException", "system property");
        return;
    }
    mg_sysprop_set(text_of(c->args[0].l), text_of(c->args[1].l));
}

/*
 * listFolder(String path): a folder of the app's storage listed with each entry's kind, size and time, for the media
 * provider (megler.MediaProvider), in one string: "d" or "f", the size in bytes, "/", the time of its last change in
 * milliseconds since 1970, "/", its id (0 where the host does not say one), "/", its name, "/" -- one after another, the
 * folder itself first as "." (mg_path_list_stat). A name never has a '/' in it. Null when the folder cannot be listed.
 * One listing, where File.listFiles() and each entry's length() and lastModified() asked of every file in the phone's own
 * folders were two calls to Windows' broker a file.
 */
typedef struct folder_text {
    char *text;
    size_t len, cap;
} folder_text;

static MG_HOSTCB void folder_entry(const char *name, const mg_stat *st, void *user)
{
    folder_text *t = (folder_text *)user;
    char head[96];
    size_t n = strlen(name), h;
    if (!n || strchr(name, '/')) return;
    h = (size_t)snprintf(head, sizeof(head), "%c%llu/%lld/%llu/", st->is_dir ? 'd' : 'f', (unsigned long long)st->size,
                         (long long)(st->mtime_ns / 1000000), (unsigned long long)st->id);
    if (h >= sizeof(head)) return;
    if (t->len + h + n + 2 > t->cap) {
        size_t cap = (t->len + h + n + 2) * 2 + 4096;
        char *grown = (char *)realloc(t->text, cap);
        if (!grown) return;
        t->text = grown;
        t->cap = cap;
    }
    memcpy(t->text + t->len, head, h);
    memcpy(t->text + t->len + h, name, n);
    t->len += h + n;
    t->text[t->len++] = '/';
    t->text[t->len] = 0;
}

N(Native_listFolder)
{
    const char *dir = c->args[0].l ? text_of(c->args[0].l) : NULL;
    char *host = dir ? mg_fs_host_path(dir) : NULL;
    folder_text t;
    int err = 0;
    memset(&t, 0, sizeof(t));
#ifdef MG_WP81
    /* MediaStore visits DCIM before Pictures. Hand the same immutable
       metadata to the alias once, avoiding a second broker call per photo.
       Never reuse the listing for a local directory or the next scan. */
    const bool roll = host && !strcmp(host, MG_FOREIGN_PREFIX "0/Camera Roll");
    const bool camera = roll && !strcmp(dir, "/storage/emulated/0/DCIM/Camera");
    const bool alias = roll && !strcmp(dir, "/storage/emulated/0/Pictures/Camera Roll");
    c->ret.l = NULL;
    mg_lock_acquire(&J.lock);
    if (J.camera_listing) {
        if (camera || !strcmp(dir, "/storage/emulated/0") || mg_time_monotonic_ns() - J.camera_listed_ns > 2000000000ULL)
            J.camera_listing = NULL;
        if (alias) {
            c->ret.l = J.camera_listing;
            J.camera_listing = NULL;
        }
    }
    mg_lock_release(&J.lock);
    if (c->ret.l) {
        free(host);
        return;
    }
#endif
    if (host && mg_path_list_stat(host, folder_entry, &t, &err)) {
#ifdef MG_WP81
        /* This fast MediaStore listing bypasses the mount-aware readdir. */
        if (!strcmp(dir, "/storage/emulated/0/DCIM")) {
            char *camera = mg_fs_host_path("/storage/emulated/0/DCIM/Camera");
            mg_stat st;
            if (camera && mg_path_is_foreign(camera) && mg_path_stat(camera, &st, NULL) && st.is_dir)
                folder_entry("Camera", &st, &t);
            free(camera);
        }
#endif
        c->ret.l = mg_dvm_new_string(t.text ? t.text : "");
#ifdef MG_WP81
        if (camera && t.len <= 128 * 1024) {
            mg_lock_acquire(&J.lock);
            J.camera_listing = c->ret.l;
            J.camera_listed_ns = mg_time_monotonic_ns();
            mg_lock_release(&J.lock);
        }
#endif
    }
    free(t.text);
    free(host);
}

/*
 * storageThumbnail(String path, int size, int mode): Windows' own picture of a file in one of the phone's folders, from
 * the shell (megler_storage_host.thumbnail, mg_run_storage_thumbnail): the bytes of an image file, or null -- a file in no
 * link, a shell that makes none, none to be had, or none within eight seconds. For megler.MediaProvider's thumbnails: a
 * video's frame, which nothing else here gives, and a photo out of Windows' cache, sooner than it is decoded.
 */
N(Native_storageThumbnail)
{
    char *host = c->args[0].l ? mg_fs_host_path(text_of(c->args[0].l)) : NULL;
    void *data = NULL;
    size_t len = 0;
    int status = 0;
    if (host && mg_run_storage_thumbnail(host, c->args[1].i, c->args[2].i, 8000, &data, &len, &status) && len <= 0x7fffffff)
        c->ret.l = bytes_of((const u8 *)data, len);
    free(data);
    free(host);
}
/* askClearData(): this app's data cleared when it next starts (megler_ask_clear_data), for Android's app info screen. */
N(Native_askClearData) { c->ret.z = megler_ask_clear_data(J.package); }
/* askClearCache(): this app's cache cleared when it next starts (megler_ask_clear_cache), for Android's app info screen. */
N(Native_askClearCache) { c->ret.z = megler_ask_clear_cache(J.package); }
static void Native_frameMark(mg_jcall *c);
static void Native_mainStarted(mg_jcall *c);
static void Native_heapBound(mg_jcall *c);
static void Native_heapLimitMb(mg_jcall *c);
static void Native_startStep(mg_jcall *c);
#ifdef MG_WP81
static void phone_cache_issuers(mg_jcall *c);
#endif
static void Native_mainWaitsForMe(mg_jcall *c);
static void Native_mainStands(mg_jcall *c);
static void Native_presentRect(mg_jcall *c);
static void Native_checkPartial(mg_jcall *c);

/*
 * The battery has been set to something else since the app was last told (mg_battery_set, from any thread; this is the
 * app's main thread). Android broadcasts ACTION_BATTERY_CHANGED to whoever is registered for it, and before that
 * ACTION_POWER_CONNECTED or ACTION_POWER_DISCONNECTED when it went between running on its battery and not; the
 * framework's megler.Broadcasts sends them (the overlay's batteryChanged). What is compared is what the app was told last
 * with what is there now, so a battery that changed and changed back between two looks is no news, and nothing is sent
 * more often than the charge, the status or the plug changes.
 */
static void battery_news(void)
{
    mg_battery now;
    mg_jvalue power;
    J.battery_changes = mg_battery_changes();
    mg_battery_read(&now);
    if (now.level == J.battery.level && now.scale == J.battery.scale && now.status == J.battery.status && now.plugged == J.battery.plugged) return;
    power.j = 0;
    power.i = (now.plugged != 0) == (J.battery.plugged != 0) ? 0 : now.plugged ? 1 : 2;
    J.battery = now;
    if (!mg_dvm_call_static("megler/Broadcasts", "batteryChanged", "(I)V", &power, NULL)) {
        mg_note_once("java: the battery changed and the app was not told: %s", mg_dvm_pending() ? mg_dvm_class_name(mg_dvm_pending()) : "megler.Broadcasts.batteryChanged did not run");
        mg_dvm_clear_pending();
    }
}

/*
 * The network has become another since the app was last told (mg_network_set, from any thread; this is the app's main
 * thread). The framework's megler.Connectivity tells the app as Android does: its NetworkCallbacks, each on its own thread,
 * and CONNECTIVITY_ACTION. It is given the network the app was told of last, in the order megler.Native.network gives it:
 * what each callback was told it keeps itself, but the broadcast says what changed.
 */
static void network_news(void)
{
    mg_network now;
    mg_jvalue before;
    mg_jobj *a = mg_dvm_new_array("[I", 5);
    J.network_changes = mg_network_changes();
    mg_network_read(&now);
    if (!a) return;
    ((i32 *)a->u.arr.data)[0] = J.network.access;
    ((i32 *)a->u.arr.data)[1] = J.network.transport;
    ((i32 *)a->u.arr.data)[2] = J.network.metered ? 1 : 0;
    ((i32 *)a->u.arr.data)[3] = J.network.roaming ? 1 : 0;
    ((i32 *)a->u.arr.data)[4] = J.network.net_id;
    J.network = now;
    before.j = 0;
    before.l = a;
    if (!mg_dvm_call_static("megler/Connectivity", "changed", "([I)V", &before, NULL)) {
        mg_note_once("java: the network changed and the app was not told: %s", mg_dvm_pending() ? mg_dvm_class_name(mg_dvm_pending()) : "megler.Connectivity.changed did not run");
        mg_dvm_clear_pending();
    }
}

/*
 * The sound's output has become another since the app was last told (mg_audio_output_set, from the shell's thread; this is
 * the app's main thread): headphones plugged in or pulled out, a Bluetooth device connected or gone. The framework's
 * megler.AudioOutput tells the app as Android's audio service does -- ACTION_AUDIO_BECOMING_NOISY as an output of the
 * listener's own goes, ACTION_HEADSET_PLUG, each AudioDeviceCallback -- and is given the output the app knew before, its
 * type, id and name, to say what went.
 */
static void audio_output_news(void)
{
    mg_jvalue args[3];
    J.audio_output_changes = mg_audio_output_changes();
    args[0].j = args[1].j = args[2].j = 0;
    args[0].i = J.audio_output.type;
    args[1].i = J.audio_output.id;
    args[2].l = mg_dvm_new_string(J.audio_output.name);
    mg_audio_output_read(&J.audio_output);
    if (!mg_dvm_call_static("megler/AudioOutput", "changed", "(IILjava/lang/String;)V", args, NULL)) {
        mg_note_once("java: the sound's output changed and the app was not told: %s",
                     mg_dvm_pending() ? mg_dvm_class_name(mg_dvm_pending()) : "megler.AudioOutput.changed did not run");
        mg_dvm_clear_pending();
    }
}

/*
 * Windows' volume has changed since the app was last told (megler_set_media_volume, from a thread of the shell's; this is the
 * app's main thread): the phone's volume keys, Windows' own slider, or another app that set it. android.media.AudioManager
 * reads it again (Native.mediaVolume) and tells the app as Android's audio service does: VOLUME_CHANGED_ACTION for each media
 * stream whose volume moved, its media sessions' controllers.
 */
static void media_volume_news(void)
{
    J.media_volume_changes = mg_media_volume_changes();
    if (!mg_dvm_call_static("android/media/AudioManager", "meglerWindowsVolume", "()V", NULL, NULL)) {
        mg_note_once("java: Windows' volume changed and the app was not told: %s",
                     mg_dvm_pending() ? mg_dvm_class_name(mg_dvm_pending()) : "AudioManager.meglerWindowsVolume did not run");
        mg_dvm_clear_pending();
    }
}

/*
 * An activity another app asked for (megler_start_activity, from the shell's thread): kept until the main loop next asks
 * for input, which hands it to megler.AppRunner.startRequested on the app's main thread. The latest ask wins.
 */
static char g_requested_activity[200];
static volatile i32 g_activity_requested;
static mg_lock g_requested_lock = MG_LOCK_INIT;

void mg_java_start_activity(const char *activity_class)
{
    if (!activity_class || !activity_class[0]) return;
    mg_lock_acquire(&g_requested_lock);
    mg_strlcpy(g_requested_activity, activity_class, sizeof(g_requested_activity));
    mg_lock_release(&g_requested_lock);
    mg_atomic_xchg(&g_activity_requested, 1);
    mg_info("java: another app asks for the activity %s", activity_class);
}

static void requested_activity(void)
{
    char name[200];
    mg_jvalue arg;
    if (!g_activity_requested || mg_atomic_cas(&g_activity_requested, 1, 0) != 1) return;
    mg_lock_acquire(&g_requested_lock);
    mg_strlcpy(name, g_requested_activity, sizeof(name));
    mg_lock_release(&g_requested_lock);
    arg.j = 0;
    arg.l = mg_dvm_new_string(name);
    if (!mg_dvm_call_static("megler/AppRunner", "startRequested", "(Ljava/lang/String;)V", &arg, NULL)) {
        mg_warn("java: the activity %s another app asked for was not started: %s", name,
                mg_dvm_pending() ? mg_dvm_class_name(mg_dvm_pending()) : "megler.AppRunner.startRequested did not run");
        mg_dvm_clear_pending();
    }
}

static void push_event(int phase, int id, i32 x, i32 y);

/*
 * The surface changed since the app was last told (megler_set_surface, from any thread): an EV_SURFACE event after what is
 * queued, which megler.AppRunner hands to megler.Screen -- the configuration change, the windows laid out again -- and the
 * NDK's AConfiguration of the app's native code made the new size's. Looked for at every poll, as the battery is, so that a
 * change said while the app was still starting is not lost: the framework reads the size itself as it starts.
 */
static void surface_news(void)
{
    mg_surface s;
    mg_run_surface(&s);
    if (s.seq == J.surface_seq) return;
    J.surface_seq = s.seq;
    mg_configuration_set(s.width, s.height, told_dpi(&s));
    push_event(EV_SURFACE, (int)s.seq, 0, 0);
}

/*
 * pollInput(): what has happened since the last call, as int[1 + 6n] --
 * n, then (phase, id, x bits, y bits) for each, then each timestamp as two words. Called by the main
 * loop between messages, so this is also where a stop asked from outside
 * reaches the app: every activity is finished, on the thread they live on.
 * And where news of the battery, the network and the surface does.
 */
N(Native_pollInput)
{
    mg_jobj *a = NULL;
    int n;
    if (J.stop == 1 && mg_atomic_cas(&J.stop, 1, 2) == 1) {
        mg_dvm_call_static("megler/AppRunner", "finishAll", "()V", NULL, NULL);
        if (mg_dvm_pending()) return;
    }
    if (mg_battery_changes() != J.battery_changes) battery_news();
    if (mg_network_changes() != J.network_changes) network_news();
    if (mg_audio_output_changes() != J.audio_output_changes) audio_output_news();
    if (mg_media_volume_changes() != J.media_volume_changes) media_volume_news();
    surface_news();
    requested_activity();
    /*
     * The array is made with the main loop's lock let go: making it can wait for the Java heap's lock (or a collection),
     * and the shell's input thread waited for the main loop's meanwhile, to queue the next touch. The queue only grows
     * between here and the copy (megler_touch and the rest; a full one drops its oldest and stays full), so the `n` read
     * first are there to be taken, from its start; what came meanwhile stays for the next poll.
     */
    n = *(volatile int *)&J.nevents;
    if (n) {
        a = mg_dvm_new_array("[I", 1 + 6 * n);
        if (a) {
            i32 *v = (i32 *)a->u.arr.data;
            int more;
            mg_lock_acquire(&J.lock);
            if (n > J.nevents) n = J.nevents;  /* (never: kept for safety; the array's length then says more than v[0]) */
            more = J.nevents - n;
            v[0] = n;
            memcpy(v + 1, J.events, sizeof(i32) * 4 * (size_t)n);
            for (int i = 0; i < n; i++) {
                v[1 + 4 * n + 2 * i] = (i32)(u32)J.event_ms[i];
                v[2 + 4 * n + 2 * i] = (i32)(J.event_ms[i] >> 32);
            }
            if (more) {
                memmove(J.events, J.events + 4 * n, sizeof(i32) * 4 * (size_t)more);
                memmove(J.event_ms, J.event_ms + n, sizeof(J.event_ms[0]) * (size_t)more);
            }
            J.nevents = more;
            mg_lock_release(&J.lock);
        }
    }
    mg_atomic_add(&J.stats.polls, 1);
    c->ret.l = a;
}

/* The shell's input devices (megler_input_device), a line each: "id<TAB>kind<TAB>vendor<TAB>product<TAB>name" (android.view.InputDevice). */
N(Native_inputDevices)
{
    char *text = mg_run_input_devices();
    c->ret.l = mg_dvm_new_string(text);
    free(text);
}

/* A game controller's axes as last said (megler_gamepad_axes, MEGLER_AXIS_* order), or null where there is no such controller. */
N(Native_gamepadAxes)
{
    float axes[MEGLER_GAMEPAD_AXES];
    mg_jobj *a = NULL;
    if (mg_run_gamepad_axes_now(c->args[0].i, axes)) {
        a = mg_dvm_new_array("[F", MEGLER_GAMEPAD_AXES);
        if (a) memcpy(a->u.arr.data, axes, sizeof(axes));
    }
    c->ret.l = a;
}

static void MEGLER_CB clipboard_result(void *context, const uint16_t *text, int length)
{
    *(mg_jobj **)context = mg_dvm_new_string_utf16(text, length);
}

N(Native_setClipboard)
{
    const megler_keyboard_host *k = &J.config->keyboard;
    i32 length;
    const u16 *text = mg_dvm_string_utf16(c->args[0].l, &length);
    J.clipboard = c->args[0].l;
    if (k->write_clipboard) k->write_clipboard(k->user, text, length);
}

N(Native_getClipboard)
{
    const megler_keyboard_host *k = &J.config->keyboard;
    c->ret.l = J.clipboard;
    if (k->read_clipboard) k->read_clipboard(k->user, clipboard_result, &c->ret.l);
}

/* The battery as the core has it (mg_battery_read, run/mg_run.h), in the order megler.Native.battery's comment gives. */
N(Native_battery)
{
    mg_battery b;
    mg_jobj *a = mg_dvm_new_array("[I", 8);
    mg_battery_read(&b);
    if (a) {
        i32 *v = (i32 *)a->u.arr.data;
        v[0] = b.level;
        v[1] = b.scale;
        v[2] = b.status;
        v[3] = b.plugged;
        v[4] = b.health;
        v[5] = b.voltage_mv;
        v[6] = b.temperature;
        v[7] = b.present ? 1 : 0;
    }
    c->ret.l = a;
}

/*
 * The microphone (megler_microphone_host): what an AudioRecord reads, out of the ring the shell pushes what it hears into
 * (ndk/mg_mic.c, which OpenSL ES's recorder reads too). When nothing comes for a second (the microphone gone), a blocking
 * read is given silence, so that the app does not hang. One recording at a time, as on Android: a second start takes the
 * microphone over. `g_mic` is the recording the last micStart began: the one micRead reads and micStop ends.
 */
static volatile u32 g_mic;

/* micStart(rate, channels): the microphone asked of the shell; true when it hears. */
N(Native_micStart)
{
    const megler_microphone_host *h = &J.config->microphone;
    int rate = c->args[0].i, channels = c->args[1].i == 2 ? 2 : 1;
    bool ok;
    if (rate < 4000 || rate > 192000) rate = 44100;
    g_mic = mg_mic_start(h, rate, channels);
    ok = g_mic != 0;
    mg_info("java: the app records at %d Hz in %d channel%s: %s", rate, channels, channels == 2 ? "s" : "",
            ok ? "the microphone hears" : h->start ? "the microphone was refused; the app reads silence" : "no microphone here; the app reads silence");
    c->ret.z = ok;
}

/* micStop(): the microphone no longer wanted. */
N(Native_micStop)
{
    (void)c;
    mg_mic_stop(g_mic);
}

/* audioRoute(route): where the app's sound is to go, as its AudioManager has it (megler_audio_host.route). */
N(Native_audioRoute)
{
    const megler_audio_host *h = &J.config->audio;
    int route = c->args[0].i;
    if (route < MEGLER_AUDIO_ROUTE_DEFAULT || route > MEGLER_AUDIO_ROUTE_SPEAKER) route = MEGLER_AUDIO_ROUTE_DEFAULT;
    mg_info("java: the app's sound %s", route == MEGLER_AUDIO_ROUTE_EARPIECE ? "goes to the earpiece, for a call"
                                        : route == MEGLER_AUDIO_ROUTE_SPEAKER ? "goes to the loudspeaker, for a call on speaker"
                                                                              : "goes where it always does");
    if (h->route) h->route(h->user, route);
}

/* mediaVolume(): Windows' volume as the core has it now (mg_media_volume_read): {followed 1 or 0, level 0 to 1, muted 1 or 0,
   settable 1 or 0} (android.media.AudioManager). */
N(Native_mediaVolume)
{
    mg_media_volume v;
    mg_jobj *a = mg_dvm_new_array("[F", 4);
    mg_media_volume_read(&v);
    if (a) {
        float *f = (float *)a->u.arr.data;
        f[0] = v.followed ? 1.0f : 0.0f;
        f[1] = v.level;
        f[2] = v.muted ? 1.0f : 0.0f;
        f[3] = v.settable ? 1.0f : 0.0f;
    }
    c->ret.l = a;
}

/* setMediaVolume(level, mute): an app set Android's media volume, which is Windows' (megler_audio_host.volume); whether Windows took it. */
N(Native_setMediaVolume)
{
    const megler_audio_host *h = &J.config->audio;
    float level = c->args[0].f;
    int mute = c->args[1].i;
    if (!(level >= 0)) level = 0;
    if (level > 1) level = 1;
    c->ret.z = h->volume ? h->volume(h->user, level, mute < 0 ? -1 : mute ? 1 : 0) : false;
}

/* micRead(short[] buffer, offset, count, blocking): samples heard, into the buffer; how many. */
N(Native_micRead)
{
    mg_jobj *a = c->args[0].l;
    i32 off = c->args[1].i, want = c->args[2].i;
    bool blocking = c->args[3].z != 0;
    c->ret.i = 0;
    if (!a || off < 0 || want <= 0 || (u32)off + (u32)want > a->u.arr.len) return;
    c->ret.i = mg_mic_read(g_mic, (i16 *)a->u.arr.data + off, want, blocking);
}

/* memoryLimit(), memoryInUse(): the process's limit (1 GB where the shell gives none, as sysconf has it) -- or the memory the
   flag memory-<MB> tells of (mg_mem_told), which ActivityManager says too -- and its use, in bytes. */
N(Native_memoryLimit)
{
    u64 limit = mg_mem_told();
    c->ret.j = (i64)(limit ? limit : 1024ull * 1024 * 1024);
}
N(Native_memoryInUse) { c->ret.j = (i64)mg_mem_usage(); }

/*
 * The phone's check of its user (megler_biometric_host), for megler.Biometrics: whether it can, and its dialog, which
 * blocks the thread megler.Biometrics asks on until the user is done; cancel closes it from another.
 */
N(Native_biometricAvailable)
{
    const megler_biometric_host *h = &J.config->biometric;
    c->ret.i = h->available ? h->available(h->user) : MEGLER_BIOMETRIC_NONE;
    mg_info("java: the phone's check of its user: %s", c->ret.i == MEGLER_BIOMETRIC_READY ? "ready" :
            c->ret.i == MEGLER_BIOMETRIC_NOT_SET_UP ? "not set up" : h->available ? "nothing on the phone checks" : "none here");
}
N(Native_biometricVerify)
{
    const megler_biometric_host *h = &J.config->biometric;
    const char *message = c->args[0].l ? text_of(c->args[0].l) : "";
    static const char *const said[] = { "verified the user", "was canceled", "is locked: too many tries", "could not check" };
    mg_info("java: the app asks the phone to check its user (\"%s\")%s", message, h->verify ? "" : ": nothing here checks");
    c->ret.i = h->verify ? h->verify(h->user, message) : MEGLER_BIOMETRIC_UNAVAILABLE;
    if (c->ret.i < 0 || c->ret.i > MEGLER_BIOMETRIC_UNAVAILABLE) c->ret.i = MEGLER_BIOMETRIC_UNAVAILABLE;
    mg_info("java: the phone's check %s", said[c->ret.i]);
}
N(Native_biometricCancel)
{
    const megler_biometric_host *h = &J.config->biometric;
    (void)c;
    if (h->cancel) h->cancel(h->user);
}

/* network(): the network as the core has it (mg_network_read): its access (MEGLER_NETWORK_*), transport, metered (1 or 0),
   roaming (1 or 0) and netId, for megler.Connectivity. */
N(Native_network)
{
    mg_network n;
    mg_jobj *a = mg_dvm_new_array("[I", 5);
    mg_network_read(&n);
    if (a) {
        i32 *v = (i32 *)a->u.arr.data;
        v[0] = n.access;
        v[1] = n.transport;
        v[2] = n.metered ? 1 : 0;
        v[3] = n.roaming ? 1 : 0;
        v[4] = n.net_id;
    }
    c->ret.l = a;
}

/*
 * The phone's voices (megler_speech_host), for megler.Speech, the engine every app's TextToSpeech binds.
 *
 * speechVoices(): the voices, a line each, its fields separated by tabs: id, name, language, gender (megler.h's
 * MEGLER_SPEECH_*), 1 for Windows' default voice or 0. "" when there are none, null when the shell has no speech at all.
 */
N(Native_speechVoices)
{
    const megler_speech_host *h = &J.config->speech;
    megler_speech_voice *v;
    char *text, *p;
    int n, i;
    if (!h->voices) {
        c->ret.l = NULL;
        return;
    }
    v = (megler_speech_voice *)mg_alloc(sizeof(*v) * 64);
    n = h->voices(h->user, v, 64);
    if (n < 0) n = 0;
    if (n > 64) n = 64;
    text = (char *)mg_alloc((size_t)n * (sizeof(*v) + 16) + 1);
    p = text;
    for (i = 0; i < n; i++) {
        char *field[3] = { v[i].id, v[i].name, v[i].language }, *s;
        int f;
        v[i].id[sizeof(v[i].id) - 1] = v[i].name[sizeof(v[i].name) - 1] = v[i].language[sizeof(v[i].language) - 1] = 0;
        /* (a tab or a line's end in a field would split it: none is meant there) */
        for (f = 0; f < 3; f++)
            for (s = field[f]; *s; s++)
                if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
        p += sprintf(p, "%s\t%s\t%s\t%d\t%d\n", v[i].id, v[i].name, v[i].language, v[i].gender, v[i].is_default ? 1 : 0);
    }
    c->ret.l = mg_dvm_new_string(text);
    free(text);
    free(v);
}

/* What speak hands over (megler_speech_sink), gathered for speechSynthesize: the samples, and each mark's number and frame. */
typedef struct speech_made {
    i16 *pcm;
    size_t samples, cap;
    int rate, channels;
    i32 *marks;
    int nmarks, capmarks;
} speech_made;

static MG_HOSTCB void speech_format(void *user, int sample_rate, int channels)
{
    speech_made *m = (speech_made *)user;
    m->rate = sample_rate;
    m->channels = channels;
}

static MG_HOSTCB void speech_audio(void *user, const int16_t *samples, int frames)
{
    speech_made *m = (speech_made *)user;
    size_t n;
    if (!samples || frames <= 0 || m->channels <= 0) return;
    n = (size_t)frames * (size_t)m->channels;
    if (m->samples + n > m->cap) {
        m->cap = (m->samples + n) * 2;
        m->pcm = (i16 *)mg_realloc(m->pcm, m->cap * sizeof(i16));
    }
    memcpy(m->pcm + m->samples, samples, n * sizeof(i16));
    m->samples += n;
}

static MG_HOSTCB void speech_mark(void *user, const char *name, long long frame)
{
    speech_made *m = (speech_made *)user;
    if (!name || !*name) return;
    if (m->nmarks >= m->capmarks) {
        m->capmarks = m->capmarks ? m->capmarks * 2 : 64;
        m->marks = (i32 *)mg_realloc(m->marks, (size_t)m->capmarks * 2 * sizeof(i32));
    }
    m->marks[2 * m->nmarks] = (i32)strtol(name, NULL, 10);
    m->marks[2 * m->nmarks + 1] = (i32)(frame < 0 ? 0 : frame > 0x7fffffff ? 0x7fffffff : frame);
    m->nmarks++;
}

/*
 * speechSynthesize(String voice, String ssml, int[] info): the SSML spoken by the voice of that id, blocking until it is all
 * made: its samples, 16-bit and interleaved, or null when it was stopped or failed. `info` is told what happened (megler.h's
 * MEGLER_SPEECH_*), the rate, the channels, how many marks came, then each mark's number and frame, as many as it holds.
 */
N(Native_speechSynthesize)
{
    const megler_speech_host *h = &J.config->speech;
    mg_jobj *info = c->args[2].l;
    speech_made m;
    megler_speech_sink sink;
    i32 *out = info && info->u.arr.len >= 4 ? (i32 *)info->u.arr.data : NULL;
    int status, i;
    c->ret.l = NULL;
    memset(&m, 0, sizeof(m));
    if (!h->speak) {
        if (out) out[0] = MEGLER_SPEECH_FAILED;
        return;
    }
    memset(&sink, 0, sizeof(sink));
    sink.user = &m;
    sink.format = speech_format;
    sink.audio = speech_audio;
    sink.mark = speech_mark;
    status = h->speak(h->user, c->args[0].l ? text_of(c->args[0].l) : NULL, text_of(c->args[1].l), &sink);
    if (status == MEGLER_SPEECH_DONE && (m.rate <= 0 || m.channels <= 0)) {
        mg_warn("java: speech: the shell said the speech was made and gave no format");
        status = MEGLER_SPEECH_FAILED;
    }
    if (out) {
        out[0] = status;
        out[1] = m.rate;
        out[2] = m.channels;
        out[3] = m.nmarks;
        for (i = 0; i < m.nmarks && 4 + 2 * i + 1 < (int)info->u.arr.len; i++) {
            out[4 + 2 * i] = m.marks[2 * i];
            out[4 + 2 * i + 1] = m.marks[2 * i + 1];
        }
    }
    if (status == MEGLER_SPEECH_DONE) {
        mg_jobj *a = mg_dvm_new_array("[S", (i32)m.samples);
        if (a && m.samples) memcpy(a->u.arr.data, m.pcm, m.samples * sizeof(i16));
        c->ret.l = a;
    }
    free(m.pcm);
    free(m.marks);
}

/* speechStop(): the synthesis that runs on another thread ends now (megler_speech_host.stop). */
N(Native_speechStop)
{
    const megler_speech_host *h = &J.config->speech;
    (void)c;
    if (h->stop) h->stop(h->user);
}

/* cellular(): the SIM as the core has it (mg_cellular_read): "1" or "0" for a SIM ready, the operator's name, MCC and MNC,
   the network's type and "1" or "0" for roaming, separated by tabs. */
N(Native_cellular)
{
    mg_cellular s;
    char *line;
    mg_cellular_read(&s);
    line = mg_sprintf("%d\t%s\t%s\t%d\t%d", s.sim_ready ? 1 : 0, s.operator_name, s.mcc_mnc, s.network_type, s.roaming ? 1 : 0);
    c->ret.l = mg_dvm_new_string(line);
    free(line);
}

/* The sound's output as the core has it now (mg_audio_output_read): {Android's device type, its id}; its name (megler.AudioOutput). */
N(Native_audioOutput)
{
    mg_audio_output o;
    mg_jobj *a = mg_dvm_new_array("[I", 2);
    mg_audio_output_read(&o);
    if (a) {
        ((i32 *)a->u.arr.data)[0] = o.type;
        ((i32 *)a->u.arr.data)[1] = o.id;
    }
    c->ret.l = a;
}
N(Native_audioOutputName)
{
    mg_audio_output o;
    mg_audio_output_read(&o);
    c->ret.l = mg_dvm_new_string(o.name);
}

N(Native_batteryTechnology)
{
    mg_battery b;
    mg_battery_read(&b);
    c->ret.l = mg_dvm_new_string(b.technology);
}

/*
 * How much of each edge of the surface the phone's bars cover (megler_set_insets), kept apart from J, which a start clears:
 * the shell may say it before the app runs.
 */
static volatile i32 g_bar_insets[4];

N(Native_insets)
{
    /* Left, top, right, bottom of the screen the app must keep clear -- what the phone's bars cover -- and what the keyboard covers of its bottom. */
    mg_jobj *a = mg_dvm_new_array("[I", 5);
    int i;
    if (a) {
        for (i = 0; i < 4; i++) ((i32 *)a->u.arr.data)[i] = g_bar_insets[i];
        ((i32 *)a->u.arr.data)[4] = J.keyboard_height;
    }
    c->ret.l = a;
}

/* systemBars(bars): the bars the app's window wants hidden, and whether its status bar is light (megler.h, megler_system_bars_host). */
N(Native_systemBars)
{
    const megler_system_bars_host *b = &J.config->bars;
    if (b->wanted) b->wanted(b->user, c->args[0].i & (MEGLER_BAR_STATUS | MEGLER_BAR_NAVIGATION | MEGLER_BAR_LIGHT_STATUS));
}

/* keepScreenAwake(awake): whether the screen is to stay on while the app runs (megler.h, megler_display_host.keep_awake:
   megler.PhoneSettings decides it as Android's power manager does). */
N(Native_keepScreenAwake)
{
    const megler_display_host *d = &J.config->display;
    bool awake = c->args[0].z != 0;
    mg_info("java: the screen %s", awake ? "stays on while the app runs" : "may turn off: no window keeps it on and the last touch is older than Sleep's timeout");
    if (d->keep_awake) d->keep_awake(d->user, awake);
}

/* windowKeepsScreenOn(on): whether a window of the app's keeps the screen on itself (megler.h, megler_display_host.window_awake:
   the shell's screen saver does not come over it). */
N(Native_windowKeepsScreenOn)
{
    const megler_display_host *d = &J.config->display;
    bool on = c->args[0].z != 0;
    mg_info("java: %s", on ? "a window keeps the screen on (FLAG_KEEP_SCREEN_ON)" : "no window keeps the screen on");
    if (d->window_awake) d->window_awake(d->user, on);
}
/*
 * setBrightness(level): how bright the screen is to be while the app is in front, 0 to 1, or negative for the phone's own
 * (megler.h, megler_display_host.brightness): the window's screenBrightness or the level Android's Settings set, said by
 * megler.ViewRoot when it changes.
 */
N(Native_setBrightness)
{
    const megler_display_host *d = &J.config->display;
    float level = c->args[0].f;
    if (level < 0)
        mg_info("java: the screen's brightness while the app is in front: as the phone has it%s", d->brightness ? "" : " (the shell sets none)");
    else
        mg_info("java: the screen's brightness while the app is in front: %d%%%s", (int)(level * 100.0f + 0.5f), d->brightness ? "" : " (the shell sets none)");
    if (d->brightness) d->brightness(d->user, level < 0 ? -1.0f : level > 1.0f ? 1.0f : level);
}

/* ----------------------------------------------------------- the keyboard */

/*
 * The shell's keyboard asked for, for the field being edited. Android's two words about the field are turned into the
 * shell's three (megler.h): what is typed there, more about it (and `more`, MEGLER_KEYBOARD_F_AGAIN or 0), and what Enter
 * does. Called on the app's main thread; the shell's function returns at once.
 */
static void keyboard_show(i32 type, i32 ime, int more)
{
    const megler_keyboard_host *k = &J.config->keyboard;
    int cls = type & 0xF, variation = type & 0xFF0, action = ime & 0xFF, kind, flags = more, enter;
    if (cls == 2) {
        /* TYPE_CLASS_NUMBER; its variation 0x10 is a PIN. */
        kind = variation == 0x10 ? MEGLER_KEYBOARD_NUMBER_PASSWORD : MEGLER_KEYBOARD_NUMBER;
        if (type & 0x1000) flags |= MEGLER_KEYBOARD_F_SIGNED;
        if (type & 0x2000) flags |= MEGLER_KEYBOARD_F_DECIMAL;
    } else if (cls == 3) {
        kind = MEGLER_KEYBOARD_PHONE;
    } else if (cls == 4) {
        kind = MEGLER_KEYBOARD_DATETIME;
    } else {
        /* TYPE_CLASS_TEXT: passwords (0x80, visible 0x90, web 0xE0), e-mail addresses (0x20, web 0xD0), URIs (0x10). */
        kind = variation == 0x80 || variation == 0x90 || variation == 0xE0 ? MEGLER_KEYBOARD_PASSWORD
               : variation == 0x20 || variation == 0xD0 ? MEGLER_KEYBOARD_EMAIL : variation == 0x10 ? MEGLER_KEYBOARD_URL : MEGLER_KEYBOARD_TEXT;
        if (type & 0x20000) flags |= MEGLER_KEYBOARD_F_MULTILINE;
        if (type & 0x80000) flags |= MEGLER_KEYBOARD_F_NO_SUGGESTIONS;
        if (type & 0x4000) flags |= MEGLER_KEYBOARD_F_CAP_SENTENCES;
        if (type & 0x2000) flags |= MEGLER_KEYBOARD_F_CAP_WORDS;
        if (type & 0x1000) flags |= MEGLER_KEYBOARD_F_CAP_ALL;
    }
    /*
     * What Enter does. IME_FLAG_NO_ENTER_ACTION (0x40000000) is the field saying that Enter is no action there but a new
     * line; a TextView of several lines sets it, on Android and in this framework. Otherwise Enter is the editor's action.
     */
    if (ime & 0x40000000) enter = MEGLER_ENTER_NEWLINE;
    else enter = action == 2 ? MEGLER_ENTER_GO : action == 3 ? MEGLER_ENTER_SEARCH : action == 4 ? MEGLER_ENTER_SEND : action == 5 ? MEGLER_ENTER_NEXT : action == 7 ? MEGLER_ENTER_PREVIOUS : MEGLER_ENTER_DONE;
    mg_atomic_xchg(&J.enter_newline, enter == MEGLER_ENTER_NEWLINE);
    if (k->show) k->show(k->user, kind, flags, enter);
    else mg_note_once("java: the app asked for the keyboard, and the shell gave the layer none to ask (megler_run_config.keyboard)");
}

/*
 * showKeyboard(show, inputType, imeOptions): the framework wants the shell's keyboard for the field being edited -- a field
 * to begin afresh in -- or wants it gone.
 */
N(Native_showKeyboard)
{
    const megler_keyboard_host *k = &J.config->keyboard;
    if (!c->args[0].z) {
        if (k->hide) k->hide(k->user);
        return;
    }
    keyboard_show(c->args[1].i, c->args[2].i, 0);
}

/*
 * showKeyboardAgain(inputType, imeOptions): the framework wants the keyboard for the field it last asked it for, once
 * more, the field's text and cursor as the keyboard left them (megler.InputMethods.ask decides that): the shell is told so
 * (MEGLER_KEYBOARD_F_AGAIN), and leaves its keyboard what it is composing.
 */
N(Native_showKeyboardAgain)
{
    keyboard_show(c->args[0].i, c->args[1].i, MEGLER_KEYBOARD_F_AGAIN);
}

/* pollText(): the oldest thing the keyboard sent, as a String[1], or null. Asked once for each EV_TEXT event. */
N(Native_pollText)
{
    char *item = NULL;
    mg_jobj *a;
    mg_lock_acquire(&J.lock);
    if (J.ntext) {
        item = J.text[0];
        memmove(&J.text[0], &J.text[1], sizeof(char *) * (size_t)--J.ntext);
    }
    mg_lock_release(&J.lock);
    c->ret.l = NULL;
    if (!item) return;
    a = mg_dvm_new_array("[Ljava/lang/String;", 1);
    if (a) a->u.oarr.v[0] = mg_dvm_new_string(item);
    free(item);
    c->ret.l = a;
}

/* pollPhone(): the oldest of the phone's messages and calls the app has not taken (J.phone), as a String[1], or null. */
N(Native_pollPhone)
{
    char *item = NULL;
    mg_jobj *a;
    mg_lock_acquire(&J.lock);
    if (J.nphone) {
        item = J.phone[0];
        memmove(&J.phone[0], &J.phone[1], sizeof(char *) * (size_t)--J.nphone);
    }
    mg_lock_release(&J.lock);
    c->ret.l = NULL;
    if (!item) return;
    a = mg_dvm_new_array("[Ljava/lang/String;", 1);
    if (a) a->u.oarr.v[0] = mg_dvm_new_string(item);
    free(item);
    c->ret.l = a;
}

/* mediaSessionState(state, actions): the app's active media session's PlaybackState (megler.h, megler_media_session_host). */
N(Native_mediaSessionState)
{
    const megler_media_session_host *m = &J.config->media_session;
    if (m->state) m->state(m->user, (int)c->args[0].i, (long long)c->args[1].j);
}

/* mediaSessionMetadata(title, artist, album, art, artWidth, artHeight): what that session says it plays; art is ARGB, or null. */
N(Native_mediaSessionMetadata)
{
    const megler_media_session_host *m = &J.config->media_session;
    mg_jobj *art = c->args[3].l;
    i32 w = c->args[4].i, h = c->args[5].i;
    const uint32_t *px = NULL;
    if (!m->metadata) return;
    if (art && art->kind == MG_J_PRIM_ARRAY && art->u.arr.etype == 'I' && w > 0 && h > 0 && w <= 256 && h <= 256 &&
        art->u.arr.len >= (u32)(w * h))
        px = (const uint32_t *)art->u.arr.data;
    m->metadata(m->user, c->args[0].l ? text_of(c->args[0].l) : NULL, c->args[1].l ? text_of(c->args[1].l) : NULL,
                c->args[2].l ? text_of(c->args[2].l) : NULL, px, px ? w : 0, px ? h : 0);
}

/* nightMode(), accentColor(): the phone's look as the shell told it (megler_set_theme). paletteTone(seed, palette, tone). */
bool mg_java_night(void) { return g_theme_night != 0; }
N(Native_nightMode) { c->ret.z = mg_java_night(); }
N(Native_accentColor) { c->ret.i = g_theme_accent; }
N(Native_paletteTone) { c->ret.i = (i32)megler_palette_tone((uint32_t)c->args[0].i, (int)c->args[1].i, (int)c->args[2].i); }

/* share(text), openUrl(uri): to the shell (megler_system_host); said in the log either way. */
N(Native_share)
{
    const megler_system_host *s = &J.config->system;
    mg_info("java: the app shares \"%s\"%s", text_of(c->args[0].l), s->share_text ? "" : " (nothing here to share it with)");
    if (s->share_text) s->share_text(s->user, text_of(c->args[0].l), NULL);
}
N(Native_openUrl)
{
    const megler_system_host *s = &J.config->system;
    mg_info("java: the app opens %s%s", text_of(c->args[0].l), s->open_url ? "" : " (nothing here to open it)");
    if (s->open_url) s->open_url(s->user, text_of(c->args[0].l));
}

/* installApk(path, name): an APK (or a folder of one app's APKs) the app wants installed, by its path in the app's files; true when the shell took it. */
N(Native_installApk)
{
    const megler_system_host *s = &J.config->system;
    const char *guest = text_of(c->args[0].l), *name = text_of(c->args[1].l);
    char *host = mg_fs_host_path(guest);
    c->ret.z = false;
    mg_info("java: the app asks to install %s (%s)%s", name, host ? host : guest, s->install_apk ? "" : ": nothing here to install it with");
    if (host && s->install_apk) c->ret.z = s->install_apk(s->user, host, name);
    free(host);
}

/* launchApp(package, activity): another app the phone has, started; true when the shell started it. */
N(Native_launchApp)
{
    const megler_system_host *s = &J.config->system;
    const char *package = text_of(c->args[0].l);
    const char *activity = c->args[1].l ? text_of(c->args[1].l) : NULL;
    mg_info("java: the app starts %s%s%s%s", package, activity ? "/" : "", activity ? activity : "", s->launch_app ? "" : " (nothing here to start it)");
    c->ret.z = s->launch_app ? s->launch_app(s->user, package, activity && activity[0] ? activity : NULL) : false;
}

/*
 * requestedActivity(): the activity another app asked for (megler_start_activity) and the main loop has not handed on yet,
 * taken; null when there is none. megler.AppRunner.run asks before it starts the launcher activity: an app started for an
 * activity of its own starts with that one (Total Commander's plug-ins, woken by their LoadingActivity).
 */
N(Native_requestedActivity)
{
    char name[200];
    c->ret.l = NULL;
    if (!g_activity_requested || mg_atomic_cas(&g_activity_requested, 1, 0) != 1) return;
    mg_lock_acquire(&g_requested_lock);
    mg_strlcpy(name, g_requested_activity, sizeof(name));
    mg_lock_release(&g_requested_lock);
    c->ret.l = mg_dvm_new_string(name);
}

/* restartAsked(activity): the app's own process ends with activities still to come (megler.Restarts): megler_restart_asked. */
N(Native_restartAsked) { mg_run_restart_asked(c->args[0].l ? text_of(c->args[0].l) : NULL); }

/*
 * backgroundApp(package, request, what): another app the phone has, started out of sight for a request (MEGLER_BACKGROUND_START),
 * how that stands (MEGLER_BACKGROUND_STATE) or its end (MEGLER_BACKGROUND_END), as megler_system_host.background_app answers;
 * a shell without it starts nothing so (0). Starts and ends are said in the log; the state, asked every look, is not.
 */
N(Native_backgroundApp)
{
    const megler_system_host *s = &J.config->system;
    const char *package = text_of(c->args[0].l);
    const char *request = c->args[1].l ? text_of(c->args[1].l) : "";
    const int what = c->args[2].i;
    if (what != MEGLER_BACKGROUND_STATE)
        mg_info("java: the app %s %s in the background for %s%s", what == MEGLER_BACKGROUND_START ? "starts" : "lets go of", package, request,
                s->background_app ? "" : " (nothing here to start it so)");
    c->ret.i = s->background_app ? s->background_app(s->user, package, request, what) : 0;
}

/*
 * The channel to another app's process (run/mg_ipc.c) for megler.Ipc: Google Play services' own process and an app's, two
 * packages of Megler's on Windows, through a file in the services' shared folder. A channel is a long (the core's pointer);
 * a guest path is taken to the host's. The waits (ipcReceive, ipcSlotTake, ipcWatch) block their thread as long as they
 * last; each thread that waits has a slot of its own.
 */
static mg_ipc *ipc_of(mg_jvalue v) { return (mg_ipc *)(intptr_t)v.j; }
static void ipc_open(mg_jcall *c, bool server)
{
    char *host = c->args[0].l ? mg_fs_host_path(text_of(c->args[0].l)) : NULL;
    int err = 0;
    mg_ipc *ipc = host ? (server ? mg_ipc_attach(host, (u32)c->args[1].i, &err) : mg_ipc_create(host, (u32)c->args[1].i, &err)) : NULL;
    if (!ipc && !server) mg_warn("java: no channel at %s (error %d)", host ? host : "(no place)", err);
    free(host);
    c->ret.j = (i64)(intptr_t)ipc;
}
N(Native_ipcCreate) { ipc_open(c, false); }
N(Native_ipcAttach) { ipc_open(c, true); }
N(Native_ipcReady) { c->ret.z = c->args[0].j && mg_ipc_ready(ipc_of(c->args[0]), (u32)c->args[1].i); }
N(Native_ipcSlotTake) { c->ret.i = c->args[0].j ? mg_ipc_slot_take(ipc_of(c->args[0])) : -1; }
N(Native_ipcSlotGive) { if (c->args[0].j) mg_ipc_slot_give(ipc_of(c->args[0]), c->args[1].i); }
N(Native_ipcSend)
{
    mg_jobj *a = c->args[2].l;
    i32 n = c->args[3].i;
    c->ret.z = false;
    if (!c->args[0].j || !a || n < 0 || (u32)n > a->u.arr.len) return;
    c->ret.z = mg_ipc_send(ipc_of(c->args[0]), c->args[1].i, a->u.arr.data, (size_t)n);
}
N(Native_ipcReceive)
{
    size_t n = 0;
    u8 *m = c->args[0].j ? mg_ipc_receive(ipc_of(c->args[0]), c->args[1].i, &n) : NULL;
    c->ret.l = m ? bytes_of(m, n) : NULL;
    free(m);
}
N(Native_ipcWatch) { if (c->args[0].j) mg_ipc_watch(ipc_of(c->args[0])); }
N(Native_ipcPeer)
{
    mg_ipc *ipc = ipc_of(c->args[0]);
    c->ret.i = !ipc ? 0 : c->args[1].i == 0 ? (i32)mg_ipc_peer_pid(ipc) : (i32)mg_ipc_peer_uid(ipc);
}
N(Native_ipcClose) { if (c->args[0].j) mg_ipc_close(ipc_of(c->args[0])); }

/* uninstallApp(package): another app the phone has, to uninstall; true when the shell asks the user (megler_system_host). */
N(Native_uninstallApp)
{
    const megler_system_host *s = &J.config->system;
    const char *package = text_of(c->args[0].l);
    mg_info("java: the app asks to uninstall %s%s", package, s->uninstall_app ? "" : " (nothing here to uninstall it with)");
    c->ret.z = s->uninstall_app ? s->uninstall_app(s->user, package) : false;
}

/*
 * permission(group, ask): whether the app may have what a dangerous permission group guards, MEGLER_PERMISSION_*, as the shell
 * keeps it (megler_system_host.permission); with `ask`, the user asked first, this thread waiting (megler.Permissions asks
 * on a thread of its own). A shell without it grants every group. What was asked, and the answer, is said in the log.
 */
N(Native_permission)
{
    static const char *const said[] = { "undecided", "granted", "denied", "denied for good" };
    const megler_system_host *s = &J.config->system;
    const char *group = text_of(c->args[0].l);
    bool ask = c->args[1].i != 0;
    int answer = s->permission ? s->permission(s->user, group, ask) : MEGLER_PERMISSION_GRANTED;
    if (answer < MEGLER_PERMISSION_UNDECIDED || answer > MEGLER_PERMISSION_DENIED_FIXED) answer = MEGLER_PERMISSION_UNDECIDED;
    if (ask) mg_info("java: the app asks for the permission group %s: %s%s", group, said[answer], s->permission ? "" : " (nothing here asks the user)");
    c->ret.i = answer;
}

/* What a file's name says of it in the log: its extension alone (".jpg"), never the name the user gave it. */
static const char *extension_of(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && dot[1] && strlen(dot) <= 8 && !strchr(dot, ' ') ? dot : "(no extension)";
}

/*
 * pick(id, kind, types, multiple, max, folder, durationS, quality, start, initial): the phone's picker of files or of a
 * folder, or its camera, for megler.Pickers (megler_system_host.pick, megler_pick_request): `folder` is the request's folder
 * as the app sees it, which the shell is given as a host path; `initial` where a folder picker opens. True when the shell
 * will answer (megler_pick_done); false when it will not, or there is nothing here that picks -- the app hears
 * RESULT_CANCELED then. What was asked is said in the log; no name of a file or a folder.
 */
N(Native_pick)
{
    static const char *const kinds[] = { "files", "a photo", "a video", "a folder" };
    const megler_system_host *s = &J.config->system;
    megler_pick_request r;
    char *host, *types, more[64] = "";
    size_t i;
    bool ok = false;
    memset(&r, 0, sizeof(r));
    r.id = (unsigned)c->args[0].i;
    r.kind = c->args[1].i >= MEGLER_PICK_FILES && c->args[1].i <= MEGLER_PICK_FOLDER ? c->args[1].i : MEGLER_PICK_FILES;
    r.types = c->args[2].l ? text_of(c->args[2].l) : "";
    r.multiple = c->args[3].i != 0;
    r.max = c->args[4].i > 0 ? c->args[4].i : 0;
    host = c->args[5].l ? mg_fs_host_path(text_of(c->args[5].l)) : NULL;
    r.folder = host ? host : "";
    r.duration_s = c->args[6].i > 0 ? c->args[6].i : 0;
    r.quality = c->args[7].i >= 0 && c->args[7].i <= 1 ? c->args[7].i : -1;
    r.start = c->args[8].i >= MEGLER_PICK_START_DOCUMENTS && c->args[8].i <= MEGLER_PICK_START_MUSIC ? c->args[8].i : MEGLER_PICK_START_DOCUMENTS;
    r.initial = r.kind == MEGLER_PICK_FOLDER && c->args[9].l ? text_of(c->args[9].l) : "";
    if (r.kind == MEGLER_PICK_FOLDER) {
        /* (its answer is a path, which mg_java_picked takes from the shell for this request alone) */
        mg_lock_acquire(&J.lock);
        J.folder_picks[J.nfolder_picks++ % MAX_PICKED] = r.id;
        mg_lock_release(&J.lock);
    }
    /* (The types on one line, for the log.) */
    types = mg_strdup(r.types[0] ? r.types : "any type");
    for (i = 0; types[i]; i++)
        if (types[i] == '\n') types[i] = types[i + 1] ? ' ' : 0;
    if (host && s->pick) ok = s->pick(s->user, &r);
    if (r.kind == MEGLER_PICK_FOLDER) {
        mg_info("java: the app asks for the phone's picker (request %u): a folder%s%s", r.id, r.initial[0] ? ", opening in one it names" : "",
                ok ? "" : s->pick ? ": the shell will not show one" : ": nothing here picks folders");
    } else if (r.kind == MEGLER_PICK_FILES) {
        if (r.multiple && r.max) snprintf(more, sizeof(more), ", at most %d", r.max);
        mg_info("java: the app asks for the phone's picker (request %u): %s of %s%s%s", r.id, r.multiple ? "several files" : "a file", types, more,
                ok ? "" : s->pick ? ": the shell will not show one" : ": nothing here picks files");
    } else {
        if (r.duration_s) snprintf(more, sizeof(more), ", at most %d s", r.duration_s);
        mg_info("java: the app asks for the phone's camera (request %u): %s%s%s%s", r.id, kinds[r.kind], more,
                r.quality >= 0 ? (r.quality ? ", high quality" : ", low quality") : "", ok ? "" : s->pick ? ": the shell will not show it" : ": nothing here takes them");
    }
    free(types);
    free(host);
    c->ret.z = ok;
}

/* pickAnswer(id): the shell's answer to request `id` -- { status, the files' names... } -- taken from the queue; null while there is none. */
N(Native_pickAnswer)
{
    char *item = NULL, *at, *end;
    char head[24];
    size_t hlen;
    int i, n = 0;
    mg_jobj *a;
    snprintf(head, sizeof(head), "%u\n", (unsigned)c->args[0].i);
    hlen = strlen(head);
    c->ret.l = NULL;
    mg_lock_acquire(&J.lock);
    for (i = 0; i < J.npicked; i++)
        if (!strncmp(J.picked[i], head, hlen)) {
            item = J.picked[i];
            memmove(&J.picked[i], &J.picked[i + 1], sizeof(char *) * (size_t)(J.npicked - i - 1));
            J.npicked--;
            break;
        }
    mg_lock_release(&J.lock);
    if (!item) return;
    for (at = item + hlen; *at; at++)
        if (*at == '\n') n++;
    a = mg_dvm_new_array("[Ljava/lang/String;", n);
    for (i = 0, at = item + hlen; a && i < n && (end = strchr(at, '\n')) != NULL; i++, at = end + 1) {
        *end = 0;
        a->u.oarr.v[i] = mg_dvm_new_string(at);
    }
    free(item);
    c->ret.l = a;
}

/* appsList(): apps.txt of the apps the phone has (megler_run_config.apps_dir), or null when there is none. */
N(Native_appsList)
{
    char *path, *text;
    size_t size = 0;
    c->ret.l = NULL;
    if (!J.config->apps_dir) return;
    path = mg_sprintf("%s/apps.txt", J.config->apps_dir);
    text = (char *)mg_file_read_all(path, &size);
    free(path);
    if (!text) return;
    text = (char *)realloc(text, size + 1);
    if (!text) return;
    text[size] = 0;
    c->ret.l = mg_dvm_new_string(text);
    free(text);
}

/* An Android package's name, which has letters, digits, '.' and '_' only: nothing that leaves the apps folder. */
static bool apps_package_ok(const char *package)
{
    const char *p;
    if (!J.config->apps_dir || !package[0] || package[0] == '.') return false;
    for (p = package; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '.' || *p == '_')) return false;
    return true;
}

/* A file of the apps folder, `path` (freed here), as bytes; null when there is none. */
static mg_jobj *apps_file(char *path)
{
    size_t size = 0;
    u8 *bytes = mg_file_read_all(path, &size);
    mg_jobj *o = bytes ? bytes_of(bytes, size) : NULL;
    free(bytes);
    free(path);
    return o;
}

/* appIcon(package): that app's icon, a PNG, from the same folder; null when there is none. */
N(Native_appIcon)
{
    const char *package = text_of(c->args[0].l);
    c->ret.l = apps_package_ok(package) ? apps_file(mg_sprintf("%s/%s.png", J.config->apps_dir, package)) : NULL;
}

/* appActivities(package): that app's activities as the shell described them (megler_apk_describe_activities), the bytes of
   <package>/activities.json in the same folder; null when there are none. */
N(Native_appActivities)
{
    const char *package = text_of(c->args[0].l);
    c->ret.l = apps_package_ok(package) ? apps_file(mg_sprintf("%s/%s/activities.json", J.config->apps_dir, package)) : NULL;
}

/*
 * appsFile(name), writeAppsFile(name, bytes): a file of the apps folder every package of Megler's shares, for what Megler's
 * apps go by together -- defaults.ini, the user's default apps and their answers to "Open with" (megler.Defaults, which
 * Megler's Settings change too), and links-verified.ini, which app each domain's links were verified for
 * (megler.AssetLinks). A name of lower-case letters, digits and '-' with ".ini" after it, nothing else. Written whole beside
 * itself and then put in its place, so that an app reading it meanwhile has the one before or the new one; true when it is
 * there. Null and false without an apps folder.
 */
static bool apps_name_ok(const char *name)
{
    const char *p;
    size_t n = strlen(name);
    if (!J.config->apps_dir || n < 5 || n > 64 || strcmp(name + n - 4, ".ini")) return false;
    for (p = name; p < name + n - 4; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-')) return false;
    return true;
}
/*
 * askClearDataOf(package), askClearCacheOf(package): that app's data, or its cache, cleared when it next starts
 * (megler_ask_clear_data, megler_ask_clear_cache), for an app of the platform's own: Android's own Settings clears another
 * app's storage from its App info. A package name of letters, digits, '.' and '_'; false for any other or without an apps
 * folder.
 */
N(Native_askClearDataOf)
{
    const char *package = text_of(c->args[0].l);
    c->ret.z = J.platform_app && apps_package_ok(package) && megler_ask_clear_data(package);
}
N(Native_askClearCacheOf)
{
    const char *package = text_of(c->args[0].l);
    c->ret.z = J.platform_app && apps_package_ok(package) && megler_ask_clear_cache(package);
}
N(Native_appsFile)
{
    const char *name = text_of(c->args[0].l);
#ifdef MG_WP81
    /* Every launch gets the same phone policy, including store apps and safe
     * start. Defaults.load takes the last value for a key. Preserve unrelated
     * choices and handle an absent file or a missing final newline. */
    if (!strcmp(name, "defaults.ini")) {
        static const char fallback[] = "accelerometer_rotation=0\n";
        static const char policy[] =
            "\nwindow_animation_scale=0\ntransition_animation_scale=0\n"
            "animator_duration_scale=0\n";
        size_t n = 0, prefix = sizeof(fallback) - 1, extra = sizeof(policy) - 1;
        u8 *saved = NULL;
        mg_jobj *result;
        if (J.config->apps_dir) {
            char *path = mg_sprintf("%s/%s", J.config->apps_dir, name);
            saved = mg_file_read_all(path, &n);
            free(path);
        }
        if (!saved || n > INT32_MAX - prefix - extra) n = 0;
        result = mg_dvm_new_array("[B", (i32)(prefix + n + extra));
        if (result) {
            u8 *data = result->u.arr.data;
            memcpy(data, fallback, prefix);
            if (n) memcpy(data + prefix, saved, n);
            memcpy(data + prefix + n, policy, extra);
        }
        free(saved);
        c->ret.l = result;
        return;
    }
#endif
    c->ret.l = apps_name_ok(name) ? apps_file(mg_sprintf("%s/%s", J.config->apps_dir, name)) : NULL;
}
N(Native_writeAppsFile)
{
    const char *name = text_of(c->args[0].l);
    mg_jobj *a = c->args[1].l;
    char *path, *tmp;
    c->ret.z = false;
    if (!apps_name_ok(name) || !a || a->kind != MG_J_PRIM_ARRAY || a->u.arr.etype != 'B') return;
    path = mg_sprintf("%s/%s", J.config->apps_dir, name);
    tmp = mg_sprintf("%s.%u.new", path, (unsigned)mg_time_monotonic_ns());
    if (mg_file_write_all(tmp, a->u.arr.data, a->u.arr.len) && mg_path_rename(tmp, path, NULL)) c->ret.z = true;
    else {
        mg_path_remove(tmp, NULL);
        mg_warn("java: %s could not be written in the apps folder", name);
    }
    free(tmp);
    free(path);
}

/* appServices(package): that app's services another app may bind, the bytes of <package>/services.json in the same folder;
   null when it has none. */
N(Native_appServices)
{
    const char *package = text_of(c->args[0].l);
    c->ret.l = apps_package_ok(package) ? apps_file(mg_sprintf("%s/%s/services.json", J.config->apps_dir, package)) : NULL;
}

/* appResIcon(package, id): the picture of that app's icon resource `id`, a PNG, from <package>/ in the same folder; null when
   there is none. */
N(Native_appResIcon)
{
    const char *package = text_of(c->args[0].l);
    c->ret.l = apps_package_ok(package) ? apps_file(mg_sprintf("%s/%s/%08x.png", J.config->apps_dir, package, (unsigned)c->args[1].i)) : NULL;
}

/* appInstall(name): what Megler last wrote of the APK the app handed it under `name` (megler.Installs: <package>.apk or
   <package>.apks), the bytes of installs/<name>.txt in the same folder; null when it has written nothing. */
N(Native_appInstall)
{
    const char *name = text_of(c->args[0].l);
    c->ret.l = apps_package_ok(name) ? apps_file(mg_sprintf("%s/installs/%s.txt", J.config->apps_dir, name)) : NULL;
}

static char *other_apk_base(const char *package, bool say);

/* A split's name as a part of a file's name: letters, digits, '_' and '.', and no "..". */
static bool split_name_ok(const char *name)
{
    const char *p;
    if (!name[0] || name[0] == '.' || strstr(name, "..")) return false;
    for (p = name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '.')) return false;
    return true;
}

/* One file's bytes into a new file; false, and nothing kept, when either could not be opened or the writing stopped short. */
static bool copy_file(const char *from, const char *to)
{
    mg_file *in = mg_file_open(from, MG_O_READ, NULL), *out = in ? mg_file_open(to, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, NULL) : NULL;
    u8 *buf = (u8 *)mg_alloc(65536);
    bool ok = in && out;
    i64 n = 0;
    while (ok && (n = mg_file_read(in, buf, 65536, NULL)) > 0) ok = mg_file_write(out, buf, (size_t)n, NULL) == n;
    if (n < 0) ok = false;
    if (out) mg_file_close(out);
    if (in) mg_file_close(in);
    free(buf);
    if (!ok) mg_path_remove(to, NULL);
    return ok;
}

/*
 * addSplit(package, path, add): a split APK for an app the phone has -- this one, or another whose APK the shell told of
 * (other_apk_base) -- put among that app's splits, as Android's installer does with a session that inherits the installed
 * APKs (megler.Installs; Play Store adds an app's on-demand feature modules so: docs/PLAY-FEATURE-DELIVERY.md). The file,
 * by its path among this app's files, has to be a split of that package at the installed base's version. It is copied into
 * the folder the app's splits are read from at its start (megler_run_config.splits_dir, which the shell keeps beside the
 * base as <base>.splits) under Android's name for an installed split, split_<name>.apk, whole or not at all. The split's
 * name; "" when the file is a split of that app which could not be added; null when it is no split of that app at all (a
 * base APK, which is a session to install as a whole). Without `add` the file is looked at and nothing is copied: the
 * same answers, for a session to be decided on before any of it is added. The app has the split from its next start: one
 * that runs is not given it.
 */
N(Native_addSplit)
{
    const char *package = text_of(c->args[0].l), *guest = text_of(c->args[1].l), *why = NULL;
    bool own = !strcmp(package, J.package), add = c->args[2].z != 0;
    char *host = mg_fs_host_path(guest), *base = own ? mg_strdup(J.config->apk_path) : other_apk_base(package, true), *dir = NULL, *to = NULL, *tmp = NULL;
    mg_apk_info *part = (mg_apk_info *)mg_alloc(sizeof(*part)), *whole = (mg_apk_info *)mg_alloc(sizeof(*whole));
    bool split = false;
    c->ret.l = NULL;
    if (!host || !mg_apk_read_info(host, part) || strcmp(part->package, package) || !part->split[0]) why = "the file is not a split of that app";
    else if ((split = true) && !base) why = "where that app's APK is, is not known here";
    else if (!mg_apk_read_info(base, whole) || whole->version_code != part->version_code) why = "the split is of another version than the app the phone has";
    else if (!split_name_ok(part->split)) why = "the split's name is no file's name";
    else if (!add) c->ret.l = mg_dvm_new_string(part->split);
    else {
        char **have = NULL;
        mg_stat st;
        int n;
        dir = own && J.config->splits_dir ? mg_strdup(J.config->splits_dir) : mg_sprintf("%s.splits", base);
        to = mg_sprintf("%s/split_%s.apk", dir, part->split);
        tmp = mg_sprintf("%s.new", to);
        mg_path_mkdirs(dir);
        n = mg_apk_list_splits(dir, &have);
        mg_apk_free_list(have, n);
        if (n >= MAX_SPLITS && !mg_path_stat(to, &st, NULL))
            mg_warn("java: %s has %d splits already, and a Java app is run with %d of them: the split %s may not be opened", package, n, MAX_SPLITS, part->split);
        if (!copy_file(host, tmp)) why = "the file could not be copied to the app's splits";
        else if (!mg_path_rename(tmp, to, NULL)) {
            why = "the split the app has could not be replaced";
            mg_path_remove(tmp, NULL);
        } else c->ret.l = mg_dvm_new_string(part->split);
    }
    if (why && split) c->ret.l = mg_dvm_new_string("");
    if (why && !split) mg_info("java: a file of an install session for %s is no split to add to it", package);
    else if (why) mg_warn("java: a split is not added to %s: %s", package, why);
    else if (add) mg_info("java: the split %s is added to %s (split_%s.apk beside its other splits); the app has it from its next start", part->split, package, part->split);
    free(tmp);
    free(to);
    free(dir);
    free(whole);
    free(part);
    free(base);
    free(host);
}

/*
 * appSplits(package): the splits of another app the phone has, by their names, sorted -- the files split_<name>.apk in the
 * folder beside its APK where the shell and the installer keep them (<base>.splits, addSplit) -- which megler.PhoneApps
 * names in that app's PackageInfo and ApplicationInfo, at /data/app/<package>-1/split_<name>.apk (other_apk_find); none for
 * an app in one APK, null when where its APK is, is not known here. Google Play reads them to know which of an app's
 * feature modules it has, and updates it with those (TikTok Lite lost its module df_edit_filter at the first update, issue #6).
 */
N(Native_appSplits)
{
    const char *package = text_of(c->args[0].l);
    char *base = apps_package_ok(package) && strcmp(package, J.package) ? other_apk_base(package, false) : NULL, *dir, **paths = NULL;
    int n, i, k = 0;
    mg_jobj *a;
    c->ret.l = NULL;
    if (!base) return;
    dir = mg_sprintf("%s.splits", base);
    n = mg_apk_list_splits(dir, &paths);
    /* Each path made its split's name in place (split_<name>.apk), or freed when it is no such file; then the names kept. */
    for (i = 0; i < n; i++) {
        const char *slash = strrchr(paths[i], '/');
        char *name = mg_strdup(slash ? slash + 1 : paths[i]);
        size_t len = strlen(name);
        free(paths[i]);
        paths[i] = NULL;
        if (!strncmp(name, "split_", 6) && len > 10 && !strcmp(name + len - 4, ".apk")) {
            memmove(name, name + 6, len - 10);
            name[len - 10] = 0;
            if (split_name_ok(name)) {
                paths[k++] = name;
                continue;
            }
        }
        free(name);
    }
    a = mg_dvm_new_array("[Ljava/lang/String;", k);
    for (i = 0; a && i < k; i++) a->u.oarr.v[i] = mg_dvm_new_string(paths[i]);
    mg_apk_free_list(paths, k);
    c->ret.l = a;
    free(dir);
    free(base);
}
/*
 * setOrientation(requested): how the activity in front wants the screen held, Android's SCREEN_ORIENTATION_* (megler.AppRunner
 * says it as activities come and go and as one calls setRequestedOrientation, "behind" already resolved), to the shell
 * (megler_display_host.orientation) when it changes. The shell turns the screen or gives the app another surface, which
 * comes back as megler_set_surface.
 */
N(Native_setOrientation)
{
    const megler_display_host *d = &J.config->display;
    int requested = c->args[0].i;
    if (mg_atomic_xchg(&J.orientation, requested) == requested) return;
    mg_info("java: the app asks for the screen held %d (Android's SCREEN_ORIENTATION_*)%s", requested,
            d->orientation ? "" : "; the shell takes no such request, and the screen stays as it is");
    if (d->orientation) d->orientation(d->user, requested);
}

/*
 * exit(): the framework calls it when the last activity is gone. The main
 * loop is told to end, and megler.AppRunner.run returns to main_thread below.
 */
/*
 * thrownInService(Throwable t), asked on the thread that threw it (an uncaught exception's handler runs there): the class scope
 * of the service the thread is one of (megler.ServiceClassLoader: Google Play services' code hosted here), else 0. The thread
 * is the service's when the outermost frame of code of an app's own or of a service's -- not of the boot class path's, which
 * every thread starts in -- is the service's: a worker of a pool GmsCore made runs GmsCore's task under the platform's frames.
 * Once the exception's frames have been made StackTraceElements (a handler before printed them), libcore keeps no backtrace:
 * then whose code started the thread says (mg_dvm_thread.owner_scope). Its uncaught exceptions are its process's on Android.
 */
N(Native_thrownInService)
{
    mg_jobj *e = c->args[0].l, *trace;
    const i64 *v;
    i32 n, i;
    if (mg_artvm_routed()) {
        /* Under ART: the outermost frame of an app's or a service's code in ART's backtrace (MeglerThrowableLoader). */
        c->ret.i = e ? mg_dvm_art_scope_of_loader(mg_artvm_throwable_loader(e)) : 0;
        return;
    }
    c->ret.i = mg_dvm_self()->owner_scope;
    if (!e || !g_dvm.f_backtrace || !mg_dvm_is_instance(e, g_dvm.c_throwable)) return;
    trace = mg_dvm_slots(e)[g_dvm.f_backtrace->slot].l;
    if (!trace || trace->kind != MG_J_PRIM_ARRAY || trace->u.arr.etype != 'J') return;
    v = (const i64 *)trace->u.arr.data;
    n = (i32)(trace->u.arr.len / 2);
    for (i = n - 1; i >= 0; i--) {
        const mg_dvm_method *m = (const mg_dvm_method *)(mg_addr)v[2 * i];
        if (!m || !m->cls) continue;
        if (m->cls->scope > 0) { c->ret.i = mg_dvm_scope_root(m->cls->scope); return; }
        if (mg_dvm_class_is_app(m->cls)) { c->ret.i = 0; return; }
    }
}

/* threadNice(int): Process.setThreadPriority for the calling thread (mg_gthread_set_nice). */
N(Native_threadNice) { mg_gthread_set_nice(mg_gthread_self(), c->args[0].i); }
/*
 * threadNiceOf(Thread, int) and threadNiceGet(Thread): Process.setThreadPriority(tid, priority) and getThreadPriority(tid) for
 * another thread of the app's (android.os.Process finds the Thread by its id). Facebook's threads raise its UI thread so
 * (-14), and its UI thread puts a helper of its own in the background and back (19, -2), dozens of times a minute: none of
 * it was done, and the UI thread stayed at the 0 it had put itself back to.
 */
N(Native_threadNiceOf) { c->ret.z = mg_gthread_set_nice_of_host(mg_dvm_host_of_peer(c->args[0].l), c->args[1].i); }
N(Native_threadNiceGet) { c->ret.i = mg_gthread_nice_of_host(mg_dvm_host_of_peer(c->args[0].l), 0); }

static void back_wake(void);

N(Native_exit)
{
    mg_jvalue looper;
    (void)c;
    mg_atomic_xchg(&J.exited, 1);
    /* A Back being waited for (java_back) hears of the end: an app that finishes itself a moment after its Back. */
    back_wake();
    looper.j = 0;
    if (mg_dvm_call_static("android/os/Looper", "getMainLooper", "()Landroid/os/Looper;", NULL, &looper) && looper.l) mg_dvm_call_virtual(looper.l, "quit", "()V", NULL, NULL);
}

/*
 * The phone's Back and what the app did with it (megler_back). The shell's Back waits for the main thread's answer:
 * AppRunner.back says, once the key has been through the app, whether the app went to the back (moveTaskToBack, and
 * Android 12's Back on a task's root activity), ended its last activity, changed what it shows, or none of these; an app
 * of the last kind -- React Native's and Flutter's, whose Back goes on to JavaScript or Dart -- is given quiet_ms more to
 * go to the back from there. When it goes to the back with no Back waiting (later, or by itself), the next Back within
 * five seconds is the system's at once, unless a finger has touched the app since.
 */
enum { BACK_TAKEN = 0, BACK_QUIET = 1, BACK_TO_BACK = 2, BACK_ENDED = 3 };   /* AppRunner.back's answers */
static struct {
    mg_lock lock;
    mg_cond cond;
    volatile i32 ready;                /* 2 once the lock and the condition are made */
    u32 sent;                          /* the last Back sent, by number (never 0: megler_key's Back is 0) */
    u32 answered;                      /* the last one the main thread answered, and how */
    int answer;
    u32 left;                          /* the Back that was being waited for when the app went to the back */
    bool waiting;
    u64 late_ns;                       /* when the app went to the back with no Back waiting; 0: not since the last Back or touch */
} B;

static void back_init(void)
{
    if (B.ready == 2) return;
    if (mg_atomic_cas(&B.ready, 0, 1) == 0) {
        mg_lock_init(&B.lock);
        mg_cond_init(&B.cond);
        mg_atomic_xchg(&B.ready, 2);
        return;
    }
    while (B.ready != 2) mg_thread_yield();
}

static void back_wake(void)
{
    if (B.ready != 2) return;
    mg_lock_acquire(&B.lock);
    mg_cond_broadcast(&B.cond);
    mg_lock_release(&B.lock);
}

/* Native.backDone(seq, answer): what the app did with Back number seq, as AppRunner.back found once it had been through. */
N(Native_backDone)
{
    back_init();
    mg_lock_acquire(&B.lock);
    B.answered = (u32)c->args[0].i;
    B.answer = c->args[1].i;
    mg_cond_broadcast(&B.cond);
    mg_lock_release(&B.lock);
}

/* Native.toBack(): the app went to the back (AppRunner.moveTaskToBack). */
N(Native_toBack)
{
    bool late;
    (void)c;
    back_init();
    mg_lock_acquire(&B.lock);
    late = !B.waiting;
    if (late) B.late_ns = mg_time_monotonic_ns();
    else B.left = B.sent;
    mg_cond_broadcast(&B.cond);
    mg_lock_release(&B.lock);
    if (late) mg_info("java: the app went to the back with no Back waiting: the next Back within five seconds is the system's");
}

N(Native_requestGamepad) {
    mg_run_gamepad_request();
    c->ret.z = mg_run_gamepad_feature();
}
N(Native_gamepadConnected) { c->ret.z = mg_run_gamepad_feature(); }

static const mg_jhle k_native[] = {
    { "megler/Native", "requestGamepad", "()Z", Native_requestGamepad },
    { "megler/Native", "gamepadConnected", "()Z", Native_gamepadConnected },
    { "megler/Native", "log", NULL, Native_log },
    { "megler/Native", "thrownInService", NULL, Native_thrownInService },
    { "megler/Native", "readAsset", NULL, Native_readAsset },
    { "megler/Native", "listAssets", NULL, Native_listAssets },
    { "megler/Native", "assetFd", NULL, Native_assetFd },
    { "megler/Native", "assetDeflated", NULL, Native_assetDeflated },
    { "megler/Native", "assetLength", NULL, Native_assetLength },
    { "megler/Native", "readApkFile", NULL, Native_readApkFile },
    { "megler/Native", "mapApkFile", NULL, Native_mapApkFile },
    { "megler/Native", "readApkResourceTable", NULL, Native_readApkResourceTable },
    { "megler/Native", "addApk", NULL, Native_addApk },
    { "megler/Native", "listApkFiles", NULL, Native_listApkFiles },
    { "megler/Native", "apkFileFd", NULL, Native_apkFileFd },
    { "megler/Native", "apkFileLength", NULL, Native_apkFileLength },
    { "megler/Native", "apkPath", NULL, Native_apkPath },
    { "megler/Native", "appLibraryPaths", NULL, Native_appLibraryPaths },
    { "megler/Native", "art", NULL, Native_art },
    { "megler/Native", "splitPaths", NULL, Native_splitPaths },
    { "megler/Native", "gmsSplitPaths", NULL, Native_gmsSplitPaths },
    { "megler/Native", "setAppClassLoader", NULL, Native_setAppClassLoader },
    { "megler/Native", "nativeLooperPrepare", NULL, Native_looperPrepare },
    { "megler/Native", "nativeLooperPoll", NULL, Native_looperPoll },
    { "megler/Native", "dataDir", NULL, Native_dataDir },
    { "megler/Native", "systemProperty", NULL, Native_systemProperty },
    { "megler/Native", "setSystemProperty", NULL, Native_setSystemProperty },
    { "megler/Native", "externalDir", NULL, Native_externalDir },
    { "megler/Native", "battery", NULL, Native_battery },
    { "megler/Native", "batteryTechnology", NULL, Native_batteryTechnology },
    { "megler/Native", "audioOutput", NULL, Native_audioOutput },
    { "megler/Native", "audioOutputName", NULL, Native_audioOutputName },
    { "megler/Native", "cellular", NULL, Native_cellular },
    { "megler/Native", "network", NULL, Native_network },
    { "megler/Native", "micStart", NULL, Native_micStart },
    { "megler/Native", "micStop", NULL, Native_micStop },
    { "megler/Native", "micRead", NULL, Native_micRead },
    { "megler/Native", "memoryLimit", NULL, Native_memoryLimit },
    { "megler/Native", "memoryInUse", NULL, Native_memoryInUse },
    { "megler/Native", "biometricAvailable", NULL, Native_biometricAvailable },
    { "megler/Native", "biometricVerify", NULL, Native_biometricVerify },
    { "megler/Native", "biometricCancel", NULL, Native_biometricCancel },
    { "megler/Native", "speechVoices", NULL, Native_speechVoices },
    { "megler/Native", "speechSynthesize", NULL, Native_speechSynthesize },
    { "megler/Native", "speechStop", NULL, Native_speechStop },
    { "megler/Native", "audioRoute", NULL, Native_audioRoute },
    { "megler/Native", "mediaVolume", NULL, Native_mediaVolume },
    { "megler/Native", "setMediaVolume", NULL, Native_setMediaVolume },
    { "megler/Native", "packageName", NULL, Native_packageName },
    { "megler/Native", "setProcessName", NULL, Native_setProcessName },
    { "megler/Native", "processScope", NULL, Native_processScope },
    { "megler/Native", "processEnded", NULL, Native_processEnded },
    { "megler/Native", "fdProcess", NULL, Native_fdProcess },
    { "megler/Native", "platformApp", NULL, Native_platformApp },
    { "megler/Native", "adbSettingsChanged", NULL, Native_adbSettingsChanged },
    { "megler/Native", "adbClearKeys", NULL, Native_adbClearKeys },
    { "megler/Native", "gmsPackage", NULL, Native_gmsPackage },
    { "megler/Native", "screenWidth", NULL, Native_screenWidth },
    { "megler/Native", "screenHeight", NULL, Native_screenHeight },
    { "megler/Native", "density", NULL, Native_density },
    { "megler/Native", "screenDpi", NULL, Native_screenDpi },
    { "megler/Native", "setDensityDpi", NULL, Native_setDensityDpi },
    { "megler/Native", "displayRotation", NULL, Native_displayRotation },
    { "megler/Native", "setContentView", NULL, Native_nothing },
    { "megler/Native", "pollInput", NULL, Native_pollInput },
    { "megler/Native", "inputDevices", NULL, Native_inputDevices },
    { "megler/Native", "gamepadAxes", NULL, Native_gamepadAxes },
    { "megler/Native", "pollText", NULL, Native_pollText },
    { "megler/Native", "pollPhone", NULL, Native_pollPhone },
    { "megler/Native", "showKeyboard", NULL, Native_showKeyboard },
    { "megler/Native", "showKeyboardAgain", NULL, Native_showKeyboardAgain },
    { "megler/Native", "systemBars", NULL, Native_systemBars },
    { "megler/Native", "setBrightness", NULL, Native_setBrightness },
    { "megler/Native", "keepScreenAwake", NULL, Native_keepScreenAwake },
    { "megler/Native", "windowKeepsScreenOn", NULL, Native_windowKeepsScreenOn },
    { "megler/Native", "mediaSessionState", NULL, Native_mediaSessionState },
    { "megler/Native", "installApk", NULL, Native_installApk },
    { "megler/Native", "launchApp", NULL, Native_launchApp },
    { "megler/Native", "requestedActivity", NULL, Native_requestedActivity },
    { "megler/Native", "restartAsked", NULL, Native_restartAsked },
    { "megler/Native", "uninstallApp", NULL, Native_uninstallApp },
    { "megler/Native", "backgroundApp", NULL, Native_backgroundApp },
    { "megler/Native", "ipcCreate", NULL, Native_ipcCreate },
    { "megler/Native", "ipcAttach", NULL, Native_ipcAttach },
    { "megler/Native", "ipcReady", NULL, Native_ipcReady },
    { "megler/Native", "ipcSlotTake", NULL, Native_ipcSlotTake },
    { "megler/Native", "ipcSlotGive", NULL, Native_ipcSlotGive },
    { "megler/Native", "ipcSend", NULL, Native_ipcSend },
    { "megler/Native", "ipcReceive", NULL, Native_ipcReceive },
    { "megler/Native", "ipcWatch", NULL, Native_ipcWatch },
    { "megler/Native", "ipcPeer", NULL, Native_ipcPeer },
    { "megler/Native", "ipcClose", NULL, Native_ipcClose },
    { "megler/Native", "permission", NULL, Native_permission },
    { "megler/Native", "pick", NULL, Native_pick },
    { "megler/Native", "pickAnswer", NULL, Native_pickAnswer },
    { "megler/Native", "appsList", NULL, Native_appsList },
    { "megler/Native", "appIcon", NULL, Native_appIcon },
    { "megler/Native", "appActivities", NULL, Native_appActivities },
    { "megler/Native", "appServices", NULL, Native_appServices },
    { "megler/Native", "askClearDataOf", NULL, Native_askClearDataOf },
    { "megler/Native", "askClearCacheOf", NULL, Native_askClearCacheOf },
    { "megler/Native", "appsFile", NULL, Native_appsFile },
    { "megler/Native", "writeAppsFile", NULL, Native_writeAppsFile },
    { "megler/Native", "appResIcon", NULL, Native_appResIcon },
    { "megler/Native", "appInstall", NULL, Native_appInstall },
    { "megler/Native", "addSplit", NULL, Native_addSplit },
    { "megler/Native", "appSplits", NULL, Native_appSplits },
    { "megler/Native", "mediaSessionMetadata", NULL, Native_mediaSessionMetadata },
    { "megler/Native", "setClipboard", NULL, Native_setClipboard },
    { "megler/Native", "getClipboard", NULL, Native_getClipboard },
    { "megler/Native", "share", NULL, Native_share },
    { "megler/Native", "setOrientation", NULL, Native_setOrientation },
    { "megler/Native", "insets", NULL, Native_insets },
    { "megler/Native", "nightMode", NULL, Native_nightMode },
    { "megler/Native", "accentColor", NULL, Native_accentColor },
    { "megler/Native", "paletteTone", NULL, Native_paletteTone },
    { "megler/Native", "dnsServers", NULL, Native_dnsServers },
    { "megler/Native", "vibrate", NULL, Native_nothing },
    { "megler/Native", "openUrl", NULL, Native_openUrl },
    { "megler/Native", "exit", NULL, Native_exit },
    { "megler/Native", "backDone", NULL, Native_backDone },
    { "megler/Native", "toBack", NULL, Native_toBack },
    { "megler/Native", "threadNice", NULL, Native_threadNice },
    { "megler/Native", "threadNiceOf", NULL, Native_threadNiceOf },
    { "megler/Native", "threadNiceGet", NULL, Native_threadNiceGet },
    { "megler/Native", "uptimeNanos", NULL, Native_uptimeNanos },
    { "megler/Native", "frameMark", NULL, Native_frameMark },
    { "megler/Native", "mainStarted", NULL, Native_mainStarted },
    { "megler/Native", "heapBound", NULL, Native_heapBound },
    { "megler/Native", "heapLimitMb", NULL, Native_heapLimitMb },
#ifdef MG_WP81
    { "android/security/net/config/NetworkSecurityTrustManager", "cacheIssuers",
      "(Lcom/android/org/conscrypt/TrustManagerImpl;)V", phone_cache_issuers },
#endif
    { "megler/Native", "startStep", NULL, Native_startStep },
    { "megler/Native", "mainWaitsForMe", NULL, Native_mainWaitsForMe },
    { "megler/Native", "mainStands", NULL, Native_mainStands },
    { "megler/Native", "presentRect", NULL, Native_presentRect },
    { "megler/Native", "checkPartial", NULL, Native_checkPartial },
    { "megler/Native", "flag", NULL, Native_flag },
    { "megler/Native", "listFolder", NULL, Native_listFolder },
    { "megler/Native", "storageThumbnail", NULL, Native_storageThumbnail },
    { "megler/Native", "askClearData", NULL, Native_askClearData },
    { "megler/Native", "askClearCache", NULL, Native_askClearCache },
    { NULL, NULL, NULL, NULL },
};

/* ------------------------------------------- what is not answered yet */

/*
 * The framework's other native classes: web views. Not written here yet. Each
 * of their methods answers zero, false or null, said once in the log for the
 * class, and the framework's own Java makes of that what an app can live with:
 * a web view an empty rectangle. (Databases, megler.Sqlite, are mg_java_sqlite.c;
 * sensors, megler.Sensors, mg_java_sensors.c; sound, megler.Audio,
 * mg_java_audio.c; the decoders behind MediaCodec, megler.MediaCodecNative,
 * mg_java_media.c; OpenGL ES and EGL, mg_java_gl.c and mg_java_gles.c, whose
 * tables are registered after this one: the entries here for their classes are
 * only for a native the framework might declare and they do not bind.)
 */
N(Absent)
{
    /* (The native method's own frame is the top one: its class is what is missing.) The callers say who wanted it. */
    static const mg_dvm_class *said[16];
    static volatile i32 nsaid;
    const mg_dvm_frame *f = mg_dvm_self()->top, *up;
    const mg_dvm_class *cls = f && f->m ? f->m->cls : NULL;
    char who[500];
    size_t k = 0;
    int n, i;
    c->ret.j = 0;
    /* Once for each class, whoever asks. (Two threads asking at the same moment may each say it.) */
    for (i = 0; i < nsaid && i < (int)MG_COUNT(said); i++)
        if (said[i] == cls) return;
    i = mg_atomic_add(&nsaid, 1) - 1;
    if (i < (int)MG_COUNT(said)) said[i] = cls;
    who[0] = 0;
    for (up = f ? f->prev : NULL, n = 0; up && n < 5 && k + 120 < sizeof(who); up = up->prev, n++)
        k += (size_t)snprintf(who + k, sizeof(who) - k, "%s%s.%s", n ? " < " : "", up->m->cls->name, up->m->name);
    mg_warn("java: %s is not there yet: its native methods answer nothing (first asked by %s)", cls ? cls->name : "a class of the framework", who[0] ? who : "the layer");
}
static const mg_jhle k_absent[] = {
    { "megler/Web", NULL, NULL, Absent },
    { "megler/EGLNative", NULL, NULL, Absent },
    { "android/opengl/GLES10", NULL, NULL, Absent },
    { "android/opengl/GLES10Ext", NULL, NULL, Absent },
    { "android/opengl/GLES11", NULL, NULL, Absent },
    { "android/opengl/GLES11Ext", NULL, NULL, Absent },
    { "android/opengl/GLES20", NULL, NULL, Absent },
    { "android/opengl/GLES30", NULL, NULL, Absent },
    { "android/opengl/GLES31", NULL, NULL, Absent },
    { "android/opengl/GLES32", NULL, NULL, Absent },
    { NULL, NULL, NULL, NULL },
};

/* ------------------------------------------------------------ the screen */

/* The time each thread has spent in present: the frame meter's. */
static MG_THREAD_LOCAL u64 t_present_ns;
/* Native.presentRect: what the next present on this thread changed, left, top, right, bottom; right 0: not said, all of it. */
static MG_THREAD_LOCAL i32 t_part[4];

N(Native_presentRect)
{
    int i;
    for (i = 0; i < 4; i++) t_part[i] = c->args[i].i;
}

/* The same, said by the render thread for a frame it is about to show (mg_java_gfx.c, Gfx.frame). */
static void present_part(const i32 part[4])
{
    int i;
    for (i = 0; i < 4; i++) t_part[i] = part[i];
}

/*
 * A picture of the whole window to the shell, of which `part` (left, top, right, bottom) changed; part[2] 0: all of it.
 * The views' (present, below) and, once the app draws with EGL on a view, the window composed of the views and the GL
 * frames (mg_java_gl.c), on the main thread and on the threads that swap, one call at a time.
 */
static void show(const void *pixels, int width, int height, int stride, const i32 part[4])
{
    if (part[2] > part[0] && part[3] > part[1] && J.config->window.present_pixels_part)
        J.config->window.present_pixels_part(J.config->window.user, pixels, width, height, stride, part[0], part[1], part[2] - part[0], part[3] - part[1]);
    else if (J.config->window.present_pixels)
        J.config->window.present_pixels(J.config->window.user, pixels, width, height, stride);
}

/* Gfx.present: the window's views, drawn. The shell is handed the picture; a frame is counted either way, so that a run with no shell can be followed. */
static void present(void *user, const void *pixels, int width, int height, int stride)
{
    u64 started;
    (void)user;
    if (!pixels) return;
    started = mg_time_monotonic_ns();
    if (!mg_java_gl_views(pixels, width, height, stride, t_part)) show(pixels, width, height, stride, t_part);
    t_part[0] = t_part[1] = t_part[2] = t_part[3] = 0;
    mg_run_count_frame();
    mg_atomic_add(&J.stats.frames, 1);
    t_present_ns += mg_time_monotonic_ns() - started;
}

/*
 * Gfx.present, the window's views, shown by the shell from its own picture of the canvas that draws them, without the memory
 * (megler_gfx_host.present): what mg_java_gfx.c tries before it brings the memory up to date. Not while OpenGL frames are
 * composed under the views, which needs the views' memory; and false when the shell cannot, the memory's way then following.
 */
static bool present_canvas(void *user, void *canvas, int width, int height)
{
    u64 started;
    bool shown;
    (void)user;
    if (!J.config->gfx.present || !mg_java_gl_views_shown()) return false;
    started = mg_time_monotonic_ns();
    if (t_part[2] > t_part[0] && t_part[3] > t_part[1])
        shown = J.config->gfx.present(J.config->gfx.user, canvas, t_part[0], t_part[1], t_part[2] - t_part[0], t_part[3] - t_part[1]);
    else
        shown = J.config->gfx.present(J.config->gfx.user, canvas, 0, 0, width, height);
    if (!shown) return false;
    t_part[0] = t_part[1] = t_part[2] = t_part[3] = 0;
    mg_run_count_frame();
    mg_atomic_add(&J.stats.frames, 1);
    t_present_ns += mg_time_monotonic_ns() - started;
    return true;
}

void mg_java_get_stats(mg_java_stats *out) { *out = J.stats; }

const struct mg_zip *mg_java_apk(int number)
{
    const mg_zip *z;
    if (number < 0 || number >= MAX_APKS) return NULL;
    mg_lock_acquire(&J.lock);
    z = J.apk_open[number] ? &J.apk[number] : NULL;
    mg_lock_release(&J.lock);
    return z;
}

static bool g_check_partial;
void mg_java_check_partial(bool on) { g_check_partial = on; }
N(Native_checkPartial) { c->ret.z = g_check_partial; }

/* ------------------------------------------------------- the frame meter */

/*
 * Where the main thread's time goes while the app draws, from the core's side and in summed counters: nothing is logged per
 * call or per frame. megler.ViewRoot.doFrame (overlaid for this) calls Native.frameMark(1) as a frame begins with its measure
 * and layout, frameMark(2) as its draw traversal begins and frameMark(3, pixels drawn) as it ends. At each mark the main
 * thread's clock, its time in the shell's drawing (mg_java_gfx_host_ns), in handing pictures over (present, above), in
 * Object.wait and Thread.sleep, in native methods, allocating and waiting for monitors, and its instructions
 * (mg_dvm_thread_costs) are read, and what passed since the mark before
 * goes to the part of the frame it was spent in: between frames (input, messages, and waiting for them), measure and
 * layout, the draw traversal. A line every five seconds while the app draws; at its end the last of them and one for the
 * whole run. docs/JAVA.md ("The frame meter") says what each figure is.
 */
enum { PART_BETWEEN, PART_LAYOUT, PART_DRAW, PARTS };

typedef struct {
    u64 wall, host, present, waited, executed, native, natives, alloc, allocs, blocked;
} meter_sum;

typedef struct {
    u64 started, all_executed, object_bytes; /* at the beginning: the clock, every thread's instructions, the objects made */
    u64 collections, collecting_ns;          /* and the collector's count and time (mg_dvm_gc_totals) */
    u32 frames, drawn;
    u64 longest, redrawn;                    /* the longest frame from mark 1 to mark 3; pixels drawn */
    meter_sum part[PARTS];
} meter_window;

static struct {
    const mg_dvm_thread *thread;             /* the main thread, at its first mark; NULL: no frame yet */
    meter_sum last;                          /* the readings at the last mark (wall: the clock) */
    int part;                                /* where the time since the last mark goes */
    u64 frame_started;
    meter_window window, run;
} M;

#define METER_EVERY_NS 5000000000ull

static void meter_read(meter_sum *r)
{
    r->wall = mg_time_monotonic_ns();
    r->host = mg_java_gfx_host_ns();
    mg_dvm_costs c;
    r->present = t_present_ns;
    mg_dvm_thread_costs(&c);
    r->executed = c.executed;
    r->waited = c.waited_ns;
    r->native = c.native_ns;
    r->natives = c.natives;
    r->alloc = c.alloc_ns;
    r->allocs = c.allocs;
    r->blocked = c.blocked_ns;
}

static void meter_start(meter_window *w, u64 now)
{
    mg_dvm_stats s;
    memset(w, 0, sizeof(*w));
    mg_dvm_get_stats(&s);
    w->started = now;
    w->all_executed = mg_dvm_executed_all();
    w->object_bytes = s.object_bytes;
    mg_dvm_gc_totals(&w->collections, &w->collecting_ns);
}

/* What has passed since the last mark, to the part it was spent in, in the window and in the run. */
static void meter_advance(const meter_sum *now)
{
    meter_window *w[2];
    int i;
    w[0] = &M.window;
    w[1] = &M.run;
    for (i = 0; i < 2; i++) {
        meter_sum *p = &w[i]->part[M.part];
        p->wall += now->wall - M.last.wall;
        p->host += now->host - M.last.host;
        p->present += now->present - M.last.present;
        p->waited += now->waited - M.last.waited;
        p->executed += now->executed - M.last.executed;
        p->native += now->native - M.last.native;
        p->natives += now->natives - M.last.natives;
        p->alloc += now->alloc - M.last.alloc;
        p->allocs += now->allocs - M.last.allocs;
        p->blocked += now->blocked - M.last.blocked;
    }
    M.last = *now;
}

static double per_frame_ms(u64 ns, u32 frames) { return frames ? (double)ns / 1e6 / frames : 0; }

/*
 * The threads by their names, with the numbers in them made '#' ("pool-#-thread-#"), how many of each: the runtime's by
 * their java.lang.Thread's, and the app's native threads by theirs (pthread_setname_np, prctl), those native code gave
 * one. World of Tanks Blitz had 211 threads the core started and the runtime 161 when it ended on 0.1.0.843, a stack of
 * addresses each, and nothing said whose: its own, Chromium's (the WebView of its ads), Google Play services' in its
 * process (their modules' boot work: the flag gms-no-boot).
 */
#define NAME_GROUPS 96
typedef struct name_groups {
    struct { char name[28]; u32 count; } g[NAME_GROUPS];
    u32 n, all, unnamed, more;
} name_groups;

static void name_counted(name_groups *k, const char *name)
{
    char key[28];
    size_t i = 0, j;
    if (!name[0]) {
        k->unnamed++;
        return;
    }
    k->all++;
    /* (Quoted as the runtime says a name: the quotes left out; each run of digits one '#'.) */
    if (*name == '"') name++;
    for (; *name && *name != '"' && i + 1 < sizeof(key); name++) {
        if (*name >= '0' && *name <= '9') {
            if (i && key[i - 1] == '#') continue;
            key[i++] = '#';
        } else {
            key[i++] = *name;
        }
    }
    key[i] = 0;
    for (j = 0; j < k->n && strcmp(k->g[j].name, key); j++) {}
    if (j == k->n) {
        if (k->n == NAME_GROUPS) {
            k->more++;
            return;
        }
        memcpy(k->g[j].name, key, i + 1);
        k->g[j].count = 0;
        k->n++;
    }
    k->g[j].count++;
}

static void runtime_named(const char *name, bool attached, void *user)
{
    (void)attached;
    name_counted((name_groups *)user, name);
}

static void native_named(mg_gthread *t, void *user)
{
    char name[sizeof(t->name)];
    /* (Copied whole first: its own thread may name it again meanwhile.) */
    memcpy(name, t->name, sizeof(name));
    name[sizeof(name) - 1] = 0;
    name_counted((name_groups *)user, name);
}

/* The groups with the most threads, the most first, up to `most`: "30 pool-#-thread-#, 12 GoogleApiHandler". */
static void name_groups_said(name_groups *k, int most, char *out, size_t cap)
{
    size_t at = 0;
    int i;
    out[0] = 0;
    for (i = 0; i < most && at + 40 < cap; i++) {
        u32 j, best = k->n;
        for (j = 0; j < k->n; j++)
            if (k->g[j].count && (best == k->n || k->g[j].count > k->g[best].count)) best = j;
        if (best == k->n) break;
        at += (size_t)snprintf(out + at, cap - at, "%s%u %s", i ? ", " : "", (unsigned)k->g[best].count, k->g[best].name);
        k->g[best].count = 0;
    }
}

bool mg_java_threads_by_name(char *out, size_t cap)
{
    /* (Not on the stack: 6 KB.) */
    name_groups *groups = (name_groups *)calloc(2, sizeof(name_groups));
    char java_said[600], native_said[600];
    if (!groups) return false;
    mg_dvm_thread_names(runtime_named, &groups[0]);
    mg_gthreads_each(native_named, &groups[1]);
    name_groups_said(&groups[0], 14, java_said, sizeof(java_said));
    name_groups_said(&groups[1], 14, native_said, sizeof(native_said));
    snprintf(out, cap, "the runtime's %u: %s; the app's native threads native code named %u (%u not named; those native code attached "
             "to the runtime are among both): %s", (unsigned)(groups[0].all + groups[0].unnamed), java_said[0] ? java_said : "none",
             (unsigned)groups[1].all, (unsigned)groups[1].unnamed, native_said[0] ? native_said : "none");
    free(groups);
    return true;
}

/*
 * Whose a private allocation of the process is, as the core knows it (mg_host_address_census, "addresses by kind"): the Java
 * heap's arenas; an app's mapping by the library that made it, Go's runtime among them (mg_mmap_whose); a native library's
 * image; the runtime's frame stacks; the threads' stacks for system calls; or NULL, not known. A library's image is named
 * as the library, a name kept for it (the census tells owners apart by their names' pointers): on the census's thread.
 */
static struct { const mg_lib *lib; char name[80]; } g_image_names[24];
static u32 g_nimage_names;

static MG_HOSTCB const char *address_whose(const void *base, size_t size)
{
    const char *mapping;
    mg_lib *lib;
    u32 i;
    if (mg_dvm_heap_arena_at(base)) return "the Java heap's arenas";
    if (mg_dvm_meta_chunk_at(base)) return "the runtime's tables";
    if ((mapping = mg_big_whose(base)) != NULL) return mapping;
    if (mg_stack_region_has(base)) return "the threads' stacks' region";
    if ((mapping = mg_mmap_whose(base)) != NULL) return mapping;
    if ((lib = mg_ld_lib_of(base)) != NULL) {
        for (i = 0; i < g_nimage_names && g_image_names[i].lib != lib; i++) {}
        if (i == g_nimage_names) {
            if (i == MG_COUNT(g_image_names)) return "native libraries' images";
            g_image_names[i].lib = lib;
            snprintf(g_image_names[i].name, sizeof(g_image_names[i].name), "%s's image", mg_ld_lib_name(lib));
            g_nimage_names++;
        }
        return g_image_names[i].name;
    }
    if (mg_dvm_frames_in(base, size)) return "the runtime's frame stacks";
    if (mg_tls_syscall_stack_in(base, size)) return "stacks for system calls";
    return NULL;
}

/* Whose an allocation is on the address map (mg_host_address_map): a view of the app's by the library that mapped it, or as the census has it. */
static MG_HOSTCB const char *map_whose(const void *base, size_t size)
{
    const char *view = mg_mmap_view_whose(base);
    return view ? view : address_whose(base, size);
}

/*
 * The memory's lines: what the process holds and what holds its addresses, and the JIT's work. They walk the whole address
 * space (VirtualQuery) and every thread: some 300 ms of the main thread every five seconds when the frames line said them,
 * the frame meter (Native.frameMark) 6% of Yandex Maps' main thread (package 530). Said every ten seconds by the sampler's
 * thread (hot_main), and once at the run's end.
 */
static void meter_census(void)
{
    u64 process = mg_mem_usage();
    // On Windows the per-owner census already walks the entire process.
    // Use its totals here, keeping the independent low-memory poll fresh.
    mg_host_address_kinds k = {0};
    const bool have_census = process && mg_host_address_census(&k, address_whose);
    mg_dvm_stats s;
    char mem[1500];
    mg_dvm_get_stats(&s);
    mem[0] = 0;
    if (process) {
        /* And the parts of it the core can name: the Java heap's memory, the DEX files, what madvise has given back. */
        mg_dvm_heap_info hi;
        u64 dex_read = 0, dex_viewed = 0, given = 0, again = 0, anon = 0, files = 0, cached = 0, text = 0, text_filled = 0, text_shared = 0;
        u32 caches = 0, compactions = 0, dex_out_files = 0;
        u64 dex_left_out = 0, dex_copied = 0, bitmap_bytes = 0, big_bytes = 0;
        u32 bitmaps = 0, bigs;
        char code[160], commit[120], compacted[64], dex_out[120], fitted[80];
        u64 commit_private = 0, commit_shared = 0, compacted_bytes = 0;
        mg_dvm_heap_stats(&hi);
        /* (Their code and read-only data, in sections their copies share and filled as touched, ld/mg_ld_text.c: not in the line's own memory.) */
        mg_ld_text_totals(&text, &text_filled, &text_shared);
        code[0] = 0;
        if (text)
            snprintf(code, sizeof(code), ", and their code and read-only data %u MB filled of %u MB, %u MB more mapped by their copies in other scopes",
                     (unsigned)(text_filled >> 20), (unsigned)(text >> 20), (unsigned)(text_shared >> 20));
        mg_dvm_dex_memory(&dex_read, &dex_viewed);
        /* (And the bitmaps' pixels, and the core's big blocks at the top of the addresses: mg_base.c, "big blocks".) */
        mg_java_gfx_stats(&bitmap_bytes, &bitmaps);
        bigs = mg_big_count(&big_bytes);
        mg_mmap_given_back(&given, &again);
        mg_mmap_usage(&anon, &files);
        /* (And what the threads that allocate fast keep of the blocks they freed, for their next: mg_libc_mem.c, "each thread's cache".) */
        mg_g_malloc_caches(&caches, &cached);
        /*
         * (And its commit charge as Windows counts it, where the host says it: Windows 10 Mobile has no pagefile, and what an
         * app commits -- its own, and the sections it made, which Windows charges to it -- is what it may use.)
         */
        commit[0] = 0;
        if (mg_mem_commit_charge(&commit_private, &commit_shared)) {
            if (commit_shared != (u64)-1)
                snprintf(commit, sizeof(commit), "commit %u MB private and %u MB of the sections it made; ", (unsigned)(commit_private >> 20),
                         (unsigned)(commit_shared >> 20));
            else
                snprintf(commit, sizeof(commit), "commit %u MB private; ", (unsigned)(commit_private >> 20));
        }
        /* (And what the collector's compactions moved so far to empty arenas: mg_dvm_gc.c, "the compaction".) */
        compacted[0] = 0;
        mg_dvm_gc_compacted(&compactions, &compacted_bytes);
        if (compactions)
            snprintf(compacted, sizeof(compacted), ", %u compactions so far moving %.1f MB", (unsigned)compactions, (double)compacted_bytes / 1048576.0);
        /* (And the code left out of their views, the addresses of which are free, with the copies made of it: mg_dvm_dex.c.) */
        dex_out[0] = 0;
        mg_dvm_dex_code_out(&dex_left_out, &dex_copied, &dex_out_files);
        if (dex_out_files)
            snprintf(dex_out, sizeof(dex_out), " (%u of them without their code: %u MB left out, %u MB of it copied for the methods linked)",
                     (unsigned)dex_out_files, (unsigned)(dex_left_out >> 20), (unsigned)(dex_copied >> 20));
        /* (And how many of the arenas are in the smaller free stretches, not at the bottom of the largest: mg_dvm_heap.c, arena_fitted.) */
        fitted[0] = 0;
        if (hi.fitted) snprintf(fitted, sizeof(fitted), " (%u of them in free stretches smaller than the largest)", (unsigned)hi.fitted);
        snprintf(mem, sizeof(mem), "the process %u MB (%sthe heap's blocks %u MB in %u arenas of 1 MB%s, %u given back so far%s, and large objects "
                 "%u MB; DEX files %u MB in memory, %u MB viewed in their APKs%s; native libraries %u MB%s; the app's malloc %u MB, and %u KB of "
                 "freed blocks in %u threads' caches; the app's mappings %u MB anonymous and %u MB of files; %u MB given back with madvise, %u MB "
                 "of it touched again; the bitmaps' pixels %u MB in %u, %u MB of the core's in %u big blocks at the top of the addresses)",
                 (unsigned)(process >> 20), commit,
                 (unsigned)(hi.reserved >> 20), (unsigned)hi.arenas, fitted, (unsigned)hi.released, compacted,
                 (unsigned)(hi.large_bytes >> 20), (unsigned)(dex_read >> 20), (unsigned)(dex_viewed >> 20), dex_out, (unsigned)(mg_ld_image_bytes() >> 20), code,
                 (unsigned)(mg_g_malloc_bytes() >> 20), (unsigned)(cached >> 10), (unsigned)caches, (unsigned)(anon >> 20), (unsigned)(files >> 20),
                 (unsigned)(given >> 20), (unsigned)(again >> 20), (unsigned)(bitmap_bytes >> 20), (unsigned)bitmaps, (unsigned)(big_bytes >> 20),
                 (unsigned)bigs);
        /*
         * And the addresses: a 32-bit process has 2 GB of them, and what the next allocation needs is a stretch of them free,
         * whoever makes it. Yandex Maps ran out of them with 1.2 GB of its 2 GB of memory used, and the shell's own drawing
         * failed first (package 489); its memory line had not said so.
         */
        {
            u32 free_mb = 0, largest = 0, reserved = 0, committed = 0;
            size_t used = strlen(mem);
            const bool totals = have_census && k.has_space;
            if (totals) {
                free_mb = k.free_mb;
                largest = k.largest_free_mb;
                reserved = k.reserved_mb;
                committed = k.committed_mb;
            }
            if (totals || mg_host_address_space(&free_mb, &largest, &reserved, &committed)) {
                u32 reserves = 0;
                const u32 held = mg_host_reserve_held(&reserves);
                snprintf(mem + used, sizeof(mem) - used, "; addresses %u MB free (the largest stretch %u), %u reserved, %u committed", (unsigned)free_mb,
                         (unsigned)largest, (unsigned)reserved, (unsigned)committed);
                /* (Of what is reserved, the reserves of addresses kept for an allocation that finds no room: mg_host.h.) */
                used = strlen(mem);
                if (held) snprintf(mem + used, sizeof(mem) - used, " (%u MB of it kept in reserve, %u stretch%s)", (unsigned)held, (unsigned)reserves,
                                   reserves == 1 ? "" : "es");
                /* (Under ART, the heap's growth limit and its tail, kept for the heap or the system's: artvm/mg_artvm.c, "the heap's
                   tail". Its next check clamps it where the largest stretch is this short.) */
                if (mg_artvm_routed()) {
                    if (largest < 24) mg_artvm_heap_short("the largest free stretch under 24 MB");
                    used = strlen(mem);
                    mg_artvm_heap_said(mem + used, sizeof(mem) - used);
                }
            }
        }
        /* And the machine's free memory, by which the collector sizes its budget (mg_dvm_gc.c, memory_pressed). */
        {
            const u64 available = mg_mem_available();
            size_t used = strlen(mem);
            if (available) snprintf(mem + used, sizeof(mem) - used, "; the machine %u MB free", (unsigned)(available >> 20));
        }
        /*
         * And under ART, the bridge's handles of the objects Megler's natives were handed (artvm/mg_artvm.c): each live one
         * holds a weak global reference, of which ART allows 51200 (Spotify ended so on 0.1.0.937).
         */
        if (mg_artvm_routed()) {
            u32 handles = 0, strong = 0, weak = 0, released = 0;
            size_t used = strlen(mem);
            mg_artvm_handle_counts(&handles, &strong, &weak, &released);
            snprintf(mem + used, sizeof(mem) - used, "; ART: %u handles (%u strong), %u weak global references, %u unused strings and arrays let go of",
                     (unsigned)handles, (unsigned)strong, (unsigned)weak, (unsigned)released);
        }
    }
    /* Its own line, which the frames line had no room left for. */
    if (mem[0]) mg_info("java: memory: %s", mem);
    /* And the bitmaps' region (mg_base.c), where there is one: what of it is in use, and how many went past it. */
    {
        u64 used = 0, size = 0, largest = 0;
        u32 blocks = 0, past = 0;
        if (mg_big_region_stats(&used, &size, &blocks, &past, &largest))
            mg_info("java: memory: the bitmaps' region %u MB in use of %u in %u blocks, its largest free run %u MB; %u went past it so far",
                    (unsigned)(used >> 20), (unsigned)(size >> 20), (unsigned)blocks, (unsigned)(largest >> 20), (unsigned)past);
    }
    /*
     * And the threads' stacks' region (mg_base.c), where there is one to have: its pieces at the top of the addresses, what of
     * them the stacks take now and the most they have, and the stacks that went past it to Windows' own at the bottom.
     */
    {
        mg_stack_region_info r;
        if (mg_stack_region_stats(&r))
            mg_info("java: memory: the threads' stacks' region %u MB in %u pieces (%u MB at most), its stacks %u MB in %u now, %u MB at the "
                    "most so far, its largest free run %u KB; %u stacks given out from it so far, %u went past it, %u pieces released, "
                    "%u times no piece to be had (keeping %u MB free)",
                    (unsigned)(r.reserved >> 20), (unsigned)r.pieces, (unsigned)r.size_mb, (unsigned)(r.used >> 20), (unsigned)r.stacks,
                    (unsigned)(r.most >> 20), (unsigned)(r.largest_free >> 10), (unsigned)r.given, (unsigned)r.past, (unsigned)r.released,
                    (unsigned)r.declined, (unsigned)r.keep_mb);
    }
    /*
     * And once a minute, the app's mappings by file and by the library that made them (bionic/mg_libc_mem.c, mg_mmap_census):
     * what the census by kind calls "libart.so's mappings" -- 816 MB of Facebook's 2 GB under ART on 0.1.0.938.
     */
    if (process) {
        static u64 census_at;
        const u64 now = mg_time_monotonic_ns();
        if (!census_at || now - census_at >= 60000000000ull) {
            char maps[1400];
            census_at = now;
            mg_mmap_census(maps, sizeof(maps));
            if (maps[0]) mg_info("java: memory: the app's mappings, the largest: %s", maps);
            /* (And the threads' stacks by how deep each was used: what ART's 1 MB more for each is spent on, bionic/mg_bionic.c.) */
            mg_stacks_census(maps, sizeof(maps));
            if (maps[0]) mg_info("java: memory: %s", maps);
        }
    }
    /* And the libraries whose code is filled as touched or shared, the largest first: how much of each is filled, by how many copies. */
    if (process) {
        char libs[600];
        if (mg_ld_text_describe(libs, sizeof(libs))) mg_info("java: memory: libraries' code: %s", libs);
    }
    /* And who made the app's malloc's blocks since the last line, and of what sizes, when that was 8 MB or more (mg_libc_mem.c, made_marked). */
    if (process) {
        char made[800];
        if (mg_g_malloc_made(made, sizeof(made), (u64)8 << 20)) mg_info("java: memory: the app's malloc: %s", made);
    }
    /* And under the flag address-map, the whole map once a minute (host/mg_host_win32.c, mg_host_address_map). */
    {
        static int flagged = -1;
        static u64 said_at;
        const u64 now = mg_time_monotonic_ns();
        if (flagged < 0) flagged = mg_flag("address-map") ? 1 : 0;
        if (flagged && process && (!said_at || now - said_at >= 60000000000ull)) {
            said_at = now;
            mg_host_address_map("asked for by the flag address-map", true);
        }
    }
    /*
     * And what holds the addresses, by kind (mg_host_address_census): of the private memory, in allocations of which sizes
     * most of it is; the threads (each with its stack, 1 MB of addresses, and the runtime's with a frame stack besides); what
     * the runtime's tables and classes take of the heap; and the graphics processor's own memory as DXGI says it. A host
     * stack is committed whole for Android code (mg_thread_whole_stack), so it is memory, not only addresses. Where the
     * memory line's parts do not add up, this says where the rest is.
     */
    if (process) {
        u32 gpu_used = 0, gpu_budget = 0, threads = 0, attached = 0;
        u64 frames = 0, c_reserved = 0, c_peak = 0;
        char sizes[700], chunks[100];
        int i, o;
        if (have_census) {
            sizes[0] = 0;
            /* Each size with whose its allocations are: "599 of 1024 KB (the Java heap's arenas 420, thread stacks 170, others 9)". */
            for (i = 0; i < k.nsizes; i++) {
                size_t used = strlen(sizes);
                snprintf(sizes + used, sizeof(sizes) - used, "%s%u of %u KB", i ? ", " : "", (unsigned)k.sizes[i].count, (unsigned)k.sizes[i].kb);
                for (o = 0; o < MG_ADDRESS_OWNERS && k.sizes[i].by[o].count; o++) {
                    const char *whose = k.sizes[i].by[o].whose ? k.sizes[i].by[o].whose : "others";
                    used = strlen(sizes);
                    if (k.sizes[i].by[o].count == k.sizes[i].count)
                        snprintf(sizes + used, sizeof(sizes) - used, " (%s)", whose);
                    else
                        snprintf(sizes + used, sizeof(sizes) - used, "%s%s %u", o ? ", " : " (", whose, (unsigned)k.sizes[i].by[o].count);
                }
                if (o && k.sizes[i].by[0].count != k.sizes[i].count) {
                    used = strlen(sizes);
                    snprintf(sizes + used, sizeof(sizes) - used, ")");
                }
            }
            mg_egl_gpu_memory(&gpu_used, &gpu_budget);
            mg_dvm_thread_census(&threads, &attached, &frames, &c_reserved, &c_peak);
            /* (Where the runtime's tables are laid in chunks of its own, mg_dvm_dex.c: how many, and how many in the smaller free stretches.) */
            chunks[0] = 0;
            if (s.meta_chunks)
                snprintf(chunks, sizeof(chunks), ", in %u chunks of 1 MB of its own (%u in free stretches smaller than the largest)",
                         (unsigned)s.meta_chunks, (unsigned)s.meta_chunks_fitted);
            mg_info("java: addresses by kind: the program and its DLLs %u MB, views of files and shared memory %u MB, private memory %u MB "
                    "committed and %u reserved, the most of it in allocations of %s; threads the core started %u, the runtime's %u (%u of "
                    "them attached by native code), their frame stacks %u MB and their host stacks %u MB (the deepest used %u KB); the "
                    "runtime's tables and classes %u MB (classes %u, methods %u, fields %u, vtables %u, the DEX files' tables %u (their caches %u), names %u, those of "
                    "files not viewed yet %u%s); "
                    "the graphics processor's memory %u MB of %u",
                    (unsigned)k.images_mb, (unsigned)k.views_mb, (unsigned)k.private_mb, (unsigned)k.private_reserved_mb, sizes[0] ? sizes : "none",
                    (unsigned)mg_thread_live_count(), (unsigned)threads, (unsigned)attached, (unsigned)(frames >> 20), (unsigned)(c_reserved >> 20),
                    (unsigned)(c_peak >> 10), (unsigned)(s.meta_bytes >> 20), (unsigned)(s.meta_classes >> 20), (unsigned)(s.meta_methods >> 20),
                    (unsigned)(s.meta_fields >> 20), (unsigned)(s.meta_vtables >> 20), (unsigned)(s.meta_dex >> 20), (unsigned)(s.meta_dex_caches >> 20), (unsigned)(s.meta_names >> 20),
                    (unsigned)(s.meta_pools >> 20), chunks, (unsigned)gpu_used, (unsigned)gpu_budget);
            {
                /* And the threads by name (mg_java_threads_by_name). */
                char names[1300];
                if (mg_java_threads_by_name(names, sizeof(names))) mg_info("java: threads by name: %s", names);
            }
            {
                /*
                 * And the views, by whose they are, where the core can tell: X's 758 log had 467 MB of views at its end and
                 * said only that 294 of them were its DEX files'. What is left is Windows' own (DirectWrite's fonts, the
                 * graphics driver's, its locale tables) and the shell's.
                 */
                u64 dex_read = 0, dex_viewed = 0, boot = mg_dvm_boot_viewed(), apk_files = (u64)(u32)g_apk_viewed_kb << 10, shm = 0, files = 0;
                u64 text = 0, text_filled = 0, text_shared = 0, known;
                mg_dvm_dex_memory(&dex_read, &dex_viewed);
                mg_mmap_view_usage(&shm, &files);
                mg_ld_text_totals(&text, &text_filled, &text_shared);
                known = dex_viewed + boot + apk_files + shm + files + text + text_shared;
                mg_info("java: of the views: the DEX files of APKs %u MB, the boot class path's %u, files viewed where they lie in their APKs "
                        "(resource tables) %u, the libraries' code shared or filled as touched %u, the app's shared memory %u and its files "
                        "%u; the rest %u MB (Windows' own and the shell's: fonts, the graphics driver's)",
                        (unsigned)(dex_viewed >> 20), (unsigned)(boot >> 20), (unsigned)(apk_files >> 20), (unsigned)((text + text_shared) >> 20),
                        (unsigned)(shm >> 20), (unsigned)(files >> 20),
                        (unsigned)(((u64)k.views_mb << 20) > known ? (((u64)k.views_mb << 20) - known) >> 20 : 0));
            }
            {
                /* And the reserved, by whose it is, where the core can tell: what is left is the stacks and the DLLs' own. */
                u64 frames_reserved = 0, frames_committed = 0, deepest = 0, spanned = 0, mapped_reserved = 0, libs_reserved = mg_ld_reserved_bytes(), known;
                u32 followed = 0, lined_up = 0, passed = 0, reserves = 0;
                /*
                 * (And the reserves of addresses kept for an allocation that finds no room, mg_host.h: reserved and never
                 * committed, they were 96 MB of the 234 the line called the rest in Facebook's log of 0.1.0.881.)
                 */
                const u64 held = (u64)mg_host_reserve_held(&reserves) << 20;
                mg_dvm_frame_census(&frames_reserved, &frames_committed, &deepest);
                mg_g_mapped_addresses(&spanned, &mapped_reserved);
                mg_mmap_hints(&followed, &lined_up, &passed);
                known = (frames_reserved - frames_committed) + mapped_reserved + libs_reserved + ((u64)k.others_1mb_reserved_mb << 20) + held;
                /*
                 * (And of the mappings' the addresses the app unmapped in pieces, and how the addresses it asked for were taken.
                 * And the allocations of 1 MB no one else has: the segment heap's segments on the phone, where what the host's
                 * malloc and the app's freed stays reserved, the heap's alone -- World of Tanks Blitz's 229 MB more reserved in
                 * its last three seconds on 0.1.0.843, which nothing said whose.)
                 */
                mg_info("java: of the private memory reserved and not committed: the frame stacks' %u MB (of the %u MB their segments reserve; "
                        "the deepest thread's frames %u KB now), the app's mappings' %u MB (of the %u MB they span, %u MB of it unmapped by the "
                        "app and kept until the rest goes, %u MB given back a megabyte at a time so far; addresses asked for followed %u times, "
                        "taken for how to line up %u, neither %u), "
                        "its libraries' %u MB, the heap's %u MB (of its %u segments of 1 MB, where they are the segment heap's: what the host's "
                        "malloc and the app's freed there), the reserves of addresses %u MB (in %u), the rest %u MB (thread stacks, the shell's and "
                        "the system's DLLs')",
                        (unsigned)((frames_reserved - frames_committed) >> 20), (unsigned)(frames_reserved >> 20), (unsigned)(deepest >> 10),
                        (unsigned)(mapped_reserved >> 20), (unsigned)(spanned >> 20), (unsigned)(mg_mmap_kept_unmapped() >> 20),
                        (unsigned)(mg_mmap_pieces_given() >> 20), (unsigned)followed,
                        (unsigned)lined_up, (unsigned)passed, (unsigned)(libs_reserved >> 20), (unsigned)k.others_1mb_reserved_mb,
                        (unsigned)k.others_1mb, (unsigned)(held >> 20), (unsigned)reserves,
                        (unsigned)(((u64)k.private_reserved_mb << 20) > known ? (((u64)k.private_reserved_mb << 20) - known) >> 20 : 0));
            }
        }
    }
    {
        /* The JIT's work (mg_dvm_jit.c): how much of the app runs compiled, and what its code takes. */
        mg_dvm_jit_stats j;
        mg_dvm_jit_census(&j);
        if (j.methods || j.refused)
            mg_info("java: the JIT: %u methods compiled (%u of them waiting for their page to be made executable), %u not worth it; "
                    "%u KB of code on %u KB of pages; calls compiled code made: %.2f M the quick way, %.2f M left by it to the general way "
                    "(%.2f M a null object, %.2f M a callee not compiled at its start, %.2f M its look-up, %.2f M other), "
                    "%.2f M the general way in all; of the methods, %u compiled in this run (%.0f ms), %u taken from its caches (%u of the "
                    "framework's, %u of the app's; %.0f ms; %u entries of their tables not had as they were taken, %u had since)",
                    (unsigned)j.methods, (unsigned)j.waiting, (unsigned)j.refused, (unsigned)(j.code_bytes >> 10), (unsigned)(j.page_bytes >> 10),
                    (double)j.calls_fast / 1e6, (double)j.calls_declined / 1e6, (double)j.declined_why[DVM_DECLINE_NULL] / 1e6,
                    (double)j.declined_why[DVM_DECLINE_NO_CODE] / 1e6, (double)j.declined_why[DVM_DECLINE_LOOKUP] / 1e6,
                    (double)j.declined_why[DVM_DECLINE_OTHER] / 1e6, (double)j.calls_general / 1e6, (unsigned)j.compiled,
                    (double)j.compile_ns / 1e6, (unsigned)(j.from_framework + j.from_app), (unsigned)j.from_framework, (unsigned)j.from_app,
                    (double)j.take_ns / 1e6, (unsigned)j.unbound_taken, (unsigned)j.rebound);
    }
}

static void meter_line(const char *what, const meter_window *w, u64 now)
{
    mg_dvm_stats s;
    u64 busy[PARTS], java = 0, host = 0, present = 0, waited = 0, executed = 0, elapsed = now - w->started, screen;
    u64 native = 0, natives = 0, alloc = 0, allocs = 0, blocked = 0, wall = 0, other, interpreted, live_bytes;
    u64 bitmap_bytes = 0, list_bytes = 0, collections = 0, collecting_ns = 0;
    u32 bitmaps = 0, nodes = 0, n = w->frames;
    char of[40], redrawn[60], rates[300], gc[120];
    int i;
    for (i = 0; i < PARTS; i++) {
        const meter_sum *p = &w->part[i];
        /* The main thread's time in this part less its waiting and its presenting: Java, the shell's drawing included. */
        busy[i] = p->wall > p->waited + p->present ? p->wall - p->waited - p->present : 0;
        java += busy[i];
        host += p->host;
        present += p->present;
        waited += p->waited;
        executed += p->executed;
        native += p->native;
        natives += p->natives;
        alloc += p->alloc;
        allocs += p->allocs;
        blocked += p->blocked;
        wall += p->wall;
    }
    mg_dvm_get_stats(&s);
    live_bytes = mg_dvm_live_bytes();
    mg_java_gfx_stats(&bitmap_bytes, &bitmaps);
    /* And what RenderNodes and Pictures take: their display lists, which are the core's memory as bitmaps are. */
    mg_java_gfx_list_stats(&list_bytes, NULL, &nodes);
    {
        mg_surface sf;
        mg_run_surface(&sf);
        screen = (u64)(sf.width > 0 ? sf.width : 0) * (u64)(sf.height > 0 ? sf.height : 0);
    }
    of[0] = 0;
    if (w->drawn != n) snprintf(of, sizeof(of), " of %u frames", (unsigned)n);
    if (w->drawn && screen)
        snprintf(redrawn, sizeof(redrawn), "redrawn %u%% of the screen a frame", (unsigned)(w->redrawn * 100 / (screen * w->drawn)));
    else
        mg_strlcpy(redrawn, "nothing drawn", sizeof(redrawn));
    /*
     * Where Java's time went besides the shell's drawing. The shell's drawing, present and the waits all happen inside native
     * methods, so the other natives are what is left of the natives' time without them. Bytecode is the rest: the time
     * outside native methods, allocation and waits for monitors -- interpreted and compiled (mg_dvm_jit.c), calls and returns,
     * resolution, the interpreter's own work. The instructions counted are the interpreter's alone (compiled code counts
     * none), so their pace over that time says how much of it was interpreted. And what every thread's interpreter executed.
     */
    other = native > host + present + waited ? native - host - present - waited : 0;
    interpreted = wall > native + alloc + blocked ? wall - native - alloc - blocked : 0;
    snprintf(rates, sizeof(rates), "in other native methods %.1f (%.0f calls), allocating %.1f (%.0f objects), waiting for monitors %.1f, "
             "bytecode %.1f, interpreted and compiled (%.1f M instructions a second interpreted); %.1f M instructions interpreted on all threads",
             per_frame_ms(other, n), n ? (double)natives / n : 0.0, per_frame_ms(alloc, n), n ? (double)allocs / n : 0.0, per_frame_ms(blocked, n),
             per_frame_ms(interpreted, n), interpreted ? (double)executed * 1e3 / (double)interpreted : 0.0,
             (double)(mg_dvm_executed_all() - w->all_executed) / 1e6);
    /* The collector, as its own part: what it took in the time the line covers, every thread of the runtime's stopped for most of it. */
    mg_dvm_gc_totals(&collections, &collecting_ns);
    snprintf(gc, sizeof(gc), "collecting %.1f ms in %u collections", (double)(collecting_ns - w->collecting_ns) / 1e6, (unsigned)(collections - w->collections));
    mg_info("java: frames %s%.1f s: %u drawn%s, %.1f ms of work each on average (the longest frame %.1f without input and messages): Java %.1f "
            "(input and messages %.1f, measure and layout %.1f, "
            "draw traversal %.1f), of it in the shell's drawing %.1f, %s; present %.1f; idle %u%%; %s; heap %u MB (objects %u live, %u "
            "made in these %.1f s; bitmaps %u; display lists %u KB, %u nodes); %s",
            what, (double)elapsed / 1e9, (unsigned)w->drawn, of, per_frame_ms(java + present, n), per_frame_ms(w->longest, 1), per_frame_ms(java, n),
            per_frame_ms(busy[PART_BETWEEN], n), per_frame_ms(busy[PART_LAYOUT], n), per_frame_ms(busy[PART_DRAW], n), per_frame_ms(host, n), rates,
            per_frame_ms(present, n), (unsigned)(elapsed ? waited * 100 / elapsed : 0), gc,
            (unsigned)((live_bytes + bitmap_bytes) >> 20), (unsigned)(live_bytes >> 20), (unsigned)((s.object_bytes - w->object_bytes) >> 20),
            (double)elapsed / 1e9, (unsigned)(bitmap_bytes >> 20), (unsigned)(list_bytes >> 10), (unsigned)nodes, redrawn);
    /* The memory's lines, at the end of the run here; meanwhile the sampler's thread says them (hot_main), off the main thread. */
    if (what[0]) meter_census();
}

/*
 * Where the main thread's time goes: every 5 ms the method it runs (mg_dvm_thread.running, which it writes itself: always
 * a method or nothing), counted, and every 10 s the ones counted most said, with their share of the samples -- a native
 * one marked, the looper's wait among them. Yandex Maps' main thread took 15 s after its first picture to draw much else,
 * its time bytecode and 100,000 native calls, and nothing said whose.
 */
#define HOT_SLOTS 4096
static struct {
    const mg_dvm_method *m;
    const mg_dvm_method *from; /* a native method's caller (mg_dvm_thread.running_from): Object.wait's 10% was nobody's */
    u32 n;
} g_hot[HOT_SLOTS];

/*
 * The main thread's waits among the samples (hot_waits_say): by whether it waits in wait() or to enter a monitor, the class of
 * the object, and the Java method that waits (mg_dvm_thread.waiting_cls, waiting_caller, written by the thread as it begins to
 * wait); with how the waits seen to end ended -- a notify, and whose the last (woken_by), or their time -- and for a monitor,
 * who held it as the wait began. Facebook's main thread was 21% in Object.wait while its feed was flung on the HP Elite x3
 * (0.1.0.877), and nothing said on what: its looper's wait for the next message, or a wait for one of its own threads.
 */
#define WAIT_SLOTS 64
static struct {
    const mg_dvm_class *cls;
    const mg_dvm_method *caller;
    bool enter;                        /* to enter the object's monitor; else in its wait() */
    u32 n;                             /* samples */
    u32 notified, timed;               /* waits seen to end: by a notify, by their time (or by themselves) */
    u32 by;                            /* the thread of the last notify that ended one; for a monitor, its holder as the wait began */
} g_waits[WAIT_SLOTS];

static int wait_slot(const mg_dvm_class *cls, const mg_dvm_method *caller, bool enter)
{
    u32 i = (u32)((((mg_addr)cls >> 4) ^ ((mg_addr)caller >> 2) ^ (enter ? 1u : 0u)) * 2654435761u) & (WAIT_SLOTS - 1), tries;
    for (tries = 0; tries < WAIT_SLOTS; tries++, i = (i + 1) & (WAIT_SLOTS - 1)) {
        if (!g_waits[i].n && !g_waits[i].cls && !g_waits[i].caller) {
            g_waits[i].cls = cls;
            g_waits[i].caller = caller;
            g_waits[i].enter = enter;
            return (int)i;
        }
        if (g_waits[i].cls == cls && g_waits[i].caller == caller && g_waits[i].enter == enter) return (int)i;
    }
    return -1;
}

/* Text added to a line at `at`, cut where the line ends: the new end. */
static size_t waits_put(char *line, size_t cap, size_t at, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (at + 1 >= cap) return at;
    va_start(ap, fmt);
    n = vsnprintf(line + at, cap - at, fmt, ap);
    va_end(ap);
    if (n < 0) return at;
    return at + (size_t)n < cap ? at + (size_t)n : cap - 1;
}

static void hot_waits_say(u32 samples)
{
    char line[2400];
    size_t at;
    int k, said = 0;
    at = (size_t)snprintf(line, sizeof(line), "hot: the main thread's waits, %u samples in 10 s:", (unsigned)samples);
    for (k = 0; k < 8 && at + 320 < sizeof(line); k++) {
        u32 best = 0, i;
        int at_best = -1;
        char name[48];
        for (i = 0; i < WAIT_SLOTS; i++)
            if (g_waits[i].n > best) {
                best = g_waits[i].n;
                at_best = (int)i;
            }
        if (at_best < 0 || best * 100 < samples) break;
        {
            const mg_dvm_class *cls = g_waits[at_best].cls;
            const mg_dvm_method *caller = g_waits[at_best].caller;
            const bool looper = caller && !strcmp(caller->name, "next") && !strcmp(caller->cls->name, "android/os/MessageQueue");
            name[0] = 0;
            if (g_waits[at_best].by) mg_dvm_thread_name_of(g_waits[at_best].by, name, sizeof(name));
            at = waits_put(line, sizeof(line), at, "%s %u%% waiting %s a %s%s from %s%s%s", said ? "," : "", (unsigned)(best * 100 / samples),
                                   g_waits[at_best].enter ? "to enter the monitor of" : "on", cls ? cls->name : "?",
                                   g_waits[at_best].enter ? "" : " in wait()", caller ? caller->cls->name : "?", caller ? "." : "",
                                   caller ? caller->name : "");
            if (looper) at = waits_put(line, sizeof(line), at, " (its looper's wait for a message)");
            if (g_waits[at_best].enter)
                at = waits_put(line, sizeof(line), at, " (held by thread %u \"%s\" as the last wait began)", (unsigned)g_waits[at_best].by, name);
            else if (g_waits[at_best].notified || g_waits[at_best].timed) {
                if (g_waits[at_best].notified)
                    at = waits_put(line, sizeof(line), at, " (of the waits seen to end, %u by a notify, the last of thread %u \"%s\", %u by their time)",
                                   (unsigned)g_waits[at_best].notified, (unsigned)g_waits[at_best].by, name, (unsigned)g_waits[at_best].timed);
                else
                    at = waits_put(line, sizeof(line), at, " (of the waits seen to end, none by a notify, %u by their time)", (unsigned)g_waits[at_best].timed);
            }
            said++;
        }
        g_waits[at_best].n = 0;
    }
    if (said) mg_info("%s", line);
    memset(g_waits, 0, sizeof(g_waits));
}

/*
 * `collecting`: the samples taken while a collection was under way, whatever the main thread's method; the thread is stopped
 * then, or waits for the heap to make an object. Each was the method that made an object when the heap was due, 9% of Yandex
 * Maps' main thread "in" String.toCharArray (package 531).
 */
static void hot_say(u32 samples, u32 outside, u32 collecting)
{
    char line[2400];
    size_t at;
    int k;
    at = (size_t)snprintf(line, sizeof(line), "hot: the main thread, %u samples in 10 s: outside Java %u%%, the collector %u%%", (unsigned)samples,
                          (unsigned)(samples ? outside * 100 / samples : 0), (unsigned)(samples ? collecting * 100 / samples : 0));
    for (k = 0; k < 14 && at + 240 < sizeof(line); k++) {
        u32 best = 0, i, at_best = 0;
        for (i = 0; i < HOT_SLOTS; i++)
            if (g_hot[i].m && g_hot[i].n > best) {
                best = g_hot[i].n;
                at_best = i;
            }
        if (!best || best * 100 < samples) break;
        if (g_hot[at_best].from)
            at += (size_t)snprintf(line + at, sizeof(line) - at, ", %u%% %s.%s (native, from %s.%s)", (unsigned)(best * 100 / samples),
                                   g_hot[at_best].m->cls->name, g_hot[at_best].m->name, g_hot[at_best].from->cls->name, g_hot[at_best].from->name);
        else
            at += (size_t)snprintf(line + at, sizeof(line) - at, ", %u%% %s.%s%s", (unsigned)(best * 100 / samples), g_hot[at_best].m->cls->name,
                                   g_hot[at_best].m->name, (g_hot[at_best].m->flags & DVM_ACC_NATIVE) ? " (native)" : "");
        g_hot[at_best].n = 0;
    }
    mg_info("%s", line);
}

/*
 * Whether the main thread is in a wait: Object.wait (a lock's, a latch's, Thread.join's, LockSupport's here), or waiting to
 * enter a monitor. One it stands in for STUCK_AFTER_NS on one object, with no more than 250 ms out of it at a time (a wait in a
 * loop of short ones), is said with the stacks once each time (mg_dvm_stuck_say), three times a run at most: an app whose
 * screen stays black or frozen with its main thread waiting says on what. Its looper's wait for the next message is not one:
 * the first that stands so long is found to be the looper's (its queue is then known, `idle_on`, and its waits are passed by).
 */
#define STUCK_AFTER_NS 5000000000ull
static bool main_waits(const mg_dvm_thread *t, const mg_dvm_method *m)
{
    if (t->waiting_monitor) return true;
    return m && (m->flags & DVM_ACC_NATIVE) && !strcmp(m->name, "wait") && !strcmp(m->cls->name, "java/lang/Object");
}

/* Whether the main thread, in a wait(), waits from MessageQueue.next: its looper's, for the next message. The method found once is kept. */
static bool main_idle(const mg_dvm_thread *t)
{
    static const mg_dvm_method *next_method;
    const mg_dvm_method *caller = t->waiting_caller;
    if (!caller) return false;
    if (caller == next_method) return true;
    if (next_method || strcmp(caller->name, "next") || strcmp(caller->cls->name, "android/os/MessageQueue")) return false;
    next_method = caller;
    return true;
}

/*
 * The main thread's native methods, told apart (hot_native, hot_native_say): of the samples that find it in a native method's
 * call -- Object.wait's left out, and a monitor's wait -- those in a JNI function, by kind (mg_dvm_thread.jni_kind: what the
 * runtime does for native code, the objects it makes for it among them), in malloc or free (in_malloc), waiting in one of the
 * layer's waits elsewhere (a lock, a futex: mg_thread_waiting), and the rest: the method's own code, a library's or the
 * layer's own native. With the calls the thread made of each kind and of malloc and free meanwhile, counted as made, each
 * kind's time a call. Facebook's main thread spent 4.6 s of 7.5 in native methods as its feed was scrolled, 15000 calls a
 * frame (0.1.0.878, HP Elite x3), and nothing said whose the time was: the app's C++, or JNI's and malloc's of the layer.
 *
 * And which: the waits by what they wait on (mg_thread_wait_of) and the method they were in -- the app's own pthread mutex
 * or condition, a lock of the layer's by its name and its holder, a condition the layer said what it is (the render thread's
 * frame), a lock of no name by where it was taken (Megler.exe+0x..., which the build's map names) -- and the methods whose own
 * code the samples found, the layer's natives and the libraries'. "Waiting in the layer's waits" was 30 to 63% of
 * Facebook's native samples in most ten seconds on 879, and the line did not say on what: its own futexes are the app's, a
 * lock of the runtime's or the render thread's frame is Megler's.
 */
#define NWAIT_SLOTS 64
#define NOWN_SLOTS 64
static struct {
    u32 samples;                       /* in a native method's call */
    u32 jni[DVM_JNI_KINDS];            /* in a JNI function of the kind */
    u32 jni_alloc, jni_waiting;        /* of those, making an object; waiting in one of the layer's waits */
    u32 malloc_;                       /* in malloc or free */
    u32 waiting;                       /* elsewhere, in one of the layer's waits */
    u32 own_lib, own_layer;            /* in the method's own code: a library's; one of the layer's natives */
    u32 calls_at[DVM_JNI_KINDS], mallocs_at, frees_at;   /* the thread's counts at the last line */
    u32 yields_at, all_yields_at;      /* its sched_yield calls, and the process's, at the last line */
    u32 lock_lifts_at;                 /* the lifts of a lock's holder for a waiter above it (mg_thread_lock_lifts), at the last line */
    u64 since;
    /* Every wait sampled (in a JNI function too) by its method, its kind, what it was said to be and -- said nothing -- its caller. */
    struct {
        const mg_dvm_method *m;
        int kind;
        bool jni;
        const char *what;
        bool said;
        const void *from, *on;
        const mg_thread *holder;       /* the last sample's */
        u32 n;
    } waits[NWAIT_SLOTS];
    /* The methods whose own code was sampled: the layer's natives, the libraries'. */
    struct {
        const mg_dvm_method *m;
        u32 n;
    } own[NOWN_SLOTS];
} g_native;

/* A share of the native samples, in per cent. */
static unsigned native_pc(u32 n) { return g_native.samples ? (unsigned)((n * 100u + g_native.samples / 2) / g_native.samples) : 0; }

static void native_wait_note(const mg_dvm_method *m, const mg_thread_wait *w, bool jni)
{
    const void *from = w->what ? NULL : w->from;
    u32 i = (u32)((((mg_addr)m >> 4) ^ ((mg_addr)w->what >> 2) ^ ((mg_addr)from >> 1) ^ (u32)w->kind) * 2654435761u) & (NWAIT_SLOTS - 1), tries;
    for (tries = 0; tries < NWAIT_SLOTS; tries++, i = (i + 1) & (NWAIT_SLOTS - 1)) {
        if (!g_native.waits[i].n) {
            g_native.waits[i].m = m;
            g_native.waits[i].kind = w->kind;
            g_native.waits[i].jni = jni;
            g_native.waits[i].what = w->what;
            g_native.waits[i].said = w->said;
            g_native.waits[i].from = from;
            break;
        }
        if (g_native.waits[i].m == m && g_native.waits[i].kind == w->kind && g_native.waits[i].jni == jni && g_native.waits[i].what == w->what &&
            g_native.waits[i].from == from)
            break;
    }
    if (tries == NWAIT_SLOTS) return;
    g_native.waits[i].n++;
    g_native.waits[i].on = w->on;
    g_native.waits[i].holder = w->holder;
}

static void native_own_note(const mg_dvm_method *m)
{
    u32 i = (u32)(((mg_addr)m >> 4) * 2654435761u) & (NOWN_SLOTS - 1), tries;
    for (tries = 0; tries < NOWN_SLOTS && g_native.own[i].m && g_native.own[i].m != m; tries++) i = (i + 1) & (NOWN_SLOTS - 1);
    if (tries == NOWN_SLOTS) return;
    g_native.own[i].m = m;
    g_native.own[i].n++;
}

static void hot_native(const mg_dvm_thread *t, const mg_dvm_method *m)
{
    const u8 kind = t->jni_kind;
    mg_thread_wait w;
    bool waits;
    memset(&w, 0, sizeof(w));
    waits = t->host && mg_thread_wait_of(t->host, &w);
    g_native.samples++;
    if (kind && kind < DVM_JNI_KINDS) {
        g_native.jni[kind]++;
        if (t->doing == DVM_DOING_ALLOC) g_native.jni_alloc++;
        if (waits) {
            g_native.jni_waiting++;
            native_wait_note(m, &w, true);
        }
    } else if (t->in_malloc) {
        g_native.malloc_++;
    } else if (waits) {
        g_native.waiting++;
        native_wait_note(m, &w, false);
    } else if (m->nat && m->nat->native) {
        g_native.own_layer++;
        native_own_note(m);
    } else {
        g_native.own_lib++;
        native_own_note(m);
    }
}

static const char *const k_wait_kinds[] = { "a wait", "a lock", "a condition", "a futex", "a sleep", "a thread's end" };

/* Who `h` is, for a line: the runtime's thread by its id and name, else the app's native thread, else the host's name. */
static void thread_said(const mg_thread *h, char *out, size_t cap)
{
    char name[48];
    u32 id = 0;
    i32 tid = 0;
    if (!h) {
        snprintf(out, cap, "a thread not the layer's");
        return;
    }
    if (mg_dvm_thread_name_of_host(h, name, sizeof(name), &id)) snprintf(out, cap, "thread %u \"%s\"", (unsigned)id, name);
    else if (mg_gthread_name_of_host(h, name, sizeof(name), &tid)) snprintf(out, cap, "native thread %d \"%s\"", (int)tid, name);
    else if (mg_thread_name_if_live(h, name, sizeof(name))) snprintf(out, cap, "the layer's thread \"%s\"", name);
    else snprintf(out, cap, "a thread gone since");
}

/* The waits sampled most, each with what it is and the method it was in (hot_native_say). */
static size_t native_waits_put(char *line, size_t cap, size_t at)
{
    int k;
    for (k = 0; k < 5; k++) {
        u32 best = 0, i;
        int b = -1;
        char who[96], where[112];
        for (i = 0; i < NWAIT_SLOTS; i++)
            if (g_native.waits[i].n > best) {
                best = g_native.waits[i].n;
                b = (int)i;
            }
        if (b < 0 || native_pc(best) < 1) break;
        {
            const int kind = g_native.waits[b].kind >= 0 && g_native.waits[b].kind < (int)MG_COUNT(k_wait_kinds) ? g_native.waits[b].kind : 0;
            const mg_dvm_method *m = g_native.waits[b].m;
            at = waits_put(line, cap, at, "%s%u%% ", k ? ", " : ": ", native_pc(best));
            if (g_native.waits[b].what && kind == MG_WAIT_LOCK && !g_native.waits[b].said) at = waits_put(line, cap, at, "%s", g_native.waits[b].what);
            else if (g_native.waits[b].what && kind == MG_WAIT_COND && !g_native.waits[b].said) at = waits_put(line, cap, at, "a condition under %s", g_native.waits[b].what);
            else if (g_native.waits[b].what) at = waits_put(line, cap, at, "%s", g_native.waits[b].what);
            else at = waits_put(line, cap, at, "%s of the layer's", k_wait_kinds[kind]);
            if (!g_native.waits[b].what && g_native.waits[b].from) {
                mg_addr base = 0;
                if (mg_host_module_at((mg_addr)g_native.waits[b].from, where, sizeof(where) - 16, &base))
                    at = waits_put(line, cap, at, " waited for at %s+0x%x", where, (unsigned)((mg_addr)g_native.waits[b].from - base));
            }
            if (kind == MG_WAIT_LOCK || kind == MG_WAIT_JOIN) {
                thread_said(g_native.waits[b].holder, who, sizeof(who));
                at = waits_put(line, cap, at, kind == MG_WAIT_LOCK ? ", held by %s" : ", of %s", who);
            }
            at = waits_put(line, cap, at, " in %s.%s%s", m ? m->cls->name : "?", m ? m->name : "?", g_native.waits[b].jni ? " (in a JNI function)" : "");
        }
        g_native.waits[b].n = 0;
    }
    return at;
}

/* The methods whose own code was sampled most, the layer's natives' or the libraries' (`layer`), as shares of the native samples. */
static size_t native_own_put(char *line, size_t cap, size_t at, bool layer)
{
    int k, said = 0;
    for (k = 0; k < 4; k++) {
        u32 best = 0, i;
        int b = -1;
        for (i = 0; i < NOWN_SLOTS; i++) {
            const mg_dvm_method *m = g_native.own[i].m;
            if (!m || !g_native.own[i].n || (bool)(m->nat && m->nat->native) != layer) continue;
            if (g_native.own[i].n > best) {
                best = g_native.own[i].n;
                b = (int)i;
            }
        }
        if (b < 0 || native_pc(best) < 1) break;
        at = waits_put(line, cap, at, "%s%u%% %s.%s", said++ ? ", " : ": ", native_pc(best), g_native.own[b].m->cls->name, g_native.own[b].m->name);
        g_native.own[b].n = 0;
    }
    return at;
}

static void hot_native_say(const mg_dvm_thread *t, u32 samples, u64 now)
{
    char line[1000];
    size_t at;
    u32 calls[DVM_JNI_KINDS], all_calls = 0, all_jni = 0, mallocs, frees, yields, all_yields;
    const double elapsed = g_native.since && now > g_native.since ? (double)(now - g_native.since) : 10e9;
    int k, j;
    if (!t) return;
    for (k = 1; k < DVM_JNI_KINDS; k++) {
        calls[k] = t->jni_calls[k] - g_native.calls_at[k];
        g_native.calls_at[k] = t->jni_calls[k];
        all_calls += calls[k];
        all_jni += g_native.jni[k];
    }
    mallocs = t->mallocs - g_native.mallocs_at;
    frees = t->frees - g_native.frees_at;
    g_native.mallocs_at = t->mallocs;
    g_native.frees_at = t->frees;
    yields = t->yields - g_native.yields_at;
    all_yields = mg_g_yields() - g_native.all_yields_at;
    g_native.yields_at = t->yields;
    g_native.all_yields_at = mg_g_yields();
    if (g_native.samples * 50u >= samples && samples) {
        at = (size_t)snprintf(line, sizeof(line),
                              "hot: the main thread in native methods, %u of %u samples (Object.wait's left out): their own code %u%% (libraries' %u, "
                              "the layer's natives %u), JNI's functions %u%%",
                              (unsigned)g_native.samples, (unsigned)samples, native_pc(g_native.own_lib + g_native.own_layer), native_pc(g_native.own_lib),
                              native_pc(g_native.own_layer), native_pc(all_jni));
        if (all_jni) {
            /* (The kinds sampled most first, each with its calls and the time a call it comes to: its samples' share of the time.) */
            u32 left[DVM_JNI_KINDS];
            memcpy(left, g_native.jni, sizeof(left));
            at = waits_put(line, sizeof(line), at, " (");
            for (j = 0; j < 6; j++) {
                int best = 0;
                for (k = 1; k < DVM_JNI_KINDS; k++)
                    if (left[k] > left[best]) best = k;
                if (!best || !left[best]) break;
                at = waits_put(line, sizeof(line), at, "%s%s %u%%", j ? ", " : "", mg_dvm_jni_kind_name(best), native_pc(left[best]));
                if (calls[best])
                    at = waits_put(line, sizeof(line), at, " %u calls %.1f us each", (unsigned)calls[best],
                                   (double)left[best] / samples * elapsed / 1e3 / calls[best]);
                left[best] = 0;
            }
            at = waits_put(line, sizeof(line), at, "; making objects %u%%, waiting %u%%)", native_pc(g_native.jni_alloc), native_pc(g_native.jni_waiting));
        }
        at = waits_put(line, sizeof(line), at, ", malloc and free %u%%", native_pc(g_native.malloc_));
        if (mallocs + frees && g_native.malloc_)
            at = waits_put(line, sizeof(line), at, " (%.2f us a call)", (double)g_native.malloc_ / samples * elapsed / 1e3 / (mallocs + frees));
        at = waits_put(line, sizeof(line), at, ", waiting in the layer's waits %u%%; made in %.0f s: %u JNI calls, %u mallocs, %u frees, %u sched_yield (%u on all threads)",
                       native_pc(g_native.waiting), elapsed / 1e9, (unsigned)all_calls, (unsigned)mallocs, (unsigned)frees, (unsigned)yields, (unsigned)all_yields);
        mg_info("%s", line);
        /* (Which: the methods whose own code it was, then the waits by what they wait on -- lines of their own, a log line's room being 1 KB.) */
        at = (size_t)snprintf(line, sizeof(line), "hot: the main thread's native methods by their own code, as shares of the %u native samples: libraries' %u%%",
                              (unsigned)g_native.samples, native_pc(g_native.own_lib));
        at = native_own_put(line, sizeof(line), at, false);
        at = waits_put(line, sizeof(line), at, "; the layer's natives %u%%", native_pc(g_native.own_layer));
        at = native_own_put(line, sizeof(line), at, true);
        if (g_native.own_lib + g_native.own_layer) mg_info("%s", line);
        if (g_native.waiting + g_native.jni_waiting) {
            at = (size_t)snprintf(line, sizeof(line), "hot: the main thread's waits in native methods, as shares of the %u native samples: in the layer's waits %u%%, "
                                  "in JNI's functions %u%%", (unsigned)g_native.samples, native_pc(g_native.waiting), native_pc(g_native.jni_waiting));
            at = native_waits_put(line, sizeof(line), at);
            if (MG_HOST_WINDOWS)
                at = waits_put(line, sizeof(line), at, "; on all threads a lock's holder was lifted %u times for a waiter above it",
                               (unsigned)(mg_thread_lock_lifts() - g_native.lock_lifts_at));
            mg_info("%s", line);
        }
    }
    memset(g_native.jni, 0, sizeof(g_native.jni));
    memset(g_native.waits, 0, sizeof(g_native.waits));
    memset(g_native.own, 0, sizeof(g_native.own));
    g_native.samples = g_native.jni_alloc = g_native.jni_waiting = g_native.malloc_ = g_native.waiting = g_native.own_lib = g_native.own_layer = 0;
    g_native.since = now;
    g_native.lock_lifts_at = mg_thread_lock_lifts();
}

/* The thread hot_main samples: the app's main thread, from hot_watch on. */
static const mg_dvm_thread *volatile g_hot_main;

/*
 * Whether the sampler rests: the app is not on the screen (megler_set_paused) and nothing of it has been heard for ten
 * seconds. Twitter, Telegram and Facebook Lite in the background, silent, had this thread wake every 5 ms and say its lines
 * every ten seconds for hours, until the batteries of an Elite x3 and a Lumia 950 were at 4% (0.1.0.695, 0.1.0.696): where a
 * main thread nobody sees spends its time can wait. An app that is heard is sampled as before -- its music's hitches in the
 * background still say whose they are.
 */
static bool hot_rests(void) { return mg_run_paused() && !mg_audio_heard_within(10000); }

/*
 * Memory running short, told as Android tells it. Android's ActivityManager tells a process whose memory runs low
 * onTrimMemory -- TRIM_MEMORY_RUNNING_MODERATE (5), _LOW (10), _CRITICAL (15) as it gets worse, each once as the level
 * rises -- and, once its low-memory killer has had to end other processes, onLowMemory, after which ActivityThread collects
 * the heap. Chromium answers the critical ones with its memory pressure: V8 collects all it can and gives its free pages
 * back, Blink and Skia drop their caches, PartitionAlloc gives back what is free. Megler never told an app any of it (but
 * TRIM_MEMORY_UI_HIDDEN, for a hidden window), and in a 32-bit process what runs out first is the 2 GB of addresses: X's
 * WebView (0.1.0.758, a Lumia 950) went from 433 MB of them free to 84 in seventy seconds and ended in V8's out-of-memory
 * crash, never told. On Windows 10 Mobile an app's memory has a limit as well (900 MB on a Lumia 930, where X was ended
 * over it).
 *
 * The level, every ten seconds with the memory lines and every two while memory is short: by the addresses free on a 32-bit
 * host (under 384 MB moderate, 256 low, 160 -- or a largest stretch under 24 MB -- critical), by the use against the limit
 * where there is one (80%, 88%, 95%); the worse of the two. Told once as it rises, from the app's main loop (EV_MEMORY,
 * megler.AppRunner.memoryShort); onLowMemory with the critical level, and again at most once a minute while it stays; the
 * level forgotten once memory is back (512 MB of addresses free, under 70% of the limit), as ActivityManager forgets it.
 * An app's mapping refused for want of room (mg_mmap_refused) is the critical level at once.
 */
static bool java_runs(void);

static struct {
    int told;                  /* the level last told, 0 none */
    bool short_seen;           /* the last look found memory short: look again in two seconds */
    u64 low_at;                /* when onLowMemory was last told */
    u32 refused;               /* mg_mmap_refused at the last look */
    volatile i32 test_free, test_largest, test_used, test_limit;   /* mg_java_memory_measures_test: MB, -1 as measured */
} P = { 0, false, 0, 0, -1, -1, -1, -1 };

void mg_java_memory_measures_test(int free_mb, int largest_mb, int used_mb, int limit_mb)
{
    mg_atomic_xchg(&P.test_free, free_mb);
    mg_atomic_xchg(&P.test_largest, largest_mb);
    mg_atomic_xchg(&P.test_used, used_mb);
    mg_atomic_xchg(&P.test_limit, limit_mb);
}

int mg_java_trim_level(bool addresses, u32 free_mb, u32 largest_mb, u64 used, u64 limit, bool *recovered)
{
    int level = 0;
    bool back = true;
    if (addresses) {
        if (free_mb < 160 || (free_mb < 384 && largest_mb < 24)) level = 15;
        else if (free_mb < 256) level = 10;
        else if (free_mb < 384) level = 5;
        if (free_mb < 512) back = false;
    }
    if (limit && used) {
        /* (In thousandths of the limit.) */
        const u64 per = used >= limit ? 1000 : used * 1000 / limit;
        bool small = false;
#ifdef MG_WP81
        /* Leave room for bursts of image decoding and Direct3D allocations. */
        small = limit <= (512ull << 20);
#endif
        const int by_use = small ? (per >= 850 ? 15 : per >= 770 ? 10 : per >= 680 ? 5 : 0)
                                 : (per >= 950 ? 15 : per >= 880 ? 10 : per >= 800 ? 5 : 0);
        if (by_use > level) level = by_use;
        if (per >= (small ? 600 : 700)) back = false;
    }
    if (recovered) *recovered = back && !level;
    return level;
}

/* Whether to look again soon: memory was short at the last look, an app's mapping has been refused since, or a test sets the measures. */
static bool memory_look_soon(void) { return P.short_seen || mg_mmap_refused() != P.refused || P.test_free >= 0 || P.test_limit >= 0; }

static unsigned memory_poll_seconds(void)
{
#ifdef MG_WP81
    return memory_look_soon() ? 1u : 2u;
#else
    return memory_look_soon() ? 2u : 10u;
#endif
}

static void memory_look(u64 now)
{
    u32 free_mb = 0, largest = 0, reserved = 0, committed = 0, refused = mg_mmap_refused();
    bool addresses = sizeof(void *) == 4 && mg_host_address_space(&free_mb, &largest, &reserved, &committed), recovered = false, low = false;
    u64 used = mg_mem_usage(), limit = mg_mem_limit();
    int level;
    bool no_room = false;
    char why[200];
    if (P.test_free >= 0) {
        free_mb = (u32)P.test_free;
        largest = P.test_largest >= 0 ? (u32)P.test_largest : free_mb;
        addresses = true;
    }
    if (P.test_limit >= 0) {
        used = (u64)(u32)(P.test_used >= 0 ? P.test_used : 0) << 20;
        limit = (u64)(u32)P.test_limit << 20;
    }
    /*
     * The reserves of addresses (mg_host.h): given only to an allocation that found no room, never because the addresses run
     * low -- one given back so went to whatever came next (Mesa's 4 MB blocks took the 64 MB in two seconds on 0.1.0.840) --
     * and taken again here once a free stretch three times one's size is there again. They are not counted as free.
     */
    if (addresses && P.test_free < 0 && mg_host_reserve_refill()) mg_host_address_space(&free_mb, &largest, &reserved, &committed);
    level = mg_java_trim_level(addresses, free_mb, largest, used, limit, &recovered);
    if (refused != P.refused) {
        /* (A mapping the app asked for found no room: the addresses are out, whatever the count says.) */
        P.refused = refused;
        level = 15;
        recovered = false;
        no_room = true;
    }
    P.short_seen = level > 0 || !recovered;
    if (!java_runs()) return;
    if (recovered && P.told) {
        mg_info("memory: room again (%u MB of addresses free, %u MB in use of %u): the next shortage is told from its first level again",
                (unsigned)free_mb, (unsigned)(used >> 20), (unsigned)(limit >> 20));
        P.told = 0;
        return;
    }
    u64 repeat = 60000000000ull;
#ifdef MG_WP81
    /* A second decode burst can consume the remaining room well inside
       one minute. Rate-limit repeated critical callbacks even then. */
    if (limit && limit <= (512ull << 20) && used + (32ull << 20) >= limit)
        repeat = 10000000000ull;
#endif
    if (level == 15 && (!P.low_at || now - P.low_at >= repeat)) {
        low = true;
        P.low_at = now ? now : 1;
    }
    if (level <= P.told && !low) return;
    if (addresses) snprintf(why, sizeof(why), "%u MB of addresses free, the largest stretch %u MB", (unsigned)free_mb, (unsigned)largest);
    else why[0] = 0;
    if (limit && used) {
        size_t n = strlen(why);
        snprintf(why + n, sizeof(why) - n, "%s%u MB in use of %u", n ? "; " : "", (unsigned)(used >> 20), (unsigned)(limit >> 20));
    }
    if (no_room) {
        size_t n = strlen(why);
        snprintf(why + n, sizeof(why) - n, "%s%u of the app's mappings found no room so far", n ? "; " : "", (unsigned)refused);
    }
    {
        /* (The level only as it rises; onLowMemory alone where it stays critical a minute on.) */
        const int tell = level > P.told ? level : 0;
        if (tell)
            mg_info("memory: running short (%s): the app is told onTrimMemory(%d)%s, as Android tells a process whose memory runs low",
                    why[0] ? why : "as measured", tell, low ? " and onLowMemory" : "");
        else
            mg_info("memory: still short (%s): the app is told onLowMemory again", why[0] ? why : "as measured");
        if (tell) P.told = tell;
        /* (And at the critical level, for want of addresses, the address map: what holds them before something finds no room.) */
        if (tell == 15 && addresses) mg_host_address_map("memory running short", false);
        push_event(EV_MEMORY, tell, low ? 1 : 0, 0);
    }
}

static MG_HOSTCB void hot_main(void *arg)
{
    u32 samples = 0, outside = 0, collecting = 0, stuck_said = 0;
    /* (With the flag stuck-all, a wait is said again every 2 s, 8 reports in all: what the other threads do meanwhile.) */
    int stuck_all = -1;
    u64 stuck_said_at = 0;
    u64 since = mg_time_monotonic_ns(), wait_since = 0, wait_last = 0, looked_at = since;
#ifdef MG_WP81
    u64 report_at = since + 5000000000ull, first_frame = 0, last_frame = since, cache_due = 0;
    u32 seen_frames = 0;
    bool checked_start = false;
    const bool profile = mg_flag("cpu-profile");
#endif
    const void *wait_on = NULL, *idle_on = NULL, *slot_on = NULL;
    bool wait_said = false, idle_before = false;
    int slot = -1;                     /* the wait() the last sample found the main thread in (g_waits), -1 none */
    (void)arg;
    /* (Memory running short: nothing told this app yet; what was refused before it ran is not its news.) */
    P.told = 0;
    P.short_seen = false;
    P.low_at = 0;
    P.refused = mg_mmap_refused();
    /* (The address map, where an allocation finds no room, names owners as the memory lines do.) */
    mg_host_set_address_whose(map_whose);
    for (;;) {
        const mg_dvm_thread *t;
        const mg_dvm_method *m, *from = NULL;
        u64 now;
        /*
         * Every 5 ms; every 20 while the sample before found the main thread idle in its looper's wait for a message, each
         * such sample then counting four (`weight`): 200 wakes a second of an app on the screen with nothing to do were 50
         * of the process's -- each one a switch of a core, for nothing. A main thread that leaves its idle wait is sampled
         * within 20 ms, every 5 from then on.
         */
#ifdef MG_WP81
        /* Keep the startup diagnostic cadence until the first frame.
           Thereafter sample every 20 ms, or 50 ms while the looper rests. */
        const u32 weight = seen_frames && !profile ? (idle_before ? 10 : 4) : (idle_before ? 4 : 1);
#else
        const u32 weight = idle_before ? 4 : 1;
#endif
        mg_sleep_ns(weight * 5000000ull);
        idle_before = false;
        /* An app that has ended has no main thread to sample: the sampler ends with it, and wakes an ended app's process no more. */
        if (mg_run_over()) return;
        t = g_hot_main;
        m = t ? t->running : NULL;
        if (m && (m->flags & DVM_ACC_NATIVE)) from = t->running_from;
        samples += weight;
        /* (A collection stops the main thread whatever it does: its samples neither start nor end a wait.) */
        if (t && !mg_dvm_gc_busy()) {
            const u64 at = mg_time_monotonic_ns();
            const bool waits = main_waits(t, m);
            const void *now_on = !waits ? NULL : t->waiting_monitor ? (const void *)t->waiting_monitor : (const void *)t->waiting_on;
            /* (A wait() the sample before found, over since: how it ended, as the thread wrote it as it woke.) */
            if (slot >= 0 && now_on != slot_on) {
                const u32 by = t->woken_by;
                if (by) {
                    g_waits[slot].notified++;
                    g_waits[slot].by = by;
                } else {
                    g_waits[slot].timed++;
                }
                slot = -1;
            }
            /* Idle: in wait() from MessageQueue.next, its looper's wait for the next message (main_idle). */
            if (waits && now_on && !t->waiting_monitor && main_idle(t)) idle_before = true;
            if (waits && now_on) {
                const bool enter = t->waiting_monitor != NULL;
                const int i = wait_slot(t->waiting_cls, t->waiting_caller, enter);
                if (i >= 0) {
                    g_waits[i].n += weight;
                    if (enter) g_waits[i].by = t->waiting_holder;
                    else if (slot < 0) {
                        slot = i;
                        slot_on = now_on;
                    }
                }
            }
            if (waits) {
                /* What it waits on, by its address alone (the object may go once the wait is over): another object, another wait. */
                const void *on = now_on;
                if (on && on == idle_on) {
                    wait_since = 0;
                } else {
                    if (!wait_since || (on && on != wait_on)) {
                        wait_since = at;
                        wait_on = on;
                        wait_said = false;
                    }
                    wait_last = at;
                    if (stuck_all < 0) stuck_all = mg_flag("stuck-all") ? 1 : 0;
                    if (wait_said && stuck_all && stuck_said < 8 && at - stuck_said_at >= 2000000000ull) wait_said = false;
                    if (!wait_said && stuck_said < (stuck_all ? 8u : 3u) && at - wait_since >= STUCK_AFTER_NS) {
                        const void *idle = NULL;
                        wait_said = true;
                        stuck_said_at = at;
                        if (mg_dvm_stuck_say((mg_dvm_thread *)t, (double)(at - wait_since) / 1e9, &idle)) stuck_said++;
                        else if (idle) idle_on = idle;
                    }
                }
            } else if (wait_since && at - wait_last > 250000000ull) {
                wait_since = 0;
                wait_said = false;
            }
        }
        if (mg_dvm_gc_busy()) {
            collecting += weight;
        } else if (!m) {
            outside += weight;
        } else {
            u32 i = (u32)((((mg_addr)m >> 4) ^ ((mg_addr)from >> 2)) * 2654435761u) & (HOT_SLOTS - 1), tries;
            for (tries = 0; tries < 64 && g_hot[i].m && (g_hot[i].m != m || g_hot[i].from != from); tries++) i = (i + 1) & (HOT_SLOTS - 1);
            if (!g_hot[i].m) {
                g_hot[i].m = m;
                g_hot[i].from = from;
            }
            if (g_hot[i].m == m && g_hot[i].from == from) g_hot[i].n += weight;
            if ((m->flags & DVM_ACC_NATIVE) && !main_waits(t, m)) hot_native(t, m);
        }
        now = mg_time_monotonic_ns();
#ifdef MG_WP81
        /* The Phone shell can show the current class and method while
           waiting for a first frame, without printing arguments or text. */
        u32 frames = mg_run_frames();
        if (frames != seen_frames) {
            if (!first_frame) first_frame = now;
            seen_frames = frames;
            last_frame = now;
        }
        /* Clear launch markers on sustained progress without waiting
           for the ten-second census. A static screen keeps that fallback. */
        if (!checked_start && first_frame && wp_start_progress(frames, now - first_frame, last_frame - first_frame)) {
            checked_start = true;
            mg_dvm_jit_cache_tick();
        }
        /* A cache snapshot copies compiled methods and writes both files.
           Prefer a pause in drawing, with a deadline for games and video.
           Explicit suspension and exit saves are independent of this. */
        if (cache_due && ((now - last_frame >= 350000000ull && !mg_wp81_gl_recent()) ||
                          now - cache_due >= 60000000000ull)) {
            cache_due = 0;
            mg_dvm_jit_cache_tick();
        }
        if (now >= report_at) {
            if (mg_run_frames()) report_at = UINT64_MAX;
            else {
                const mg_dvm_method *caller = t && (t->waiting_on || t->waiting_monitor) ? t->waiting_caller : NULL;
                const mg_dvm_class *cls = t ? t->waiting_cls : NULL;
                if (caller && idle_before)
                    mg_info("wp81-main: Waiting for messages\n%s.%s", caller->cls->name, caller->name);
                else if (caller)
                    mg_info("wp81-main: %s.%s\nWaiting on %s", caller->cls->name, caller->name,
                            cls ? cls->name : "object");
                else if (m) mg_info("wp81-main: %s.%s", m->cls->name, m->name);
                report_at = now + 3000000000ull;
            }
        }
#endif
        if (now - looked_at >= memory_poll_seconds() * 1000000000ull) {
            looked_at = now;
            memory_look(now);
        }
        if (now - since >= 10000000000ull) {
            hot_say(samples, outside, collecting);
            /* (The flag stuck-force, with stuck-all and stuck-idle: every thread's stack every 10 s, 40 times, whatever the main thread does.) */
            {
                static int force = -1, forced;
                if (force < 0) force = mg_flag("stuck-force") ? 1 : 0;
                if (force && forced < 40 && mg_dvm_stuck_say((mg_dvm_thread *)g_hot_main, 0.0, NULL)) forced++;
            }
            hot_waits_say(samples);
            hot_native_say(g_hot_main, samples, now);
            slot = -1;
            mg_dvm_thread_starts_say();
            mg_dvm_made_say();
            meter_census();
            /* The JIT's caches written when it is time to (dvm/mg_dvm_jit_cache.c). */
#ifdef MG_WP81
            /* Allow a healthy static screen to clear its marker too. */
            if (!checked_start || now - last_frame >= 350000000ull) {
                checked_start = seen_frames != 0;
                cache_due = 0;
                mg_dvm_jit_cache_tick();
            } else if (!cache_due) cache_due = now;
#else
            mg_dvm_jit_cache_tick();
#endif
            memset(g_hot, 0, sizeof(g_hot));
            samples = outside = collecting = 0;
            /*
             * The rest (hot_rests), from one ten seconds' lines on, so that a window hidden for a moment -- a picker over it --
             * changes nothing: looked at once a second, and the memory's lines once a minute, which say what an app left in
             * the background goes on making.
             */
            if (hot_rests()) {
                u32 seconds = 0;
                mg_info("hot: the app is not on the screen and nothing of it is heard: the main thread is not sampled meanwhile, "
                        "and the memory's lines come once a minute");
                mg_dvm_jit_cache_save_new("as the app went to the background");
                while (hot_rests() && !mg_run_over()) {
                    mg_sleep_ns(1000000000ull);
                    ++seconds;
                    /* (Memory short in the background too: an app the shell keeps running there goes on using it.) */
                    if (seconds % memory_poll_seconds() == 0) memory_look(mg_time_monotonic_ns());
                    if (seconds % 60 == 0) {
                        mg_dvm_made_say();
                        meter_census();
                    }
                }
                if (mg_run_over()) return;
                mg_info("hot: the main thread is sampled again, after %.0f s", (double)(mg_time_monotonic_ns() - now) / 1e9);
                /* (A wait seen before the rest is counted from here: nobody saw the thread stand in it meanwhile.) */
                wait_since = 0;
                wait_said = false;
                now = mg_time_monotonic_ns();
            }
            since = now;
        }
    }
}

static void hot_start(void)
{
    mg_thread *t = mg_thread_start(hot_main, NULL, (size_t)64 << 10, "hot");
    if (t) mg_thread_detach(t);
}

/*
 * The sampler (hot_main) watches the app's main thread from now on, once: from the moment the app starts on it
 * (megler.Native.mainStarted, which megler.AppRunner.run calls first), or else from its first frame. It began at the first
 * frame alone, and an app whose main thread never got to one said nothing of where its time went, nor of a wait it stood
 * in: Apktool M on a Lumia 650 stayed on Megler's "starting" for minutes in its Application.onCreate, its log silent for 90 s.
 */
static void hot_watch(const mg_dvm_thread *t)
{
    if (g_hot_main || !t) return;
    g_hot_main = t;
#ifdef MG_WP81
    mg_info("wp81-thread: %u", t->id);
#endif
    /* (The processor's profile says where its native code ran, apart from the other threads': run/mg_cpu.c.) */
    mg_cpu_main_thread((void *)t);
    /* (On the main thread itself: the collector lets it make more before it waits for a collection alongside it.) */
    mg_dvm_gc_main_thread();
    hot_start();
}

/* megler.Native.mainStarted(), from megler.AppRunner.run on the app's main thread, before anything of the app runs. */
N(Native_mainStarted)
{
#ifdef MG_WP81
    mg_info("wp81-start: Loading app resources");
#endif
    mg_cpu_mark(MG_CPU_MAIN);
    hot_watch(mg_dvm_self());
}

/* megler.Native.heapBound(largeHeap), from megler.AppRunner as the app is bound: the heap's growth limit under ART (artvm/mg_artvm.c). */
N(Native_heapBound)
{
    if (mg_artvm_routed()) mg_artvm_heap_bound(c->args[0].z != 0);
}

/* megler.Native.heapLimitMb(): ActivityManager.getMemoryClass's, the heap's growth limit under ART, 0 where none is set. */
N(Native_heapLimitMb)
{
    c->ret.i = (i32)mg_artvm_heap_limit_mb();
}

#ifdef MG_WP81
/* The Android 9 Conscrypt bundled here keeps possible chain links in
   intermediateIndex. It searches them after the peer's certificates,
   then validates the full path against the app's own trust anchors.
   Never add these to trustedCertificateIndex or AndroidCAStore. */
static bool seed_intermediates(mg_jobj *delegate)
{
    mg_jvalue index, factory, collection, it, arg, more;
    char *path = mg_sprintf("%s/etc/security/intermediates.pem", J.root);
    size_t size = 0;
    u8 *pem = mg_file_read_all(path, &size);
    free(path);
    if (!pem) return false;
    arg.l = bytes_of(pem, size);
    free(pem);
    if (!arg.l) return false;
    mg_jvalue input = { .l = mg_dvm_new("java/io/ByteArrayInputStream", "([B)V", &arg) };
    if (!input.l) return false;
    arg.l = mg_dvm_new_string("X.509");
    if (!arg.l || !mg_dvm_call_static("java/security/cert/CertificateFactory", "getInstance",
            "(Ljava/lang/String;)Ljava/security/cert/CertificateFactory;", &arg, &factory) || !factory.l ||
        !mg_dvm_call_virtual(factory.l, "generateCertificates", "(Ljava/io/InputStream;)Ljava/util/Collection;",
                             &input, &collection) || !collection.l ||
        !mg_dvm_call_virtual(collection.l, "iterator", "()Ljava/util/Iterator;", NULL, &it) || !it.l) return false;

    if (!mg_dvm_get_field(delegate, "intermediateIndex", &index) || !index.l) return false;

    int count = 0;
    for (;;) {
        if (!mg_dvm_call_virtual(it.l, "hasNext", "()Z", NULL, &more)) return false;
        if (!more.z) break;
        if (!mg_dvm_call_virtual(it.l, "next", "()Ljava/lang/Object;", NULL, &arg) || !arg.l ||
            !mg_dvm_call_virtual(index.l, "index", "(Ljava/security/cert/X509Certificate;)Ljava/security/cert/TrustAnchor;",
                                 &arg, NULL)) return false;
        ++count;
    }
    mg_info("TLS: cached %d intermediate certificates for Usagi", count);
    return count > 0;
}

N(phone_cache_issuers)
{
    if (!seed_intermediates(c->args[0].l)) {
        mg_dvm_clear_pending();
        mg_warn("TLS: could not populate the intermediate certificate cache");
    }
}
#endif

/*
 * megler.Native.startStep(step), from megler.AppRunner on the app's main thread: 1 the Application begins to be made (and
 * attached, its providers installed), 2 its onCreate begins, 3 it has returned, 4 the first activity is launched -- the
 * steps of the startup's line (run/mg_cpu.c).
 */
N(Native_startStep)
{
    static const int steps[] = { -1, MG_CPU_APP_MADE, MG_CPU_ON_CREATE, MG_CPU_ON_CREATE_DONE, MG_CPU_ACTIVITY };
    const i32 step = c->args[0].i;
#ifdef MG_WP81
    static const char *const stages[] = { "", "Loading app components", "Running application startup",
                                          "Preparing the first screen", "Starting the first activity" };
    if (step > 0 && step < (i32)MG_COUNT(stages)) mg_info("wp81-start: %s", stages[step]);
#endif
    if (step > 0 && step < (i32)MG_COUNT(steps)) mg_cpu_mark(steps[step]);
}

/*
 * megler.Native.mainWaitsForMe(): whether the app's main thread stands waiting to enter a monitor that the calling thread
 * holds, or one whose holder waits for one of the calling thread's (mg_dvm_waits_for): it runs nothing until this thread lets
 * its monitor go. megler.MicroG asks while it waits for the main thread to attach Google Play services' Application. False on
 * the main thread, and before the app's main thread has started.
 */
N(Native_mainWaitsForMe)
{
    const mg_dvm_thread *t = g_hot_main;
    c->ret.z = t && t != mg_dvm_self() && mg_dvm_waits_for((mg_dvm_thread *)t, mg_thread_self_id());
}

/*
 * megler.Native.mainStands(notIn): a number for the wait() the app's main thread stands in, or 0 when it is in none or in one
 * of `notIn` (its message queue: there it takes what is posted to it). The number is the time the thread has spent in the
 * waits it has left, which grows as each ends: the same number twice is the same wait, or two with none of any length
 * between them. megler.MicroG asks it to say why the main thread has not attached Google Play services' Application in a
 * quarter of a second: standing in a wait, or busy. The thread's fields alone are read, and the objects compared, not
 * looked into. 0 on the main thread, and before the app's main thread has started.
 */
N(Native_mainStands)
{
    const mg_dvm_thread *t = g_hot_main;
    const mg_jobj *on = t && t != mg_dvm_self() ? t->waiting_on : NULL;
    c->ret.j = !on || on == c->args[0].l ? 0 : (i64)(t->waited_ns + 1);
}

/* megler.Native.frameMark(phase, redrawn), from megler.ViewRoot.doFrame on the main thread. */
N(Native_frameMark)
{
    int phase = c->args[0].i;
    const mg_dvm_thread *self = mg_dvm_self();
    meter_sum now;
    if (M.thread && M.thread != self) return;
    meter_read(&now);
    if (!M.thread) {
        M.thread = self;
#ifdef MG_WP81
        mg_info("wp81-start: Drawing the first frame");
#endif
        /* The first frame: how long the start took, and what the JIT's caches gave it. */
        if (g_java_started_ns) mg_dvm_jit_cache_first_frame(mg_time_monotonic_ns() - g_java_started_ns);
        hot_watch(self);
        M.last = now;
        M.part = PART_BETWEEN;
        meter_start(&M.window, now.wall);
        M.run = M.window;
    }
    meter_advance(&now);
    /* (The startup's line, run/mg_cpu.c: the first frame's layout and draw, and the first frame that drew; each said once.) */
    if (phase == 1) {
        if (!M.run.drawn) mg_cpu_mark(MG_CPU_LAYOUT);
        M.frame_started = now.wall;
        M.part = PART_LAYOUT;
    } else if (phase == 2) {
        if (!M.run.drawn) mg_cpu_mark(MG_CPU_DRAW);
        M.part = PART_DRAW;
    } else if (phase == 3 && M.part != PART_BETWEEN) {
        u64 took = now.wall - M.frame_started;
        meter_window *w[2];
        int i;
        if (c->args[1].i > 0) mg_cpu_mark(MG_CPU_FIRST_FRAME);
        w[0] = &M.window;
        w[1] = &M.run;
        for (i = 0; i < 2; i++) {
            w[i]->frames++;
            if (c->args[1].i > 0) {
                w[i]->drawn++;
                w[i]->redrawn += (u64)c->args[1].i;
            }
            if (took > w[i]->longest) w[i]->longest = took;
        }
        M.part = PART_BETWEEN;
        if (now.wall - M.window.started >= METER_EVERY_NS) {
            meter_line("", &M.window, now.wall);
            meter_start(&M.window, now.wall);
            /* (And under ART, whether the heap's tail is the heap's or the system's yet: artvm/mg_artvm.c, "the heap's tail".) */
            if (mg_artvm_routed()) mg_artvm_heap_tick();
        }
    }
}

/* The app has ended (its main thread, AppRunner.run returned): the window that was not said yet, and the whole run. */
static void meter_end(void)
{
    meter_sum now;
    if (!M.thread || M.thread != mg_dvm_self()) return;
    meter_read(&now);
    meter_advance(&now);
    if (M.window.frames) meter_line("", &M.window, now.wall);
    meter_line("in all, ", &M.run, now.wall);
}

/* ------------------------------------------------------- the main thread */

static void open_apk(int index, const char *host_path)
{
    char err[200];
    if (index >= MAX_APKS || !host_path) return;
    if (mg_zip_open(&J.apk[index], host_path, err, sizeof(err))) {
        J.apk_open[index] = true;
        J.apk_path[index] = mg_strdup(host_path);
    } else if (index != 1) {
        mg_warn("java: %s: %s", host_path, err);
    }
}

/*
 * Google Play services' splits, where they came in several APKs (megler_run_config.gms_splits_dir: the folder's .apk files,
 * named split_<name>.apk as megler_bundle_unpack names those it keeps), each mounted beside GmsCore.apk under the name Android
 * gives an installed split, for megler.MicroG to add to their resources (Native.gmsSplitPaths). Play Store installs Google's
 * own Play services as a base and splits of the phone's density and languages, and a resource whose every value is a
 * density's is in the density's split alone: the Google logo of their account screens (ProductLockupView's default,
 * googlelogo_standard_color_74x24: four densities' PNGs and an anydpi vector, nothing of no density) was not there for an
 * app that hosted them, and "Manage your Google Account" in Play Store ended the app on Resources$NotFoundException
 * (0.1.0.685, the Lumia 650). Their names are the files' own: nothing of the splits is read here, which every app's start
 * would pay for.
 */
static void mount_gms_splits(void)
{
    char **paths = NULL, names[400];
    int n = mg_apk_list_splits(J.config->gms_splits_dir, &paths), i;
    size_t at = 0;
    names[0] = 0;
    for (i = 0; i < n; i++) {
        const char *slash = strrchr(paths[i], '/'), *back = strrchr(paths[i], '\\');
        const char *file = back && (!slash || back > slash) ? back + 1 : slash ? slash + 1 : paths[i];
        char name[96];
        size_t len;
        if (!strncmp(file, "split_", 6)) file += 6;
        mg_strlcpy(name, file, sizeof(name));
        len = strlen(name);
        if (len > 4 && !strcmp(name + len - 4, ".apk")) name[len - 4] = 0;
        if (!name[0]) continue;
        if (J.ngms_splits == MAX_GMS_SPLITS) {
            mg_warn("java: Google Play services have more than %d splits: %s and those after it are left out", MAX_GMS_SPLITS, name);
            break;
        }
        J.gms_guest_splits[J.ngms_splits] = mg_sprintf("/system/priv-app/GmsCore/split_%s.apk", name);
        mg_fs_mount(J.gms_guest_splits[J.ngms_splits], paths[i]);
        J.ngms_splits++;
        if (at + strlen(name) + 3 < sizeof(names)) at += (size_t)snprintf(names + at, sizeof(names) - at, "%s%s", at ? ", " : "", name);
    }
    if (J.ngms_splits) mg_info("java: Google Play services are in %d APKs, their base and the split%s %s", J.ngms_splits + 1, J.ngms_splits == 1 ? "" : "s", names);
    mg_apk_free_list(paths, n);
}

/*
 * Where another app's APK is on the host, as the shell said when it described that app (megler_run_config.apps_dir: the
 * second line of <package>/source.txt, after the description's form); with `say`, said in the log, for the APK is now
 * where the app sees it. NULL when the app is not described, or its APK is not a file this package can see.
 */
static char *other_apk_base(const char *package, bool say)
{
    char *path, *text, *line, *end, *apk = NULL;
    size_t size = 0;
    mg_stat st;
    if (!apps_package_ok(package)) return NULL;
    path = mg_sprintf("%s/%s/source.txt", J.config->apps_dir, package);
    text = (char *)mg_file_read_all(path, &size);
    free(path);
    if (!text) return NULL;
    line = (char *)memchr(text, '\n', size);
    if (line && (end = (char *)memchr(line + 1, '\n', size - (size_t)(line + 1 - text))) != NULL && end > line + 1) {
        *end = 0;
        if (end[-1] == '\r') end[-1] = 0;
        if (mg_path_stat(line + 1, &st, NULL) && !st.is_dir) apk = mg_strdup(line + 1);
    }
    free(text);
    if (apk && say) mg_info("java: the APK of %s is /data/app/%s-1/base.apk, to be read (a path asked for it)", package, package);
    return apk;
}

/*
 * mg_fs_other_apks' `find`: a file of another app's /data/app/<package>-1 on the host -- base.apk its APK (other_apk_base),
 * split_<name>.apk one of its splits, in the folder beside the APK where the shell and the installer keep them (addSplit).
 * NULL when it has none such.
 */
static char *other_apk_find(const char *package, const char *file, void *user)
{
    char *base, *path;
    mg_stat st;
    (void)user;
    if (!strcmp(file, "base.apk")) return other_apk_base(package, true);
    if (strncmp(file, "split_", 6) || !split_name_ok(file + 6) || (base = other_apk_base(package, false)) == NULL) return NULL;
    path = mg_sprintf("%s.splits/%s", base, file);
    free(base);
    if (mg_path_stat(path, &st, NULL) && !st.is_dir) {
        mg_info("java: a split of %s is /data/app/%s-1/%s, to be read (a path asked for it)", package, package, file);
        return path;
    }
    free(path);
    return NULL;
}

/*
 * Gives the APK its Android path, /data/app/<package>-1/base.apk, and tells the runtime that its classes are on the class path under that name. And the
 * splits theirs, beside it, under the names Android gives installed splits (split_config.armeabi_v7a.apk), each a mount of
 * its own file wherever the shell keeps it; those with code are on the class path under their names too.
 */
static void mount_apk(void)
{
    const char *path = J.config->apk_path, *slash = strrchr(path, '/'), *back = strrchr(path, '\\');
    const char *name = back && (!slash || back > slash) ? back + 1 : slash ? slash + 1 : path;
    char *dir = name > path ? mg_strdup(path) : mg_strdup("."), *guest_dir = mg_sprintf("/data/app/%s-1", J.package);
    int i;
    if (name > path) dir[name - path - 1] = 0;
    mg_fs_mount(guest_dir, dir);
    if (J.config->gms_apk_path && strcmp(J.package, "com.google.android.gms") && strcmp(J.package, gms_package())) {
        mg_fs_mount("/system/priv-app/GmsCore/GmsCore.apk", J.config->gms_apk_path);
        if (J.config->gms_splits_dir) mount_gms_splits();
        /* (Their code compiled ahead of time, where an app's compile out of sight made it: artvm/mg_artvm.c, compile_gms.) */
        if (mg_artvm_flagged()) mg_artvm_gms_mount();
    }
    if (J.config->gsf_apk_path && strcmp(J.package, "com.google.android.gsf"))
        mg_fs_mount("/system/priv-app/GoogleServicesFramework/GoogleServicesFramework.apk", J.config->gsf_apk_path);
    /* Each app retains Android's stable base.apk path, regardless of the picked filename. */
    snprintf(J.guest_apk, sizeof(J.guest_apk), "%s/base.apk", guest_dir);
    mg_fs_mount(J.guest_apk, path);
    mg_dvm_dex_source_added(J.guest_apk);
    for (i = 0; i < J.nsplits; i++) {
        J.guest_splits[i] = mg_sprintf("%s/split_%s.apk", guest_dir, J.split_names[i]);
        mg_fs_mount(J.guest_splits[i], J.config->split_apks[i]);
        if (J.split_code[i]) mg_dvm_dex_source_added(J.guest_splits[i]);
        if (J.split_isolated[i]) {
            mg_dvm_isolated_split(J.guest_splits[i], J.config->split_apks[i]);
            mg_info("java: the app loads its splits in isolation (android:isolatedSplits): %s has a class loader of its own", J.split_names[i]);
        }
    }
    if (J.config->apps_dir) mg_fs_other_apks(other_apk_find, NULL);
    free(dir);
    free(guest_dir);
}

/*
 * The host's own fonts (megler_run_config.host_fonts) after Android's in the font list the app's own code reads,
 * /system/etc/fonts.xml: a WebView's Chromium and Flutter draw their text with Skia, which takes its fonts from that list
 * and the files it names, and the root has none for Chinese, Japanese, Korean and more (issue #7: such text in a WebView
 * was boxes). The list is made in Megler's data folder, a file for each app (fonts/<the package>.xml), since two apps
 * may start at once; the root's own is left as it is (bionic/mg_libc_io.c, mg_fs_host_fonts).
 */
static void mount_host_fonts(void)
{
    const megler_host_font *fonts = J.config->host_fonts;
    const char *megler_dir = megler_data_dir();
    int count = J.config->host_font_count, i, n;
    mg_fs_font *given;
    char *list, *made, said[480];
    if (!fonts || count <= 0) return;
    if (!megler_dir || !megler_dir[0]) {
        mg_info("java: the host's %d fonts are not added to Android's font list: there is no folder of Megler's to make the list in", count);
        return;
    }
    if (count > 64) count = 64;
    given = (mg_fs_font *)mg_alloc((size_t)count * sizeof(*given));
    for (i = 0; i < count; i++) {
        given[i].path = fonts[i].path;
        given[i].index = fonts[i].index;
        given[i].langs = fonts[i].langs;
    }
    list = mg_sprintf("%s/etc/fonts.xml", J.root);
    made = mg_sprintf("%s/fonts/%s.xml", megler_dir, J.package);
    n = mg_fs_host_fonts("/system", list, made, given, count, said, sizeof(said));
    if (n)
        mg_info("java: Android's font list (/system/etc/fonts.xml) has %d of the host's %d fonts after its own, for %s", n, count, said);
    else
        mg_info("java: Android's font list is the root's own: none of the host's %d fonts could be added (their files, the root's etc/fonts.xml, or %s)",
                count, made);
    free(list);
    free(made);
    free(given);
}

/*
 * The app's native libraries, where Android puts them when it installs an
 * app: the folder the framework names as ApplicationInfo.nativeLibraryDir
 * (<data>/lib), each a file of its own. The class loader looks there
 * (BaseDexClassLoader.findLibrary, which System.loadLibrary asks, opens the
 * file to see that it is there), and so do apps: loaders that read a
 * library's ELF header to load what it needs first (Facebook's SoLoader, in
 * every React Native app), loaders that sum the files against the APK's
 * entries (ByteDance's librarian), and code that lists the folder. The folder
 * holds this version's libraries and nothing else, as Android's installer
 * leaves it at each update (ld/mg_ld_place.c): a file is written when it is
 * not the APK's entry, as an index in Megler's data folder (lib-index/<the
 * package>) and the APK's central directory say without reading a library, so
 * the second start of an app writes nothing; what an older version had and
 * this one has not is removed. The library that runs is still the APK's,
 * taken from there by the linker (dvm/mg_dvm_jvm.c).
 */
static void place_libraries(void)
{
    const char *data = mg_fs_internal_dir(), *abi = mg_ld_abi(), *megler_dir = megler_data_dir();
    char *guest = mg_sprintf("%s/lib", data ? data : ""), *host = data && data[0] ? mg_fs_host_path(guest) : NULL;
    char *index = megler_dir && megler_dir[0] ? mg_sprintf("%s/lib-index/%s", megler_dir, J.package) : NULL;
    const mg_zip *apks[MG_LD_MAX_APKS];
    mg_ld_placed placed;
    int n = 0;
    if (host && mg_path_mkdirs(host)) {
        mg_ld_add_search_dir(host);
        while (n < MG_LD_MAX_APKS && (apks[n] = mg_ld_apk_at(n)) != NULL) n++;
        mg_ld_place_libs(apks, n, abi, host, index, &placed);
        n = placed.libs;
        if (n) {
            char what[400];
            int w = 0;
            what[0] = 0;
            if (placed.written) w += snprintf(what + w, sizeof(what) - (size_t)w, "%s%d written", w ? ", " : "", placed.written);
            if (placed.summed) w += snprintf(what + w, sizeof(what) - (size_t)w, "%s%d summed against the APK's", w ? ", " : "", placed.summed);
            if (placed.failed) w += snprintf(what + w, sizeof(what) - (size_t)w, "%s%d could not be written", w ? ", " : "", placed.failed);
            if (placed.removed)
                snprintf(what + w, sizeof(what) - (size_t)w, "%s%d of an older version's, which this one has not, removed: %s", w ? "; " : "", placed.removed,
                         placed.removed_names);
            mg_info("java: the app's %d native librar%s (%s) %s in %s%s%s%s", n, n == 1 ? "y" : "ies", abi, n == 1 ? "is" : "are", guest, what[0] ? " (" : "",
                    what, what[0] ? ")" : "");
        } else if (placed.removed) {
            mg_info("java: the app has no native libraries now: %d of an older version's removed from %s: %s", placed.removed, guest, placed.removed_names);
        }
    }
    free(index);
    free(host);
    free(guest);
}

/*
 * Where an exception came from, for a person: the innermost method on its stack trace that is the app's own
 * ("com.example.Main.onCreate"), or, when none of the app's is on it, the innermost of all. Asked of the exception itself
 * (Throwable.getStackTrace), which still has its trace after the framework has logged it. Empty when it has none.
 */
static void thrown_in(mg_jobj *e, char *out, size_t n)
{
    mg_jvalue trace, cls, method;
    u32 i;
    int pass;
    out[0] = 0;
    trace.j = 0;
    if (!e || !mg_dvm_call_virtual(e, "getStackTrace", "()[Ljava/lang/StackTraceElement;", NULL, &trace) || !trace.l) {
        mg_dvm_clear_pending();
        return;
    }
    for (pass = 0; pass < 2 && !out[0]; pass++) {
        for (i = 0; i < trace.l->u.oarr.len && !out[0]; i++) {
            mg_jobj *el = trace.l->u.oarr.v[i];
            char slashed[300];
            const char *name;
            size_t k;
            cls.j = method.j = 0;
            if (!el || !mg_dvm_call_virtual(el, "getClassName", "()Ljava/lang/String;", NULL, &cls) || !mg_dvm_call_virtual(el, "getMethodName", "()Ljava/lang/String;", NULL, &method)) {
                mg_dvm_clear_pending();
                continue;
            }
            name = text_of(cls.l);
            for (k = 0; name[k] && k + 1 < sizeof(slashed); k++) slashed[k] = name[k] == '.' ? '/' : name[k];
            slashed[k] = 0;
            if (pass == 0 && !(mg_dvm_class_exists(slashed) && mg_dvm_class_is_app(mg_dvm_find_class(slashed)))) continue;
            snprintf(out, n, "%s.%s", name, text_of(method.l));
        }
    }
    mg_dvm_clear_pending();
}

/* Cuts a text to `max` bytes with "..." for the rest, at a character's boundary (the text is UTF-8). */
static void clip(char *s, size_t max)
{
    size_t k;
    if (strlen(s) <= max || max < 4) return;
    for (k = max - 3; k > 0 && ((u8)s[k] & 0xC0) == 0x80; k--) { }
    memcpy(s + k, "...", 4);
}

/*
 * An exception and its causes as the runtime describes them, "A: text | caused by B: text | caused by C: text", made
 * short enough for a dialog: the exception itself and the innermost cause, which is the one that says what went wrong,
 * each cut to 150 bytes, and what lies between left to the log. The result is at most some 330 bytes.
 */
static void shorten(char *what)
{
    static const char sep[] = " | caused by ";
    char first[160], last[160], *cause = strstr(what, sep), *inner = cause;
    if (!cause) {
        clip(what, 150);
        return;
    }
    while (strstr(inner + 1, sep)) inner = strstr(inner + 1, sep);
    mg_strlcpy(last, inner + sizeof(sep) - 1, sizeof(last));
    *cause = 0;
    mg_strlcpy(first, what, sizeof(first));
    clip(first, 150);
    clip(last, 150);
    snprintf(what, 340, "%s, caused by %s", first, last);
}

/* A flag trace-calls-<prefix>: the calls of the classes under that prefix are said (mg_dvm_call_trace_add); trace-calls-within-<prefix>:
   the calls made inside theirs (mg_dvm_call_trace_within_add). */
/*
 * The profile of the app's, as the Android shell writes it into the data folder (docs/ANDROID.md, "Profiles"): the API level
 * it is told -- the flag sdk-<N>, Build.VERSION.SDK_INT and ro.build.version.sdk -- and Build's fields among the properties
 * of its props.txt, the Java side of what mg_bionic.c gives native code (profile_prop). The framework's own classes keep
 * the level they were compiled for (34): what an app reads of Build is what changes.
 */
static const struct { const char *cls, *field, *prop; } k_profile_build[] = {
    { "android/os/Build$VERSION", "RELEASE", "ro.build.version.release" },
    { "android/os/Build$VERSION", "INCREMENTAL", "ro.build.version.incremental" },
    { "android/os/Build$VERSION", "SECURITY_PATCH", "ro.build.version.security_patch" },
    { "android/os/Build", "ID", "ro.build.id" },
    { "android/os/Build", "DISPLAY", "ro.build.display.id" },
    { "android/os/Build", "FINGERPRINT", "ro.build.fingerprint" },
    { "android/os/Build", "MODEL", "ro.product.model" },
    { "android/os/Build", "BRAND", "ro.product.brand" },
    { "android/os/Build", "PRODUCT", "ro.product.name" },
    { "android/os/Build", "DEVICE", "ro.product.device" },
    { "android/os/Build", "BOARD", "ro.product.board" },
    { "android/os/Build", "MANUFACTURER", "ro.product.manufacturer" },
    { "android/os/Build", "HARDWARE", "ro.hardware" },
};

static void profile_sdk_flag(const char *rest, void *user)
{
    int n = atoi(rest);
    if (n >= 16 && n <= 99) *(int *)user = n;
}

static void profile_build_prop(const char *name, const char *value, void *user)
{
    size_t i;
    (void)user;
    /* (Again for native code: the framework's own Build fields were just given to the properties above, over the profile's.) */
    mg_sysprop_set(name, value);
    for (i = 0; i < MG_COUNT(k_profile_build); i++) {
        mg_jvalue v;
        if (strcmp(name, k_profile_build[i].prop)) continue;
        v.j = 0;
        v.l = mg_dvm_new_string(value);
        if (!v.l || !mg_dvm_set_static(k_profile_build[i].cls, k_profile_build[i].field, v)) mg_dvm_clear_pending();
    }
}

/*
 * The API level the app's native code is told (ro.build.version.sdk, android_get_device_api_level) when its Java is told
 * `java_level`: under ART on 32-bit ARM, ART 9's 28 where Java's is later and the app runs on 28 (its minSdkVersion), as
 * main_thread says why -- TikTok's libart_sym.so reads ART's own structures by it, and TikTok Lite's profile tells its
 * Java 31; else Java's.
 */
static int native_level(int java_level)
{
#if MG_ARCH_ARM32
    if (mg_artvm_flagged() && java_level > 28 && J.min_sdk <= 28) return 28;
#endif
    return java_level;
}

static void apply_profile(void)
{
    int sdk = 0;
    char from[120];
    mg_flags_each("sdk-", profile_sdk_flag, &sdk);
    if (sdk) snprintf(from, sizeof(from), "the flag sdk-%d", sdk);
    /* (A compatibility profile's level where the user's flag says none: mg_java_compat.c.) */
    if (!sdk && mg_java_compat_sdk()) {
        sdk = mg_java_compat_sdk();
        snprintf(from, sizeof(from), "%s's compatibility profile", mg_java_compat_name());
    }
    if (sdk) {
        mg_jvalue v;
        char level[16];
        v.j = 0;
        v.i = sdk;
        if (mg_dvm_set_static("android/os/Build$VERSION", "SDK_INT", v)) {
            snprintf(level, sizeof(level), "%d", native_level(sdk));
            mg_sysprop_set("ro.build.version.sdk", level);
            if (native_level(sdk) != sdk)
                mg_info("java: the app is told it runs on API %d (%s), its native code API %d, ART 9's", sdk, from, native_level(sdk));
            else
                mg_info("java: the app is told it runs on API %d (%s)", sdk, from);
        } else {
            mg_dvm_clear_pending();
        }
    }
    /* A compatibility profile's device, then the user's props.txt over it. */
    mg_java_compat_props_each(profile_build_prop, NULL);
    mg_props_each(profile_build_prop, NULL);
}

/* The flag string-swap-<old>=<new>: a string constant of the app's code given to it as another (mg_dvm_string_swap_add). */
static void string_swap_flag(const char *rest, void *user)
{
    char why[160];
    (void)user;
    snprintf(why, sizeof(why), "the flag string-swap-%.120s", rest);
    mg_dvm_string_swap_add(rest, why);
}

static void call_trace_flag(const char *rest, void *user)
{
    (void)user;
    if (!strncmp(rest, "within-", 7)) mg_dvm_call_trace_within_add(rest + 7);
    else mg_dvm_call_trace_add(rest);
}

/*
 * The platform's libraries the app's class loader has before the app's own code, as Android's LoadedApk puts a shared
 * library's jar ahead of the APK: Android's legacy Apache HTTP client (org.apache.http.legacy.dex in the Android root's
 * framework, tools/dvm-android-root.sh), when apache_http_wanted says so. Instagram's network library (liger) finds
 * org.apache.http.Header in its JNI_OnLoad; without it its start ended in "Failed to call JNI_OnLoad from 'liger'". And
 * android.test.base (android.test.base.dex, Megler's own: core/shared-libraries), when test_base_wanted says so: Zombie Road
 * Trip 3.30's Facebook SDK asserts with junit.framework.Assert that its activity callbacks are on the main thread, and the
 * app ended at its first activity's onCreate on "NoClassDefFoundError: junit/framework/Assert" (a Lumia 950, 0.1.0.681).
 * A library's absence from the root is said and the app runs on.
 */
static void add_shared_libraries(void)
{
    char *path;
    if (J.test_base) {
        path = mg_sprintf("%s/framework/android.test.base.dex", J.root);
        if (mg_dvm_add_app_library_file(path)) mg_info("java: the app's class path has android.test.base (JUnit 3's junit.framework, android.test) before its own code");
        else mg_warn("java: the app gets android.test.base (JUnit 3's junit.framework, android.test), and it is not in the Android root (%s)", path);
        free(path);
    }
    if (!J.apache_http) return;
    path = mg_sprintf("%s/framework/org.apache.http.legacy.dex", J.root);
    if (mg_artvm_routed() ? mg_artvm_add_app_library(path) : mg_dvm_add_dex_file(path))
        mg_info("java: the app's class path has Android's legacy Apache HTTP client (org.apache.http.legacy) before its own code");
    else mg_warn("java: the app asks for Android's legacy Apache HTTP client (org.apache.http.legacy), and it is not in the Android root (%s)", path);
    free(path);
}

/*
 * An app of the platform's own -- its manifest's sharedUserId is android.uid.system, as Android's Settings' is -- uses the
 * platform's hidden classes as freely as its public ones: Settings 9 names 225 classes of Android 9's framework that
 * Megler's does not have (android.provider.SearchIndexablesProvider, android.util.KeyValueListParser,
 * com.android.internal.*), and ended at its start on the first of them; and of its telephony classes (telephony-common,
 * ims-common: com.android.internal.telephony.PhoneStateIntentReceiver, which its airplane mode switch makes). Such an app has Android 9's own framework on its
 * class path after Megler's (framework/platform-framework*.dex, tools/dvm-android-root.sh): a class Megler's framework has
 * is Megler's, and one it lacks is the platform's own -- but for the interfaces and classes Megler's has only as generated,
 * empty stand-ins (core/framework/gen-src: INotificationManager, PasswordMetrics, RecurrenceRule), whose places the
 * platform's take (mg_dvm_fill_empty_interfaces). Any other app has Megler's alone, as before.
 */
static void add_platform_framework(void)
{
    static const char *const parts[] = { "platform-framework.dex", "platform-framework-classes2.dex", "platform-framework-classes3.dex",
                                         "platform-telephony-common.dex", "platform-ims-common.dex" };
    int i, added = 0;
    if (!J.platform_app) return;
    /* (Its interfaces and classes in place of Megler's generated empty ones: mg_dvm_fill_empty_interfaces.) */
    mg_dvm_fill_empty_interfaces(true);
    for (i = 0; i < (int)MG_COUNT(parts); i++) {
        char *path = mg_sprintf("%s/framework/%s", J.root, parts[i]);
        added += mg_dvm_add_dex_file(path) ? 1 : 0;
        free(path);
    }
    mg_dvm_fill_empty_interfaces(false);
    if (added) mg_info("java: an app of the platform's own: Android 9's framework is on its class path after Megler's (%d files)", added);
    else mg_warn("java: an app of the platform's own, and Android 9's framework is not in the Android root (framework/platform-framework.dex)");
}

/*
 * The framework's further DEX files, where it has outgrown one -- a DEX file holds 65536 methods, fields and types of each
 * kind at most, and d8 writes megler-framework-classes2.dex and on beside megler-framework.dex once it has more
 * (tools/build-framework.sh) -- after the first and before anything else: a class of Megler's framework is Megler's in
 * whichever of them d8 put it, before Android 9's own for an app of the platform's.
 */
static int add_framework_parts(void)
{
    int n, added = 0;
    for (n = 2; n < 10; n++) {
        char *path = mg_sprintf("%s/framework/megler-framework-classes%d.dex", J.root, n);
        mg_stat st;
        bool there = mg_path_stat(path, &st, NULL) && !st.is_dir;
        if (there) {
            if (mg_dvm_add_dex_file(path)) added++;
            else mg_err("java: the Java framework's DEX file %s cannot be added: the classes d8 put there are missing", path);
        }
        free(path);
        if (!there) break;
    }
    return added;
}

/* The framework's methods that are signatures alone, beside it in the Android root: each one's first call is said (mg_dvm_stubs_load). */
static void stubs_load(void)
{
#ifdef MG_WP81
    // Load phone overrides first. Dalvik keeps the first class definition.
    static const char *const overlays[] = {
        "phone-ui.dex", "phone-egl.dex", "phone-motion.dex", "phone-reader.dex", "phone-orientation.dex", "phone-issuers.dex"
    };
    for (size_t i = 0; i < MG_COUNT(overlays); ++i) {
        const char *name = overlays[i];
        if (!strcmp(name, "phone-issuers.dex") && strcmp(J.package, "org.draken.usagi")) continue;
        char *file = mg_sprintf("%s/framework/%s", J.root, name);
        if (!mg_dvm_add_dex_file(file)) mg_warn("framework: %s unavailable", name);
        free(file);
    }
#endif
    char *path = mg_sprintf("%s/framework/megler-stubs.txt", J.root);
    if (!mg_dvm_stubs_load(path)) mg_info("api: no list of the framework's methods that are signatures alone (%s): their calls are not said", path);
    free(path);
}

/*
 * The JIT's caches (dvm/mg_dvm_jit_cache.c, docs/JIT.md "Kept between runs"): the framework's code in the shared storage's
 * folder, which every app's package shares on a phone; the app's beside its private folder, out of its sight.
 */
static void jit_cache_dirs(void)
{
    char *framework = mg_sprintf("%s/jit-cache", megler_storage_dir()), *app = mg_sprintf("%s/apps/%s/jit-cache", megler_data_dir(), mg_fs_package());
    mg_dvm_jit_cache_dirs(framework, app);
    free(framework);
    free(app);
}

/*
 * The natives in C of the framework (and the drivers' hosts they report to). With the flag art they come before the first
 * Java runs (main_thread): ART binds a native when it is first called, and a class whose static initialiser calls one not
 * registered yet fails for good, where Megler's runtime looks again at the next call.
 */
static bool natives_registered;

static void register_natives(void)
{
    natives_registered = true;
    if (mg_artvm_routed()) mg_dvm_art_register_on_art();
    mg_dvm_register(k_native);
    mg_dvm_register(k_absent);
    mg_dvm_register(mg_java_sqlite_natives());
    mg_dvm_register(mg_java_webview_natives());
    mg_dvm_register(mg_java_audio_natives());
    mg_java_media_set_host(&J.config->codec);
    mg_dvm_register(mg_java_media_natives());
    mg_java_camera_set_host(&J.config->camera);
    mg_dvm_register(mg_java_camera_natives());
    mg_java_location_set_host(&J.config->location);
    mg_dvm_register(mg_java_location_natives());
    mg_dvm_register(mg_java_sensors_natives());
    mg_dvm_register(mg_java_bluetooth_natives());
    mg_dvm_register(mg_java_nfc_natives());
    mg_java_wifi_set_host(&J.config->wifi);
    mg_dvm_register(mg_java_wifi_natives());
    mg_java_gfx_set_host(&J.config->gfx);
    mg_java_gfx_set_present(present, NULL);
    mg_java_gfx_set_present_canvas(present_canvas, NULL);
    mg_java_gfx_set_present_probe(mg_java_gl_views_probe_due, mg_java_gl_views_probe);
    mg_java_gfx_set_present_part(present_part);
    /* What C keeps of the app's objects across calls: the collector keeps it too. */
    mg_dvm_add_root(&J.clipboard);
#ifdef MG_WP81
    mg_dvm_add_root(&J.camera_listing);
#endif
    mg_dvm_register(mg_java_gfx_natives());
    mg_dvm_register(mg_java_ndk_natives());
    /* OpenGL ES and EGL from Java, and the window they are shown in: composed by the shell where it can. (At the surface's
       size as the app starts; the composing follows the views' picture when the surface changes, mg_java_gl_views.) */
    {
        mg_surface sf;
        mg_run_surface(&sf);
        mg_java_gl_start(sf.width, sf.height, show);
    }
    mg_java_gl_set_shell(&J.config->gfx);
    mg_dvm_register(mg_java_gles_natives());
    mg_dvm_register(mg_java_gl_natives());
}

static MG_HOSTCB void main_thread(void *arg)
{
    char *framework = mg_sprintf("%s/framework/megler-framework.dex", J.root), *res = mg_sprintf("%s/framework/framework-res.apk", J.root);
    char why[1600], stack[8000];
    mg_jvalue args[2];
    int i;
    (void)arg;
    g_java_started_ns = mg_time_monotonic_ns();
#ifdef MG_WP81
    mg_info("wp81-start: Loading Android");
#endif
    /*
     * Android's main thread is one of the app's own: libcore's native libraries run on it. And the app in front has its UI
     * thread at nice -10 (ActivityManagerService's TOP_APP_PRIORITY_BOOST, Android 9), above the app's other threads at 0:
     * here above normal (mg_gthread_set_nice), as the app's own Process.setThreadPriority(-10) puts it. Facebook sets that
     * again every two seconds; an app that never asks had its UI thread at the host's normal, where nothing said why. And
     * put back to nice 0 by the app, it stays at normal (mg_gthread_set_ui).
     */
    mg_gthread_set_ui(mg_gthread_self());
    mg_gthread_set_nice(mg_gthread_self(), -10);
    jit_cache_dirs();
    /* (Before either runtime starts: under ART they go to its class linker as it is made, artvm/mg_artvm.c.) */
    mg_flags_each("string-swap-", string_swap_flag, NULL);
    /* The app's compatibility profile, if it has one and the phone needs it (mg_java_compat.c); not where the process only
       compiles the app's code (its string swaps would not reach dex2oat in any case). */
    mg_java_media_set_host(&J.config->codec);
    if (!mg_compile_only()) mg_java_compat_decide(J.package, J.min_sdk);
    why[0] = 0;
    if (!mg_dvm_start_android(J.root)) snprintf(why, sizeof(why), "the Java runtime did not start on the Android root %s", J.root);
    else if (mg_cpu_mark(MG_CPU_RUNTIME), stubs_load(), !mg_dvm_add_dex_file(framework)) snprintf(why, sizeof(why), "the Java framework is not in the Android root (%s)", framework);
    else if (add_framework_parts(), add_platform_framework(), mg_dvm_app_follows(), add_shared_libraries(), mg_dvm_add_apk(J.config->apk_path) < 1)
        snprintf(why, sizeof(why), "the APK has no classes.dex that can be read");
    if (!why[0]) mg_cpu_mark(MG_CPU_DEX);
    if (!why[0] && mg_artvm_routed()) register_natives();
    if (!why[0]) {
        mg_jvalue sdk;
        static const struct { const char *cls, *field, *prop; } build_props[] = {
            { "android/os/Build$VERSION", "RELEASE", "ro.build.version.release" },
            { "android/os/Build$VERSION", "INCREMENTAL", "ro.build.version.incremental" },
            { "android/os/Build$VERSION", "SECURITY_PATCH", "ro.build.version.security_patch" },
            { "android/os/Build", "ID", "ro.build.id" },
            { "android/os/Build", "DISPLAY", "ro.build.display.id" },
            { "android/os/Build", "FINGERPRINT", "ro.build.fingerprint" },
            { "android/os/Build", "MODEL", "ro.product.model" },
            { "android/os/Build", "BRAND", "ro.product.brand" },
            { "android/os/Build", "PRODUCT", "ro.product.name" },
            { "android/os/Build", "DEVICE", "ro.product.device" },
            { "android/os/Build", "BOARD", "ro.product.board" },
            { "android/os/Build", "MANUFACTURER", "ro.product.manufacturer" },
            { "android/os/Build", "HARDWARE", "ro.hardware" },
        };
        size_t prop_index;
        if (mg_flag("trace-monitors")) mg_dvm_monitor_trace_start();
        if (mg_flag("trace-stacks")) mg_dvm_stacks_trace_start();
        mg_flags_each("trace-calls-", call_trace_flag, NULL);
        /*
         * One process, one answer to "which Android is this": what the framework's Build.VERSION.SDK_INT tells the app's Java
         * is what its native code is told too (the property, android_get_device_api_level, AConfiguration_getSdkVersion).
         */
        sdk.j = 0;
        if (mg_dvm_get_static("android/os/Build$VERSION", "SDK_INT", &sdk) && sdk.i > 0) {
            char level[16];
            snprintf(level, sizeof(level), "%d", (int)sdk.i);
#if MG_ARCH_ARM32
            /*
             * Under ART, native code is told the Android whose runtime it is: ART 9's, API 28. Libraries that read ART's
             * own structures pick their layout by this level (TikTok's libart_sym.so, ArtRuntime::GetClassLinkerIndex),
             * and Android 14's layout read in ART 9's Runtime was an access violation. Java's SDK_INT stays the
             * framework's, whose API it is.
             *
             * Never an Android older than the app runs on, though: no Android runs an app below its minSdkVersion, and
             * native code built for that minimum may check it. Facebook's (minSdkVersion 30) does, in its libdexload.so
             * as it loads at its start (fbandroid/native/build/build.cpp: "Device SDK version should have been at least
             * 30 but was 28") and aborts. Such an app's native code is told the framework's level, Java's.
             */
            if (mg_artvm_flagged() && sdk.i > 28 && J.min_sdk <= 28) {
                mg_info("java: native code is told API 28, ART 9's, though the framework's Java says %d", (int)sdk.i);
                snprintf(level, sizeof(level), "28");
            } else if (mg_artvm_flagged() && sdk.i > 28) {
                mg_info("java: native code is told API %d, the framework's, not ART 9's 28: the app runs on Android API %d and later "
                        "(its minSdkVersion)", (int)sdk.i, J.min_sdk);
            }
#endif
            mg_sysprop_set("ro.build.version.sdk", level);
        } else {
            mg_dvm_clear_pending();
        }
        /* Java apps use the framework overlay's Build. Native libraries in the same
           process must report the same release, build and device via system properties. */
        for (prop_index = 0; prop_index < MG_COUNT(build_props); prop_index++) {
            mg_jvalue value;
            const char *text;
            if (!mg_dvm_get_static(build_props[prop_index].cls, build_props[prop_index].field, &value) || !value.l) {
                mg_dvm_clear_pending();
                continue;
            }
            text = mg_dvm_string_utf8(value.l);
            if (text) mg_sysprop_set(build_props[prop_index].prop, text);
        }
        /* The app's profile (the flag sdk-<N>, props.txt), over what the framework says of itself: docs/ANDROID.md. */
        apply_profile();
        /*
         * A feature split's code joins the app's class path after the base's, as its class loader has it on Android -- but for
         * an app with android:isolatedSplits, whose base loader has none of its feature splits: each of those is loaded by a
         * class loader of its own, which the framework makes over it (megler.Splits), its classes a scope of their own
         * (mg_dvm_isolated_split).
         */
        for (i = 0; i < J.nsplits; i++) J.split_code[i] = !J.split_isolated[i] && mg_dvm_add_apk(J.config->split_apks[i]) > 0;
        mount_apk();
        mount_host_fonts();
        place_libraries();
        open_apk(0, J.config->apk_path);
        open_apk(1, res);
        for (i = 0; i < J.nsplits; i++) open_apk(FIRST_SPLIT_APK + i, J.config->split_apks[i]);
        if (!J.apk_open[1]) mg_info("java: no framework-res.apk in the Android root: the platform's own resources (themes, widgets' pictures) are not there");
        if (!natives_registered) register_natives();
        memset(args, 0, sizeof(args));
        args[0].l = mg_dvm_new_string(J.activity);
        args[1].l = J.application[0] ? mg_dvm_new_string(J.application) : NULL;
        mg_info("java: starting %s%s%s", J.activity, J.application[0] ? " in " : "", J.application);
        mg_cpu_mark(MG_CPU_NATIVES);
        if (!mg_dvm_call_static("megler/AppRunner", "run", "(Ljava/lang/String;Ljava/lang/String;)V", args, NULL)) {
            /*
             * An exception nothing caught came all the way up the main thread: thrown in an activity's onCreate, a
             * listener, a message. Android ends the app there as well -- its default handler logs "FATAL EXCEPTION: main",
             * kills the process and tells the user that the app has stopped -- so there is nothing to carry on with. What is
             * left to do is to say why, once, in a sentence a person can be shown: the exception, and the method of the
             * app's that threw it. The whole stack is in the log.
             */
            char what[2400], where[300];
            mg_jobj *thrown = mg_dvm_pending();
            stack[0] = 0;
            mg_dvm_pending_stacks(stack, sizeof(stack));
            if (!mg_dvm_describe_pending(what, sizeof(what))) mg_strlcpy(what, "an exception", sizeof(what));
            mg_dvm_clear_pending();
            mg_err("java: the main thread ended with %s", what);
            {
                /*
                 * Its stack and its causes', whole, a few frames to a line of the log (which holds 1024 bytes): one thrown
                 * from a layout's view has twenty of the inflater's frames above the app's own, and in one line with the
                 * exception it stopped at "at android.view." (Niagara Launcher's); and what went wrong is the cause's, where
                 * the cause was thrown (XDurak's InstantiationException is an Xposed class's static initializer's).
                 */
                const char *p = stack;
                while (*p) {
                    const char *end = p, *cut = NULL;
                    while (*end && end - p < 900) {
                        if (*end == '\n') cut = end;
                        end++;
                    }
                    if (!*end || !cut) cut = end;
                    mg_err("java:\n%.*s", (int)(cut - p), p);
                    p = *cut == '\n' ? cut + 1 : cut;
                }
            }
            thrown_in(thrown, where, sizeof(where));
#if defined(MG_WP81)
            /* The phone can page through the cause chain. Keep the resource path. */
            snprintf(why, sizeof(why), "%s%s%s", what, where[0] ? "\nIn " : "", where);
#else
            shorten(what);
            snprintf(why, sizeof(why), "the app stopped because nothing caught %s%s%s%s, which ends an app on Android too", what, where[0] ? " (in " : "", where, where[0] ? ")" : "");
#endif
        }
        /* The last frame handed to the render thread shown before the app is said to have ended. */
        mg_java_gfx_frames_wait();
        meter_end();
        /* What this run compiled kept for the next (dvm/mg_dvm_jit_cache.c): an app's end, by its own finish or an exception nothing caught. */
        mg_dvm_jit_cache_save_new("as the app ended");
    }
    free(framework);
    free(res);
    /* A camera the app left open is let go of: its light off, the phone's camera free for whatever comes next. */
    mg_java_camera_close_all();
    J.end_status = why[0] ? -1 : 0;
    mg_strlcpy(J.end_reason, why[0] ? why : J.stop ? mg_run_stopped_reason() : "", sizeof(J.end_reason));
    mg_atomic_xchg(&J.ended, 1);
    /* The reason is megler_last_error's too: the shell may ask after the app is gone. */
    if (why[0]) mg_run_set_error("%s", why);
    if (why[0]) mg_run_ended(-1, why);
    else mg_run_ended(0, J.stop ? mg_run_stopped_reason() : NULL);
}

void mg_java_suspending(void) { mg_dvm_jit_cache_save_new("as the app was suspended"); }

bool mg_java_ended(int *status, const char **reason)
{
    if (!J.ended) return false;
    if (status) *status = J.end_status;
    if (reason) *reason = J.end_reason;
    return true;
}

/*
 * The Android the app is made for, as the package manager reads it: its manifest's target, else its minimum, else Android 1.
 * (YouTube 2.4.4, of 2011, names neither: made for Android 1 so, it has the Apache HTTP client below, without which it ended
 * at its start on NoClassDefFoundError: org/apache/http/params/BasicHttpParams.)
 */
static int target_sdk(const mg_apk_info *info)
{
    return info->target_sdk > 0 ? info->target_sdk : info->min_sdk > 0 ? info->min_sdk : 1;
}

/*
 * Whether the app gets Android's old Apache HTTP client, org.apache.http.legacy, on its class path: as Android 9's package
 * manager gives it -- to an app whose manifest asks for it (<uses-library>, required or not) and to every app that targets
 * an Android before 9 (OrgApacheHttpLegacyUpdater). Since Android 9 it is not on the boot class path, so an app that has
 * its own copy of those classes and asks for neither keeps its own.
 */
static bool apache_http_wanted(const mg_apk_info *info)
{
    int i;
    if (target_sdk(info) < 28) return true;
    for (i = 0; i < info->nuses_libraries; i++)
        if (!strcmp(info->uses_libraries[i], "org.apache.http.legacy")) return true;
    return false;
}

/*
 * Whether the app gets android.test.base -- JUnit 3's junit.framework and Android's android.test base classes -- on its class
 * path, as the package manager of Android 14, the Android Megler says it is, gives it (AndroidTestBaseUpdater): to every app
 * that targets Android 10 or before, and to one whose manifest asks for it or for android.test.runner, which is built on it
 * (<uses-library>, required or not). Up to Android 9 those classes were on the boot class path, every app's; an app made
 * for Android 11 or later that asks for neither keeps its own copy of them, or has none.
 */
static bool test_base_wanted(const mg_apk_info *info)
{
    int i;
    if (target_sdk(info) <= 29) return true;
    for (i = 0; i < info->nuses_libraries; i++)
        if (!strcmp(info->uses_libraries[i], "android.test.base") || !strcmp(info->uses_libraries[i], "android.test.runner")) return true;
    return false;
}

static bool java_start(const megler_run_config *config, const mg_apk_info *info)
{
    mg_stat st;
    char *probe;
    int i;
    memset(&J, 0, sizeof(J));
    mg_lock_init(&J.lock);
    J.lock.name = "the main loop's lock (input, APKs)";
    J.config = config;
    mg_process_exit_hook = process_exited;
    J.root = config->android_root && config->android_root[0] ? mg_strdup(config->android_root) : mg_sprintf("%s/android", megler_package_dir());
    /* ART or Megler's VM, by whether this root has ART and the flags (artvm/mg_artvm.c). */
    mg_artvm_set_root(J.root);
    mg_strlcpy(J.activity, info->activity, sizeof(J.activity));
    mg_strlcpy(J.application, info->application, sizeof(J.application));
    mg_strlcpy(J.package, info->package, sizeof(J.package));
    J.apache_http = apache_http_wanted(info);
    J.test_base = test_base_wanted(info);
    J.platform_app = !strcmp(info->shared_user_id, "android.uid.system");
    J.min_sdk = info->min_sdk;
    /* The splits, in megler_run's order, which is info->splits' (run/mg_run.c): as many as the framework reads. */
    J.nsplits = config->split_count < info->nsplits ? config->split_count : info->nsplits;
    if (J.nsplits > MAX_SPLITS) {
        mg_warn("java: the app has %d splits, reading the first %d", J.nsplits, MAX_SPLITS);
        J.nsplits = MAX_SPLITS;
    }
    for (i = 0; i < J.nsplits; i++) {
        mg_strlcpy(J.split_names[i], info->splits[i], sizeof(J.split_names[0]));
        J.split_isolated[i] = info->isolated_splits && info->split_feature[i];
        /* (Under ART, those on the app's class loader after its base, for their code compiled ahead of time with it.) */
        if (!J.split_isolated[i]) mg_artvm_note_split(config->split_apks[i], J.split_names[i]);
    }
    /* (Under ART, Google Play services' APKs that run in this app's process, for their code compiled ahead of time once.) */
    if (config->gms_apk_path && strcmp(J.package, "com.google.android.gms") && strcmp(J.package, gms_package()))
        mg_artvm_note_gms(config->gms_apk_path, config->gms_splits_dir);
    if (config->gsf_apk_path && strcmp(J.package, "com.google.android.gsf")) mg_artvm_note_gsf(config->gsf_apk_path);
    /* The battery the app starts with is not news to it; what it becomes afterwards is (battery_news). */
    J.battery_changes = mg_battery_changes();
    mg_battery_read(&J.battery);
    /* And the network likewise (network_news). */
    J.network_changes = mg_network_changes();
    mg_network_read(&J.network);
    /* And the sound's output (audio_output_news). */
    J.audio_output_changes = mg_audio_output_changes();
    mg_audio_output_read(&J.audio_output);
    /* And Windows' volume (media_volume_news): the app reads it as it is when it first asks (Native.mediaVolume). */
    J.media_volume_changes = mg_media_volume_changes();
    probe = mg_sprintf("%s/framework/core-oj.dex", J.root);
    if (!mg_path_stat(probe, &st, NULL)) {
        mg_run_set_error("this app is Java, and the files to run Java (Android's libcore and the framework) are not in %s", J.root);
        free(probe);
        return false;
    }
    free(probe);
    if (!J.activity[0]) {
        mg_run_set_error("the manifest names no launcher activity");
        return false;
    }
    /*
     * The surface the app starts on: mg_run_start made it the config's, and a test that starts this driver without megler_run
     * has it made so here. A change from now on is the app's news at its next poll (surface_news), one said before this
     * included, for the framework reads the size as it starts.
     */
    if (!mg_run_active()) mg_run_surface_start(config->width, config->height, config->density_dpi, config->rotation);
    J.orientation = -2;
    {
        mg_surface sf;
        mg_run_surface(&sf);
        J.surface_seq = sf.seq;
        /* The device as the NDK describes it to the app's native code (AConfiguration): this surface. */
        mg_configuration_set(sf.width, sf.height, sf.density_dpi > 0 ? sf.density_dpi : 160);
    }
    /* A stack the size Android gives an app's main thread would be 8 MB; bytecode's frames are not on it, and 4 is room for libcore's native code. */
    J.main = mg_thread_start(main_thread, NULL, 4u << 20, "android-main");
    return J.main != NULL;
}

static void push_event(int phase, int id, i32 x, i32 y)
{
    mg_lock_acquire(&J.lock);
#ifdef MG_WP81
    /* Facebook Lite can spend an entire frame handling a backlog of
       intermediate pointer positions. Preserve the first sample and
       the two most recent for fling velocity. Never cross another
       finger, a gesture boundary or a non-motion event. */
    if (phase == EV_MOVE && J.nevents >= 3 && mg_java_facebook_lite()) {
        i32 *tail = J.events + 4 * (J.nevents - 3);
        if (tail[0] == EV_MOVE && tail[4] == EV_MOVE && tail[8] == EV_MOVE &&
            tail[1] == id && tail[5] == id && tail[9] == id) {
            memcpy(tail + 4, tail + 8, 4 * sizeof(i32));
            J.event_ms[J.nevents - 2] = J.event_ms[J.nevents - 1];
            tail[10] = x;
            tail[11] = y;
            J.event_ms[J.nevents - 1] = mg_time_monotonic_ns() / 1000000u;
            mg_lock_release(&J.lock);
            return;
        }
    }
#endif
    if (J.nevents == MAX_EVENTS && (phase == EV_MOVE || (phase == EV_MOUSE && id == MEGLER_MOUSE_HOVER))) {
        /* A full queue means the main thread is busy: a move can be lost, what ends a gesture cannot. */
        mg_lock_release(&J.lock);
        return;
    }
    if (J.nevents == MAX_EVENTS) {
        memmove(J.events, J.events + 4, sizeof(i32) * 4 * (MAX_EVENTS - 1));
        memmove(J.event_ms, J.event_ms + 1, sizeof(J.event_ms[0]) * (MAX_EVENTS - 1));
        J.nevents--;
    }
    J.event_ms[J.nevents] = mg_time_monotonic_ns() / 1000000u;
    J.events[4 * J.nevents] = phase;
    J.events[4 * J.nevents + 1] = id;
    J.events[4 * J.nevents + 2] = x;
    J.events[4 * J.nevents + 3] = y;
    J.nevents++;
    mg_lock_release(&J.lock);
}

/*
 * The flag trace-input: each finger as the shell gives it (megler_touch), in the surface's pixels, with the surface's size and
 * turn -- moves at most every 100 ms, 4000 lines at most. A tap in each corner of the screen should read near 0,0 and the
 * surface's width and height less one; the app's side is said where it takes the event (ndk/mg_ndk.c, megler.ViewRoot).
 */
static void trace_touch(int phase, int pointer_id, float x, float y)
{
    static int on = -1, lines;
    static i64 last_move;
    static const char *const phases[] = { "down", "moves", "up", "cancelled" };
    i64 now = (i64)mg_time_monotonic_ns();
    mg_surface s;
    if (on < 0) on = mg_flag("trace-input") ? 1 : 0;
    if (!on || lines >= 4000) return;
    if (phase == EV_MOVE) {
        if (now - last_move < 100000000) return;
        last_move = now;
    }
    lines++;
    mg_run_surface(&s);
    mg_info("input: from the shell, finger %d %s at %.1f,%.1f on a surface %dx%d turned %d degrees", pointer_id, phases[phase - EV_DOWN],
            (double)x, (double)y, s.width, s.height, s.rotation * 90);
}

static void java_touch(int phase, int pointer_id, float x, float y)
{
    if (phase < EV_DOWN || phase > EV_CANCEL) return;
    trace_touch(phase, pointer_id, x, y);
    /* A finger on the app: a Back after it is the app's again, whatever it said of going to the back before. */
    if (phase == EV_DOWN && B.ready == 2 && B.late_ns) {
        mg_lock_acquire(&B.lock);
        B.late_ns = 0;
        mg_lock_release(&B.lock);
    }
    push_event(phase, pointer_id, bits_of(x), bits_of(y));
}

/*
 * A key: EV_KEY, its id the key code, x whether it went down (bit 0) and the device it came from plus one above bit 8 (0: the
 * virtual keyboard's, -1, as Android has a key of no device), y the meta state. Back is its own event to the framework, once,
 * when the key comes up; every other key is passed as it is.
 */
static void java_device_key(int device_id, int android_keycode, bool down, int meta_state)
{
    if (android_keycode == 4) {
        if (!down) push_event(EV_BACK, 0, 0, 0);
    } else {
        push_event(EV_KEY, android_keycode, (down ? 1 : 0) | (i32)((u32)(device_id + 1) << 8), meta_state);
    }
}

static void java_key_meta(int android_keycode, bool down, int meta_state) { java_device_key(MEGLER_DEVICE_ID_KEYBOARD, android_keycode, down, meta_state); }

static void java_key(int android_keycode, bool down) { java_device_key(-1, android_keycode, down, 0); }

/* Whether an event of that phase and id waits in the queue already (the main thread has not polled since). */
static bool event_queued(int phase, int id)
{
    int i;
    bool found = false;
    mg_lock_acquire(&J.lock);
    for (i = 0; i < J.nevents && !found; i++) found = J.events[4 * i] == phase && J.events[4 * i + 1] == id;
    mg_lock_release(&J.lock);
    return found;
}

/*
 * A game controller's axes changed (megler_gamepad_axes): EV_JOY, its id the device's, which megler.AppRunner reads the axes
 * of as they are when it gets there (Native.gamepadAxes) -- one waiting for a device already is enough, as Android merges the
 * moves an app has not taken.
 */
static void java_gamepad_axes(int device_id)
{
    if (!event_queued(EV_JOY, device_id)) push_event(EV_JOY, device_id, 0, 0);
}

/* The shell's devices changed (megler_input_device): EV_DEVICES, and the framework reads the list again (Native.inputDevices). */
static void java_devices_changed(void)
{
    if (!event_queued(EV_DEVICES, 0)) push_event(EV_DEVICES, 0, 0, 0);
}

/*
 * A mouse (megler_mouse): EV_MOUSE, its id what it did (MEGLER_MOUSE_*) in the low four bits and the wheel's notches in
 * thousandths above them, which megler.AppRunner.mouse makes Android's hover and scroll events of.
 */
static void java_mouse(int what, float x, float y, float amount)
{
    i32 thousandths;
    if (what < MEGLER_MOUSE_HOVER || what > MEGLER_MOUSE_BUTTONS) return;
    /* (A press on the app, as a finger's: a Back after it is the app's again.) */
    if (what == MEGLER_MOUSE_BUTTONS && amount != 0 && B.ready == 2 && B.late_ns) {
        mg_lock_acquire(&B.lock);
        B.late_ns = 0;
        mg_lock_release(&B.lock);
    }
    if (amount > 100000.0f) amount = 100000.0f;
    if (amount < -100000.0f) amount = -100000.0f;
    thousandths = (i32)(amount * 1000.0f + (amount < 0 ? -0.5f : 0.5f));
    if ((what == MEGLER_MOUSE_WHEEL || what == MEGLER_MOUSE_HWHEEL) && !thousandths) return;
    push_event(EV_MOUSE, what + 16 * thousandths, bits_of(x), bits_of(y));
}

static void java_set_paused(bool paused) { push_event(EV_HOST_PAUSE, paused ? 1 : 0, 0, 0); }

/* Whether there is a Java app for the keyboard to talk to. */
static bool java_runs(void) { return J.config && J.main && !J.ended; }

/*
 * One thing the keyboard sent, queued for megler.InputMethods. The first that arrives is said in the log, with whether it was
 * queued, so that a phone's log shows where typed text was lost: the shell says that it sent it, this that the core queued it,
 * and the framework (the overlay's InputMethods) where it went. Never the text itself.
 */
static void push_text(const char *kind, const char *utf8)
{
    static volatile i32 said;
    char *item;
    bool queued = false;
    if (!java_runs()) {
        mg_note_once("java: the keyboard sent something while no Java app runs: it is dropped");
        return;
    }
    item = mg_sprintf("%s%s", kind, utf8 ? utf8 : "");
    mg_lock_acquire(&J.lock);
    if (J.ntext < MAX_TEXT) {
        J.text[J.ntext++] = item;
        queued = true;
    }
    mg_lock_release(&J.lock);
    /* (Said before the event is queued, so that it comes before what the framework says of it.) */
    if (kind[0] != 'h' && mg_atomic_cas(&said, 0, 1) == 0)
        mg_info("java: the first thing the keyboard sent (%s) reached the core %s", kind[0] == 't' ? "text" : kind[0] == 'd' ? "a Backspace" : "an Enter",
                queued ? "and waits for the app's main thread" : "and is dropped: the app has not taken what was sent before");
    if (queued) push_event(EV_TEXT, 0, 0, 0);
    else free(item);                   /* the app has not taken five hundred of them: it is not listening */
}

void mg_java_text(const char *utf8)
{
    if (utf8 && utf8[0]) push_text("t", utf8);
}

/* A message or a call for megler.Phone: queued with its event, or dropped (no Java app, or it takes none). What it says never goes in the log. */
static void push_phone(char *item, const char *what)
{
    bool queued = false;
    if (!java_runs()) {
        mg_info("java: %s, while no Java app runs: not given to an app", what);
        free(item);
        return;
    }
    mg_lock_acquire(&J.lock);
    if (J.nphone < MAX_PHONE) {
        J.phone[J.nphone++] = item;
        queued = true;
    }
    mg_lock_release(&J.lock);
    mg_info("java: %s%s", what, queued ? ", for the app" : ", and the app has not taken the ones before: dropped");
    if (queued) push_event(EV_PHONE, 0, 0, 0);
    else free(item);
}

/* A line of an item may not hold the line end that ends it. */
static char *one_line(const char *s)
{
    char *d = mg_strdup(s ? s : ""), *p;
    for (p = d; *p; p++)
        if (*p == '\n' || *p == '\r') *p = ' ';
    return d;
}

void mg_java_phone_sms(const char *from, const char *body, i64 time_ms)
{
    char *who = one_line(from);
    push_phone(mg_sprintf("s%lld\n%s\n%s", (long long)time_ms, who, body ? body : ""), "the phone has a text message");
    free(who);
}

void mg_java_phone_call(const char *number, i64 time_ms, int type, int duration_s)
{
    static const char *const kinds[] = { "a call", "an incoming call", "an outgoing call", "a missed call", "a call", "a rejected call" };
    char *who = one_line(number), *what;
    what = mg_sprintf("the phone's history has %s", kinds[type >= 0 && type <= 5 ? type : 0]);
    push_phone(mg_sprintf("c%lld\n%d\n%d\n%s", (long long)time_ms, type, duration_s < 0 ? 0 : duration_s, who), what);
    free(what);
    free(who);
}

/*
 * The answer of the phone's picker or camera (megler_pick_done): queued for megler.Pickers with its event, or dropped (no Java
 * app, or it has not taken sixteen before). The log has what came back -- how many files, their extensions -- and no names.
 */
void mg_java_picked(unsigned id, int status, int count, const char *const *names)
{
    static const char *const said[] = { "", "the user backed out", "Windows could not" };
    char *item, *exts, files[32] = "";
    int i, kept = 0;
    bool queued = false, folder = false;
    if (status < MEGLER_PICK_OK || status > MEGLER_PICK_FAILED) status = MEGLER_PICK_FAILED;
    if (status != MEGLER_PICK_OK || count < 0 || !names) count = 0;
    mg_lock_acquire(&J.lock);
    for (i = 0; i < MAX_PICKED && i < J.nfolder_picks; i++) folder = folder || J.folder_picks[i] == id;
    mg_lock_release(&J.lock);
    item = mg_sprintf("%u\n%d\n", id, status);
    exts = mg_strdup("");
    if (folder && count > 0) {
        /* A folder's path under /sdcard (MEGLER_PICK_FOLDER): one, relative, with no part that leaves the storage; said as "a folder". */
        const char *path = names[0];
        bool fine = path && path[0] && path[0] != '/' && !strchr(path, '\\') && !strchr(path, '\n') && !strstr(path, "..");
        if (fine) {
            char *more = mg_sprintf("%s%s\n", item, path);
            free(item);
            item = more;
            kept = 1;
        }
        count = 0;
    }
    for (i = 0; i < count; i++) {
        const char *name = names[i];
        char *more;
        /* (A name, not a path: nothing that would take the app's provider out of the request's folder.) */
        if (!name || !name[0] || strchr(name, '/') || strchr(name, '\\') || strchr(name, '\n') || !strcmp(name, ".") || !strcmp(name, "..")) continue;
        more = mg_sprintf("%s%s\n", item, name);
        free(item);
        item = more;
        more = mg_sprintf("%s%s%s", exts, kept ? " " : "", extension_of(name));
        free(exts);
        exts = more;
        kept++;
    }
    if (status == MEGLER_PICK_OK && kept == 0) {
        /* Picked, and nothing usable came: as Windows not managing it. */
        free(item);
        item = mg_sprintf("%u\n%d\n", id, MEGLER_PICK_FAILED);
        status = MEGLER_PICK_FAILED;
    }
    if (status == MEGLER_PICK_OK) snprintf(files, sizeof(files), folder ? "a folder" : "%d file%s: ", kept, kept == 1 ? "" : "s");
    if (!java_runs()) {
        mg_info("java: the phone's answer to request %u came while no Java app runs: dropped", id);
        free(item);
        free(exts);
        return;
    }
    mg_lock_acquire(&J.lock);
    if (J.npicked < MAX_PICKED) {
        J.picked[J.npicked++] = item;
        queued = true;
    }
    mg_lock_release(&J.lock);
    mg_info("java: the phone's answer to request %u: %s%s%s%s", id, said[status], files, status == MEGLER_PICK_OK ? exts : "",
            queued ? "" : ", and the app has not taken the ones before: dropped");
    free(exts);
    if (queued) push_event(EV_PICKED, (int)id, 0, 0);
    else free(item);
}

void mg_java_text_key(int key)
{
    /* Android's key codes for the keys that go to the field as a hardware keyboard's would. */
    static const int codes[] = { 0, 0, 0, 112 /* FORWARD_DEL */, 21, 22, 19, 20 /* DPAD_LEFT, RIGHT, UP, DOWN */, 122, 123 /* MOVE_HOME, MOVE_END */ };
    if (key == MEGLER_TEXT_BACKSPACE) push_text("d", NULL);
    /*
     * Enter is a new line where the field said so when the keyboard was shown for it (IME_FLAG_NO_ENTER_ACTION), and typed
     * as one. Anywhere else it is "e", which megler.InputMethods decides as Android's own keyboard does: the field's action,
     * or a new line where the field has none (IME_ACTION_NONE). (Until 0.1.0.794 its "e" made a new line in any field of
     * several lines without that flag, whatever its action: Google Play's search box took a line end instead of searching.)
     */
    else if (key == MEGLER_TEXT_ENTER) push_text(J.enter_newline ? "t\n" : "e", NULL);
    else if (key >= MEGLER_TEXT_DELETE && key <= MEGLER_TEXT_END && java_runs()) {
        push_event(EV_KEY, codes[key], 1, 0);
        push_event(EV_KEY, codes[key], 0, 0);
    }
}

void mg_java_keyboard_closed(void) { push_text("h", NULL); }

void mg_java_keyboard_height(int pixels)
{
    if (!java_runs()) return;
    mg_atomic_xchg(&J.keyboard_height, pixels > 0 ? pixels : 0);
    push_event(EV_INSETS, 0, 0, 0);
}

void mg_java_set_theme(uint32_t accent_argb, bool night)
{
    mg_atomic_xchg(&g_theme_accent, (i32)accent_argb);
    mg_atomic_xchg(&g_theme_night, night ? 1 : 0);
}

void mg_java_set_insets(int left, int top, int right, int bottom)
{
    int in[4], i;
    bool changed = false;
    in[0] = left; in[1] = top; in[2] = right; in[3] = bottom;
    for (i = 0; i < 4; i++) {
        if (in[i] < 0) in[i] = 0;
        if (mg_atomic_xchg(&g_bar_insets[i], in[i]) != in[i]) changed = true;
    }
    if (changed && java_runs()) push_event(EV_INSETS, 0, 0, 0);
}

static void java_stop(void)
{
    /* Before the main loop runs there is nobody to ask. */
    mg_atomic_cas(&J.stop, 0, 1);
}

static int java_back(unsigned quiet_ms, unsigned max_ms)
{
    const u64 ms = 1000000ull, start = mg_time_monotonic_ns();
    u64 quiet_from = 0;
    int verdict = MEGLER_BACK_TAKEN;
    bool answered;
    u32 seq;
    if (!java_runs()) return MEGLER_BACK_TAKEN;
    back_init();
    mg_lock_acquire(&B.lock);
    if (B.late_ns && start - B.late_ns < 5000 * ms) {
        B.late_ns = 0;
        mg_lock_release(&B.lock);
        mg_info("java: Back after the app went to the back by itself: the system's, not the app's");
        return MEGLER_BACK_LEAVE;
    }
    B.late_ns = 0;
    seq = ++B.sent;
    if (!seq) seq = ++B.sent;
    B.waiting = true;
    mg_lock_release(&B.lock);
    push_event(EV_BACK, (int)seq, 0, 0);
    mg_lock_acquire(&B.lock);
    for (;;) {
        u64 now = mg_time_monotonic_ns(), until = start + (u64)max_ms * ms;
        if (B.left == seq) {
            verdict = MEGLER_BACK_LEAVE;
            break;
        }
        /* The app ended while its Back was waited for: one that finishes its last activity a moment after the key
           (CoolReader posts it), which said it had shown nothing new. */
        if (J.exited) {
            verdict = MEGLER_BACK_ENDED;
            break;
        }
        if (B.answered == seq) {
            if (B.answer == BACK_TO_BACK) verdict = MEGLER_BACK_LEAVE;
            else if (B.answer == BACK_ENDED) verdict = MEGLER_BACK_ENDED;
            if (B.answer != BACK_QUIET) break;
            if (!quiet_from) quiet_from = now;
            if (quiet_from + (u64)quiet_ms * ms < until) until = quiet_from + (u64)quiet_ms * ms;
        }
        /* No answer in time, or nothing more within quiet_ms of a quiet one: the app's. */
        if (now >= until) break;
        mg_cond_wait_ns(&B.cond, &B.lock, until - now);
    }
    answered = B.answered == seq;
    B.waiting = false;
    mg_lock_release(&B.lock);
    mg_info("java: Back: %s, in %u ms", verdict == MEGLER_BACK_LEAVE ? "the app went to the back" : verdict == MEGLER_BACK_ENDED ? "the app ended its last activity"
            : quiet_from ? "the app showed nothing new" : answered ? "the app took it" : "no answer in time", (unsigned)((mg_time_monotonic_ns() - start) / ms));
    return verdict;
}

const mg_driver mg_driver_java = { "java", java_start, java_touch, java_key, java_set_paused, NULL, java_stop, java_back, NULL, java_key_meta, java_mouse,
                                    java_device_key, java_gamepad_axes, java_devices_changed };

#ifdef MG_WP81
/* The shell probes this after a touch. An idle screen alone is not a hang. */
bool mg_java_facebook_lite(void) { return !strcmp(J.package, "com.facebook.lite"); }
unsigned mg_wp81_input_polls(void) { return (unsigned)mg_atomic_add(&J.stats.polls, 0); }
#endif
