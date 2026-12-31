/*
 * File descriptors and the file system, as guest code sees them.
 *
 * Guest descriptors are this layer's own small integers. Behind one is a host
 * file, an in-memory file this layer made up (/proc/cpuinfo), a pipe, an
 * eventfd, one of the standard streams -- which go to the log -- or an object
 * of another module's: a socket (bionic/mg_net.c). Pipes and eventfds exist
 * here because native_app_glue and every engine's main loop are built on
 * them, and nothing on the host has their shape.
 *
 * Guest paths are Android's. A mount table says where each prefix lives on
 * the host; what has no mount does not exist, except the handful of /proc and
 * /sys files that code reads to learn about the device.
 */
#include "mg_bionic.h"

#include <stdio.h>

#include "../elf/mg_elf.h"
#include "../mg_core.h"
#include "mg_fd.h"

/* --------------------------------------------------------------- the paths
 *
 * The shared storage, Android's "SD card", is one folder for every app:
 * /storage/emulated/0. The other names it goes by are that path written
 * another way and are rewritten to it before anything else looks at a path,
 * as the symbolic links they are on Android would be followed.
 *
 * Below it some names are mounts of their own: the app's own part
 * (Android/data/<package>, Android/obb/<package>), which stays in the app's
 * folder on the host, the same parts of the other apps that have run here,
 * which are in their folders, and the links -- folders of the phone itself, whose
 * host paths are foreign ones (host/mg_host.h). Android's shared storage
 * does not tell A from a, so the part of a path below it is matched without
 * regard to the case of ASCII letters.
 */
#define EXTERNAL "/storage/emulated/0"
#define EXTERNAL_LEN (sizeof(EXTERNAL) - 1)

typedef struct mount {
    char *guest, *host;
    size_t glen;
    size_t exact;                      /* how much of `guest` is matched letter for letter: all of it, or as far as the shared storage */
    bool link;                         /* one of the phone's own folders */
    bool read_only;
    bool other;                        /* another app's own part of the shared storage (mg_fs_other_app) */
    bool host_file;                    /* one file of the host's own that nobody here writes (mg_fs_mount_host_file): mapped as a view */
} mount;
/*
 * The mounts: the app's own, the links, every other app's two parts. They are kept in blocks that are never moved, and a
 * mount is whole before the count says it is there, so that a thread looking a path up is not in the way of one that adds
 * a mount (the other apps' parts are added when a path first asks for one: mg_fs_other_apps). As many as are asked for:
 * the table had 320 places once, and on a phone where 155 other apps had run their parts left none for the APKs, which
 * are mounted last -- Play Store and Google Play services found neither their base.apk nor GmsCore.apk and went
 * (0.1.0.696).
 */
#define MOUNT_BLOCK 256
static mount *g_mount_blocks[256];
static volatile i32 g_nmounts;
static mg_lock g_mount_lock = MG_LOCK_NAMED("the mount table's lock");        /* held by whoever changes the table */
#define MOUNT_AT(i) (&g_mount_blocks[(i) / MOUNT_BLOCK][(i) % MOUNT_BLOCK])
enum { MOUNT_LINK = 1, MOUNT_READ_ONLY = 2, MOUNT_OTHER = 4, MOUNT_HOST_FILE = 8 };
static char g_package[160] = "com.example.app";
/* The Android process the app runs as (mg_fs_set_process), where it is not the package's own: what /proc/self says. */
static char g_process[200];
static char g_internal[256] = "/data/data/com.example.app";
static char g_external[64] = EXTERNAL;
static char g_cwd[512] = "/";
static char *g_space_dir;              /* a host folder on the volume everything is kept on: what statfs asks about */
static char *g_lib_dir;                /* the app's library folder on the host, "<data folder>/lib/": its files are executable (exec_bit) */

static const struct {
    const char *path;
    bool listed;                       /* whether its parent's listing shows it */
} k_aliases[] = {
    { "/sdcard", true }, { "/mnt/sdcard", true }, { "/storage/self/primary", true },
    /* What older apps were told; Android 9 has no such name, and neither has a listing of /storage. */
    { "/storage/sdcard0", false },
};

/* The folders Android's shared storage has from the start (Environment.DIRECTORY_*). */
static const char *const k_standard_dirs[] = { "Alarms", "DCIM", "Documents", "Download", "Movies", "Music", "Notifications", "Pictures", "Podcasts", "Ringtones" };

static bool ascii_same(const char *a, const char *b, size_t n, bool any_case)
{
    size_t i;
    if (!any_case) return !strncmp(a, b, n);
    for (i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return false;
        if (!x) break;
    }
    return true;
}

/* Whether the first n characters of a guest path are those of a mount's, n being no more than either has. */
static bool mount_same(const mount *m, const char *g, size_t n)
{
    size_t strict = n < m->exact ? n : m->exact;
    return !strncmp(g, m->guest, strict) && ascii_same(g + strict, m->guest + strict, n - strict, true);
}

static mount *mount_find(const char *guest_prefix)
{
    i32 i, n = g_nmounts;
    for (i = 0; i < n; i++)
        if (!strcmp(MOUNT_AT(i)->guest, guest_prefix)) return MOUNT_AT(i);
    return NULL;
}

/* A mount of `kind` (MOUNT_*, 0 for a plain one) made, or the one of that name given another folder and that kind. */
static void mount_put(const char *guest_prefix, const char *host_dir, int kind)
{
    mount *m;
    i32 n;
    bool added = false;
    mg_lock_acquire(&g_mount_lock);
    m = mount_find(guest_prefix);
    n = g_nmounts;
    if (m) {
        char *was = m->host;
        m->host = mg_strdup(host_dir);
        free(was);
    } else if ((size_t)n >= MOUNT_BLOCK * MG_COUNT(g_mount_blocks)) {
        mg_lock_release(&g_mount_lock);
        mg_err("files: no room for one more mount: %s does not exist", guest_prefix);
        return;
    } else {
        if (!g_mount_blocks[n / MOUNT_BLOCK]) g_mount_blocks[n / MOUNT_BLOCK] = (mount *)mg_alloc(MOUNT_BLOCK * sizeof(mount));
        m = MOUNT_AT(n);
        memset(m, 0, sizeof(*m));
        m->guest = mg_strdup(guest_prefix);
        m->host = mg_strdup(host_dir);
        m->glen = strlen(guest_prefix);
        m->exact = !strncmp(guest_prefix, EXTERNAL "/", EXTERNAL_LEN + 1) ? EXTERNAL_LEN + 1 : m->glen;
        added = true;
    }
    m->link = (kind & MOUNT_LINK) != 0;
    m->read_only = (kind & MOUNT_READ_ONLY) != 0;
    m->other = (kind & MOUNT_OTHER) != 0;
    m->host_file = (kind & MOUNT_HOST_FILE) != 0;
    /* (Whole before it is counted: whoever reads the table meanwhile sees it or does not.) */
    if (added) mg_atomic_xchg(&g_nmounts, n + 1);
    mg_lock_release(&g_mount_lock);
}

/* The mounts of one kind taken out of the table: what is left keeps its order. */
static void mounts_drop(int kind)
{
    i32 k, n = 0, count;
    mg_lock_acquire(&g_mount_lock);
    count = g_nmounts;
    for (k = 0; k < count; k++) {
        mount *m = MOUNT_AT(k);
        if (((kind & MOUNT_LINK) && m->link) || ((kind & MOUNT_OTHER) && m->other)) {
            free(m->guest);
            free(m->host);
        } else {
            if (n != k) *MOUNT_AT(n) = *m;
            n++;
        }
    }
    mg_atomic_xchg(&g_nmounts, n);
    mg_lock_release(&g_mount_lock);
}

void mg_fs_mount(const char *guest_prefix, const char *host_dir) { mount_put(guest_prefix, host_dir, 0); }

void mg_fs_mount_host_file(const char *guest_path, const char *host_file) { mount_put(guest_path, host_file, MOUNT_READ_ONLY | MOUNT_HOST_FILE); }

/* Whether a font's `lang` may go into the list as it is: tags of letters, digits and '-', with spaces between. */
static bool font_langs_ok(const char *langs)
{
    size_t i;
    if (!langs || !langs[0] || langs[0] == ' ') return false;
    for (i = 0; langs[i]; i++) {
        char c = langs[i];
        if (i >= 120 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == ' ')) return false;
    }
    return langs[i - 1] != ' ';
}

/* What a font's file is called in the guest by what it is on the host: a collection stays one by its name. */
static const char *font_ext(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (dot && strlen(dot) == 4) {
        char e[4];
        int i;
        for (i = 0; i < 3; i++) e[i] = (char)(dot[i + 1] | 0x20);
        e[3] = 0;
        if (!strcmp(e, "ttc")) return ".ttc";
        if (!strcmp(e, "otf")) return ".otf";
        if (!strcmp(e, "otc")) return ".otc";
    }
    return ".ttf";
}

/* Whether a font's langs (tags with spaces between) have this tag. */
static bool font_langs_have(const char *langs, const char *tag)
{
    size_t n = strlen(tag);
    const char *p = langs;
    while (p && *p) {
        if (!strncmp(p, tag, n) && (p[n] == ' ' || !p[n])) return true;
        p = strchr(p, ' ');
        if (p) p++;
    }
    return false;
}

/*
 * Android's own file names for the fonts of Chinese, Japanese and Korean, which apps open by path to draw such text
 * themselves (FreeType), each the host's font of that language. Shattered Pixel Dungeon (libGDX's FreeType) looks for
 * NotoSansCJK-Regular.ttc, then NotoSansSC-Regular.otf or NotoSansHans-Regular.otf, NotoSansJP-Regular.otf,
 * NotoSansKR-Regular.otf and the fallback DroidSansFallback.ttf (Android 6's names), found none, and drew no Chinese at
 * all (issue #25). A name of a single font is opened at its first face: the host's file is given as it is -- a collection
 * too, whose first face is its family's (Microsoft YaHei for Microsoft YaHei UI, its second). NotoSansCJK-Regular.ttc is
 * not given: it is one collection of the four, and apps open it at the face of their language by its number there (0
 * Japanese, 1 Korean, 2 Simplified Chinese, 3 Traditional), which no file of the host's has -- Shattered Pixel Dungeon
 * opens its face 2, which Microsoft YaHei's collection of two has not, and FreeType's refusal would end the game where
 * the names below give it its fonts.
 */
static const struct {
    const char *lang, *name;
} k_android_font_names[] = {
    { "zh-Hans", "NotoSansSC-Regular.otf" }, { "zh-Hans", "NotoSansHans-Regular.otf" },
    { "zh-Hant", "NotoSansTC-Regular.otf" }, { "zh-Hant", "NotoSansHant-Regular.otf" },
    { "ja", "NotoSansJP-Regular.otf" }, { "ko", "NotoSansKR-Regular.otf" },
    /* Android's fallback for these before 7, the first of the four the host has. */
    { "", "DroidSansFallback.ttf" }, { "", "DroidSansFallbackFull.ttf" },
};
static const char *const k_fallback_langs[] = { "zh-Hans", "zh-Hant", "ja", "ko" };
static const mount *mount_of(const char *g);
static char *host_of_normal(const char *g);

/* Each of those names under <guest_root>/fonts, unless the root has a file of its own by that name. */
static void mount_android_font_names(const char *guest_root, const mg_fs_font *fonts, int count)
{
    size_t i, k;
    int j;
    for (i = 0; i < MG_COUNT(k_android_font_names); i++) {
        const char *path = NULL;
        char *guest, *host;
        const mount *m;
        mg_stat st;
        for (k = 0; k < MG_COUNT(k_fallback_langs) && !path; k++) {
            const char *lang = k_android_font_names[i].lang[0] ? k_android_font_names[i].lang : k_fallback_langs[k];
            for (j = 0; j < count && !path; j++)
                if (fonts[j].path && font_langs_have(fonts[j].langs, lang)) path = fonts[j].path;
            if (k_android_font_names[i].lang[0]) break;
        }
        if (!path) continue;
        guest = mg_sprintf("%s/fonts/%s", guest_root, k_android_font_names[i].name);
        m = mount_of(guest);
        host = m && !strcmp(m->guest, guest) ? NULL : host_of_normal(guest);
        if (!host || !mg_path_stat(host, &st, NULL)) mount_put(guest, path, MOUNT_READ_ONLY | MOUNT_HOST_FILE);
        free(host);
        free(guest);
    }
}

int mg_fs_host_fonts(const char *guest_root, const char *list, const char *made, const mg_fs_font *fonts, int count, char *said, size_t said_size)
{
    static const char end[] = "</familyset>";
    const size_t end_len = sizeof(end) - 1;
    size_t size = 0, was_size = 0, head = 0, n, cap, at, said_n = 0;
    u8 *xml, *was;
    char *out, *guest;
    bool found = false;
    int i, used = 0;
    mg_fs_font *usable;
    if (said && said_size) said[0] = 0;
    if (!guest_root || !list || !made || !fonts || count <= 0) return 0;
    xml = mg_file_read_all(list, &size);
    if (!xml) return 0;
    /* The families go in before the list's end, its last </familyset>. */
    for (at = size; at >= end_len && !found; at--) {
        if (!memcmp(xml + at - end_len, end, end_len)) {
            head = at - end_len;
            found = true;
        }
    }
    if (!found) {
        free(xml);
        return 0;
    }
    cap = size + (size_t)count * 320 + 160;
    out = (char *)mg_alloc(cap);
    usable = (mg_fs_font *)mg_alloc((size_t)count * sizeof(*usable));
    memcpy(out, xml, head);
    n = head;
    n += (size_t)snprintf(out + n, cap - n, "    <!-- The host's own fonts (megler_run_config.host_fonts). -->\n");
    for (i = 0; i < count; i++) {
        const mg_fs_font *f = &fonts[i];
        const char *ext;
        mg_stat st;
        if (!f->path || !f->path[0] || f->index < 0 || !font_langs_ok(f->langs) || !mg_path_stat(f->path, &st, NULL) || st.is_dir || !st.size) continue;
        ext = font_ext(f->path);
        guest = mg_sprintf("%s/fonts/host/%d%s", guest_root, used, ext);
        mount_put(guest, f->path, MOUNT_READ_ONLY | MOUNT_HOST_FILE);
        free(guest);
        n += (size_t)snprintf(out + n, cap - n, "    <family lang=\"%s\">\n        <font weight=\"400\" style=\"normal\"", f->langs);
        if (f->index) n += (size_t)snprintf(out + n, cap - n, " index=\"%d\"", f->index);
        n += (size_t)snprintf(out + n, cap - n, ">host/%d%s</font>\n    </family>\n", used, ext);
        if (said && said_n + 2 < said_size)
            said_n += (size_t)snprintf(said + said_n, said_size - said_n, "%s%s", used ? ", " : "", f->langs);
        if (said && said_n >= said_size) said_n = said_size - 1;
        usable[used++] = *f;
    }
    if (!used) {
        free(usable);
        free(out);
        free(xml);
        return 0;
    }
    memcpy(out + n, xml + head, size - head);
    n += size - head;
    free(xml);
    /* Written when it is not there as it should be: every start of the app but the first, and the first after another font, writes nothing. */
    was = mg_file_read_all(made, &was_size);
    if (!was || was_size != n || memcmp(was, out, n)) {
        char *dir = mg_strdup(made), *slash = strrchr(dir, '/'), *back = strrchr(dir, '\\');
        if (back && (!slash || back > slash)) slash = back;
        if (slash) {
            *slash = 0;
            mg_path_mkdirs(dir);
        }
        free(dir);
        if (!mg_file_write_all(made, out, n)) used = 0;
    }
    free(was);
    free(out);
    if (used) {
        guest = mg_sprintf("%s/etc/fonts.xml", guest_root);
        mount_put(guest, made, MOUNT_READ_ONLY);
        free(guest);
        mount_android_font_names(guest_root, usable, used);
    }
    free(usable);
    return used;
}

void mg_fs_configure(const char *package, const char *internal_dir, const char *external_dir)
{
    static const char *const own[] = { "data", "obb" };
    char *p, *h;
    size_t i;
    mg_strlcpy(g_package, package, sizeof(g_package));
    snprintf(g_internal, sizeof(g_internal), "/data/data/%s", package);
    mg_path_mkdirs(internal_dir);
    mg_fs_mount(g_internal, internal_dir);
    p = mg_sprintf("/data/user/0/%s", package);
    mg_fs_mount(p, internal_dir);
    free(p);
    /*
     * The app's own part of the shared storage. The folders are made now: a mount with nothing behind it would not exist, and its
     * parents are the shared storage's, so an app making the path one name at a time could not make it either.
     */
    for (i = 0; i < MG_COUNT(own); i++) {
        p = mg_sprintf(EXTERNAL "/Android/%s/%s", own[i], package);
        h = mg_sprintf("%s/Android/%s/%s", external_dir, own[i], package);
        mg_path_mkdirs(h);
        mg_fs_mount(p, h);
        free(p);
        free(h);
    }
    /*
     * ART's dalvik cache (/data/dalvik-cache/arm, where it looks for an app's code compiled ahead of time, by its APK's path:
     * data@app@<package>-1@base.apk@classes.dex and .vdex): a folder beside the app's data, not in it, so that clearing the
     * app's data keeps its compiled code and the app sees none of it (docs/ART-PLAN.md, milestone 6).
     */
    {
        const char *slash = strrchr(internal_dir, '/'), *back = strrchr(internal_dir, '\\');
        if (back > slash) slash = back;
        if (slash) {
            h = mg_sprintf("%.*s/dalvik-cache", (int)(slash - internal_dir), internal_dir);
            p = mg_sprintf("%s/arm", h);
            mg_path_mkdirs(p);
            free(p);
            mg_fs_mount("/data/dalvik-cache", h);
            free(h);
        }
    }
    p = mg_sprintf("%s/tmp", internal_dir);
    mg_path_mkdirs(p);
    mg_fs_mount("/data/local/tmp", p);
    mg_fs_mount("/tmp", p);
    free(p);
    mg_strlcpy(g_cwd, g_internal, sizeof(g_cwd));
    if (!g_space_dir) g_space_dir = mg_strdup(internal_dir);
    /* (The one before is not freed: a thread may be reading it in exec_bit.) */
    g_lib_dir = mg_sprintf("%s/lib/", internal_dir);
}

void mg_fs_shared_storage(const char *shared_dir, const mg_fs_link *links, int count)
{
    char *p, *h;
    size_t i;
    int k;
    /* The links there were are gone: the table is what this call says. */
    mounts_drop(MOUNT_LINK);
    mg_path_mkdirs(shared_dir);
    mg_fs_mount(EXTERNAL, shared_dir);
    free(g_space_dir);
    g_space_dir = mg_strdup(shared_dir);
    /* Real folders, so that an app can make what Android lets it make beside its own part (Android/media/<package>). */
    p = mg_sprintf("%s/Android/data", shared_dir);
    mg_path_mkdirs(p);
    free(p);
    p = mg_sprintf("%s/Android/obb", shared_dir);
    mg_path_mkdirs(p);
    free(p);
    for (i = 0; i < MG_COUNT(k_standard_dirs); i++) {
        bool linked = false;
        for (k = 0; k < count && !linked; k++) linked = strlen(links[k].name) == strlen(k_standard_dirs[i]) && ascii_same(links[k].name, k_standard_dirs[i], strlen(k_standard_dirs[i]), true);
        if (linked) continue;
        p = mg_sprintf("%s/%s", shared_dir, k_standard_dirs[i]);
        mg_path_mkdir(p, NULL);
        free(p);
    }
    for (k = 0; k < count; k++) {
        p = mg_sprintf(EXTERNAL "/%s", links[k].name);
        h = mg_sprintf(MG_FOREIGN_PREFIX "%d", links[k].root);
        mount_put(p, h, MOUNT_LINK | (links[k].read_only ? MOUNT_READ_ONLY : 0));
#ifdef MG_WP81
        /* Keep DCIM writable and never hide a local camera directory. The
           broker resolves the alias to the phone's Camera Roll known folder. */
        if (!links[k].root && links[k].read_only && !strcmp(links[k].name, "Pictures")) {
            char *camera = mg_sprintf("%s/DCIM/Camera", shared_dir);
            mg_stat st;
            int err = 0;
            if (!mg_path_stat(camera, &st, &err) && err == MG_E_NOENT)
                mount_put(EXTERNAL "/DCIM/Camera", MG_FOREIGN_PREFIX "0/Camera Roll", MOUNT_LINK | MOUNT_READ_ONLY);
            free(camera);
        }
#endif
        free(p);
        free(h);
    }
}

void mg_fs_other_app(const char *package, const char *external_dir)
{
    static const char *const parts[] = { "data", "obb" };
    mg_stat st;
    size_t i;
    if (!strcmp(package, g_package)) return;
    for (i = 0; i < MG_COUNT(parts); i++) {
        char *h = mg_sprintf("%s/Android/%s/%s", external_dir, parts[i], package);
        if (mg_path_stat(h, &st, NULL) && st.is_dir) {
            char *p = mg_sprintf(EXTERNAL "/Android/%s/%s", parts[i], package);
            mount_put(p, h, MOUNT_OTHER);
            free(p);
        }
        free(h);
    }
}

/*
 * The other apps' parts are looked for when a path first asks for one (mg_fs_other_apps): `g_others_find` mounts them
 * (mg_fs_other_app), once.
 */
static void (*g_others_find)(void *user);
static void *g_others_user;
static volatile i32 g_others_wanted;               /* 1: not looked for yet */
static mg_lock g_others_lock = MG_LOCK_NAMED("the files' others lock");

void mg_fs_other_apps(void (*find)(void *user), void *user)
{
    mg_lock_acquire(&g_others_lock);
    mounts_drop(MOUNT_OTHER);
    g_others_find = find;
    g_others_user = user;
    mg_atomic_xchg(&g_others_wanted, find ? 1 : 0);
    mg_lock_release(&g_others_lock);
}

/*
 * What a normalized path is to the apps' own parts of the shared storage: 0 nothing, 1 the folder they are listed in
 * (Android/data, Android/obb), 2 a path in one of them, which has a package's name after it.
 */
static int apps_part_of(const char *g)
{
    static const char *const parts[] = { "/Android/data", "/Android/obb" };
    size_t i;
    if (strncmp(g, EXTERNAL, EXTERNAL_LEN)) return 0;
    for (i = 0; i < MG_COUNT(parts); i++) {
        size_t n = EXTERNAL_LEN + strlen(parts[i]);
        if (strlen(g) < n || !ascii_same(g + EXTERNAL_LEN, parts[i], n - EXTERNAL_LEN, true)) continue;
        if (!g[n]) return 1;
        if (g[n] == '/') return 2;
    }
    return 0;
}

/* The other apps' parts mounted, if they are still to be looked for: before a path that may be in one is looked up. */
static void others_mount(void)
{
    if (!g_others_wanted) return;
    mg_lock_acquire(&g_others_lock);
    if (g_others_wanted) {
        if (g_others_find) g_others_find(g_others_user);
        mg_atomic_xchg(&g_others_wanted, 0);
    }
    mg_lock_release(&g_others_lock);
}

/*
 * Another app's APK, /data/app/<package>-1/base.apk, is in no mount until a path asks for something of that folder:
 * `g_apk_find` then says where that app's APK is on the host (mg_fs_other_apks), and it is mounted there to be read. A
 * split of it, split_<name>.apk beside it, likewise once a path names it.
 */
#define APPS_DIR "/data/app/"
#define APPS_DIR_LEN 10
static char *(*g_apk_find)(const char *package, const char *file, void *user);
static void *g_apk_user;
static mg_lock g_apk_lock = MG_LOCK_NAMED("the APK files' lock");

void mg_fs_other_apks(char *(*find)(const char *package, const char *file, void *user), void *user)
{
    mg_lock_acquire(&g_apk_lock);
    g_apk_find = find;
    g_apk_user = user;
    mg_lock_release(&g_apk_lock);
}

/*
 * The other apps' files looked for and not there, not looked for again for ten seconds (with g_apk_lock held): the Play
 * Store asks for its apps' files -- base.apk, split_<name>.apk -- over and over, and each look read the app's source.txt
 * and took a stat on the host, half a millisecond and more each on QNX.
 */
#define APK_MISSES 64
static struct { char path[200]; u64 at_ns; } g_apk_misses[APK_MISSES];
static int g_apk_miss_next;

static bool apk_missed(const char *guest)
{
    const u64 now = mg_time_monotonic_ns();
    int i;
    for (i = 0; i < APK_MISSES; i++)
        if (g_apk_misses[i].at_ns && now - g_apk_misses[i].at_ns < 10000000000ull && !strcmp(g_apk_misses[i].path, guest)) return true;
    return false;
}

static void apk_miss(const char *guest)
{
    if (strlen(guest) >= sizeof(g_apk_misses[0].path)) return;
    strcpy(g_apk_misses[g_apk_miss_next].path, guest);
    g_apk_misses[g_apk_miss_next].at_ns = mg_time_monotonic_ns();
    g_apk_miss_next = (g_apk_miss_next + 1) % APK_MISSES;
}

/* The APK of the app whose folder a normalized path in /data/app names -- or the split the path names in it --, mounted if
   it is another app's that has one and was not mounted yet: true when it was mounted now. */
static bool other_apk_mount(const char *g)
{
    const char *name = g + APPS_DIR_LEN, *end = strchr(name, '/'), *file = "base.apk";
    size_t n = end ? (size_t)(end - name) : strlen(name);
    char package[160], *guest, *host;
    bool mounted = false;
    if (n < 3 || n - 2 >= sizeof(package) || name[n - 2] != '-' || name[n - 1] != '1') return false;
    memcpy(package, name, n - 2);
    package[n - 2] = 0;
    if (!strcmp(package, g_package)) return false;
    if (end && !strncmp(end + 1, "split_", 6) && !strchr(end + 1, '/')) file = end + 1;
    guest = mg_sprintf(APPS_DIR "%s-1/%s", package, file);
    mg_lock_acquire(&g_apk_lock);
    if (g_apk_find && !mount_find(guest) && !apk_missed(guest)) {
        if ((host = g_apk_find(package, file, g_apk_user)) != NULL) {
            mount_put(guest, host, MOUNT_READ_ONLY);
            free(host);
            mounted = true;
        } else {
            apk_miss(guest);
        }
    }
    mg_lock_release(&g_apk_lock);
    free(guest);
    return mounted;
}

const char *mg_fs_internal_dir(void) { return g_internal; }
const char *mg_fs_external_dir(void) { return g_external; }
const char *mg_fs_package(void) { return g_package; }

/*
 * The Android process the app runs as, named as its manifest names it ("<package>:googleapp"): the process of the activity it
 * was started for, where that is not the package's own (megler.Processes.own, before any code of the app's runs). Android
 * names the process so in /proc/self/cmdline and the main thread so in /proc/self/status, and the app's code that reads
 * them is told the name Application.getProcessName tells: the Google app chooses the object graph of the process it runs
 * in by it. Said once, on the app's main thread.
 */
void mg_fs_set_process(const char *process)
{
    mg_strlcpy(g_process, process && strcmp(process, g_package) ? process : "", sizeof(g_process));
}

static const char *process_name(void) { return g_process[0] ? g_process : g_package; }

/*
 * The main thread's name, the kernel's comm of the process, as Android's runtime sets it from the process's name
 * (art/runtime/utils.cc, SetThreadName): 15 characters at most, the last 15 of a longer name with a dot and no '@'
 * ("ndroid.systemui" for com.android.systemui), else the first. Malloc'd.
 */
static char *comm_name(void)
{
    const char *name = process_name();
    size_t n = strlen(name);
    if (n >= 15 && strchr(name, '.') && !strchr(name, '@')) name += n - 15;
    return mg_sprintf("%.15s", name);
}

/* A path that begins with one of the shared storage's other names, said with its own; else the path as it is. Takes `g`. */
static char *without_alias(char *g)
{
    size_t i;
    for (i = 0; i < MG_COUNT(k_aliases); i++) {
        size_t n = strlen(k_aliases[i].path);
        if (!strncmp(g, k_aliases[i].path, n) && (!g[n] || g[n] == '/')) {
            char *out = mg_sprintf(EXTERNAL "%s", g + n);
            free(g);
            return out;
        }
    }
    return g;
}

/*
 * /proc/<the app's own pid> and /proc/thread-self said as /proc/self, which they are on Linux: getpid() is 4242 here
 * (bionic/mg_libc_misc.c), and the files made up for /proc/self are the process's. Tuya Smart's libthing_security.so
 * reads /proc/<getpid()>/status, went on with fopen's NULL, and ended in fgets (0.1.0.673); Google Play services' safeboot
 * said "Unable to access /proc/pid/status: /proc/4242/status". Takes `g`.
 */
static char *proc_self(char *g)
{
    /* (And /proc/<pid> of the app's other process whose code asks, which getpid answers there: megler.Processes.) */
    char own[24];
    const char *names[3] = { "/proc/4242", "/proc/thread-self", NULL };
    int scope = mg_ld_scope(), pid = scope ? mg_bionic_process_pid(scope) : 0;
    size_t i;
    if (pid) {
        snprintf(own, sizeof(own), "/proc/%d", pid);
        names[2] = own;
    }
    for (i = 0; i < MG_COUNT(names) && names[i]; i++) {
        size_t n = strlen(names[i]);
        if (!strncmp(g, names[i], n) && (!g[n] || g[n] == '/')) {
            char *out = mg_sprintf("/proc/self%s", g + n);
            free(g);
            return out;
        }
    }
    return g;
}

/*
 * An absolute guest path with ".", ".." and doubled slashes resolved, and the
 * shared storage called by its one name; malloc'd.
 */
static char *normalize(const char *path)
{
    size_t cap = strlen(path) + strlen(g_cwd) + 4, n = 0;
    char *out = (char *)mg_alloc(cap), *full;
    const char *p;
    if (path[0] == '/') full = mg_strdup(path);
    else full = mg_sprintf("%s/%s", g_cwd, path);
    p = full;
    while (*p) {
        const char *seg;
        size_t len;
        while (*p == '/') p++;
        seg = p;
        while (*p && *p != '/') p++;
        len = (size_t)(p - seg);
        if (!len || (len == 1 && seg[0] == '.')) continue;
        if (len == 2 && seg[0] == '.' && seg[1] == '.') {
            while (n && out[n - 1] != '/') n--;
            if (n) n--;
            continue;
        }
        out[n++] = '/';
        memcpy(out + n, seg, len);
        n += len;
    }
    if (!n) out[n++] = '/';
    out[n] = 0;
    free(full);
    return without_alias(proc_self(out));
}

static const mount *mount_longest(const char *g)
{
    const mount *best = NULL;
    size_t len = strlen(g);
    i32 i, n = g_nmounts;
    for (i = 0; i < n; i++) {
        const mount *m = MOUNT_AT(i);
        if (len < m->glen || !mount_same(m, g, m->glen)) continue;
        /* A whole component: "/sdcard" is not a prefix of "/sdcard2". */
        if (m->glen > 1 && g[m->glen] && g[m->glen] != '/') continue;
        if (!best || m->glen > best->glen) best = m;
    }
    return best;
}

/*
 * The mount a normalized path is in: the one with the longest prefix. A path in Android/data or Android/obb that is in
 * no mount of its own may be in another app's part, which are mounted now if they have not been looked for yet; one in
 * /data/app that is in none may be of another app's APK, which is mounted now if that app has one (other_apk_mount).
 */
static const mount *mount_of(const char *g)
{
    const mount *best = mount_longest(g);
    if (g_others_wanted && (!best || best->glen <= EXTERNAL_LEN) && apps_part_of(g) == 2) {
        others_mount();
        best = mount_longest(g);
    }
    if (g_apk_find && (!best || best->glen < APPS_DIR_LEN) && !strncmp(g, APPS_DIR, APPS_DIR_LEN) && other_apk_mount(g)) best = mount_longest(g);
    return best;
}

static char *host_of_normal(const char *g)
{
    const mount *best = mount_of(g);
    const char *rest;
    if (!best) return NULL;
    rest = g + (best->glen == 1 ? 1 : best->glen);
#if MG_HOST_MAPS_NAMES
    if (rest[0]) {
        /* The guest's names as the host takes them (host/mg_host.h): here a backslash in one is still known to be a name's. */
        char *mapped = mg_name_to_host(rest, MG_NAME_FOREIGN), *out;
        out = mg_sprintf("%s%s%s", best->host, (best->glen == 1 && g[1]) ? "/" : "", mapped);
        free(mapped);
        return out;
    }
#endif
    return mg_sprintf("%s%s%s", best->host, (best->glen == 1 && g[1]) ? "/" : "", rest);
}

/* Whether a normalized path is a mount's own name. */
static bool is_mount_point(const char *g)
{
    const mount *m = mount_of(g);
    return m && !g[m->glen];
}

/*
 * Whether a normalized path is a directory because something is mounted
 * below it: "/storage/emulated" exists for /storage/emulated/0, whether or
 * not a folder of the host stands behind it. `g` is "/" or has no slash at
 * its end.
 */
static bool leads_to_mount(const char *g)
{
    size_t len = strlen(g), i;
    i32 k, n;
    if (len == 1) return g_nmounts > 0;
    if (apps_part_of(g)) others_mount();
    n = g_nmounts;
    for (k = 0; k < n; k++) {
        const mount *m = MOUNT_AT(k);
        if (m->glen > len && m->guest[len] == '/' && mount_same(m, g, len)) return true;
    }
    for (i = 0; i < MG_COUNT(k_aliases); i++)
        if (strlen(k_aliases[i].path) > len && k_aliases[i].path[len] == '/' && !strncmp(k_aliases[i].path, g, len)) return true;
    return false;
}

/* Whether a normalized path is in a link that may only be read. */
static bool in_read_only(const char *g)
{
    const mount *m = mount_of(g);
    return m && m->read_only;
}

/*
 * Whether a normalized path is a file the app is only to read that is no link's, whose owner refuses a write by
 * itself: a file of the host's own, or one Megler made for the app to read (mg_fs_host_fonts).
 */
static bool in_fixed_file(const char *g)
{
    const mount *m = mount_longest(g);
    return m && m->read_only && !m->link;
}

/* --------------------------------------------- the Android filesystem's owners
 *
 * On a real Android device the owner and the writability of a file depend on where it is, not on which app looks at it.
 * Megler ran each app as one owner (10100) for every path and let the app write anything it could reach, including the
 * installed APK and /system; that is wrong emulation. The model below gives each resolved guest path the owner and mode
 * AOSP actually sets, and the writes the model calls read-only are refused to the app as Linux refuses them. The app's
 * identity is u0_a100, uid 10100, as getuid() and the rest already report it (bionic/mg_libc_misc.c).
 *
 * The owners (system/core/include/private/android_filesystem_config.h):
 *  - AID_ROOT 0, AID_SYSTEM 1000, AID_SDCARD_RW 1015, the app 10000 + appid (AID_APP_START 10000).
 * Where each kind of path lives and who owns it:
 *  - /system, /system_ext, /vendor, /product, /apex, /odm, /oem, /vendor_dlkm, /system_dlkm: the read-only system image,
 *    root:root, mounted read-only by init from the device fstab (system/core/rootdir, the partitions are `ro`); dirs 0755,
 *    files 0644 (executables and .so 0755). A write is refused EROFS, as on a read-only filesystem.
 *  - /data/app/<pkg>-N/ (base.apk, split_<name>.apk, lib/<abi>/, oat): the installed package, left by PackageManagerService
 *    and installd owned system:system, world-readable, read-only to the app (frameworks/base PackageManagerService +
 *    frameworks/native/cmds/installd): dir 0755, base.apk 0644, libraries 0755. The app is not the owner and the data
 *    filesystem is read-write, so a write is refused EACCES, not EROFS -- an Android app cannot write its own APK.
 *  - /data/data/<pkg>, /data/user/0/<pkg>, /data/user_de/0/<pkg>: the app's own data, created by installd owned
 *    appuid:appuid (frameworks/native/cmds/installd, create_app_data); the app owns and may write it. /data/local/tmp and
 *    /tmp (the app's scratch here) are the app's too.
 *  - /storage/emulated/0 (the emulated external storage, sdcardfs on Android 9: fs/sdcardfs): presented to the owning app
 *    with the app's uid and the sdcard_rw group, writable (the app holds WRITE_EXTERNAL_STORAGE on API 28). This is a
 *    deliberate simplification of sdcardfs's gid derivation; the app owns the files it makes here either way.
 *  - /proc/self/* (and the app's own pid, which normalize() rewrites to /proc/self): owned by the app, as /proc/<pid> is
 *    the process's. Other /proc, /sys, /dev entries and the structural root directories (/, /data, /storage, /mnt): root.
 * Other packages' data under /data/data or /data/user is not mounted at all and so is unreachable (ENOENT), as on Android.
 */
#define AID_ROOT 0u
#define AID_SYSTEM 1000u
#define AID_SDCARD_RW 1015u
#define AID_APP 10100u                     /* this app, u0_a100: getuid(), getgrgid and the rest say it (mg_libc_misc.c) */

typedef enum {
    FS_OWN_APP = 0,                        /* the app's own files: uid/gid the app, writable where the host file is */
    FS_OWN_SYSTEM,                         /* the read-only system image: root:root, read-only (EROFS on a write) */
    FS_OWN_APK,                            /* the installed package under /data/app: system:system, read-only (EACCES) */
    FS_OWN_SDCARD,                         /* emulated external storage: the app's uid, sdcard_rw group, writable */
    FS_OWN_ROOT                            /* /proc, /sys, /dev and the structural root directories: root:root */
} fs_own;

/* Whether `g` is `base` or lies below it: `base` has no trailing slash, and the match ends on a whole component. */
static bool fs_under(const char *g, const char *base)
{
    size_t n = strlen(base);
    return !strncmp(g, base, n) && (g[n] == 0 || g[n] == '/');
}

/* Which Android owner a normalized guest path has. The longest, most specific role wins, so /data/app and the app's own
   /proc/self are decided before the broad /data and /proc fall-throughs. */
static fs_own fs_owner_of(const char *g)
{
    if (!g || g[0] != '/') return FS_OWN_APP;                       /* a pipe, an ashmem region and the like: the app's */
    if (fs_under(g, EXTERNAL)) return FS_OWN_SDCARD;
    if (fs_under(g, "/data/app")) return FS_OWN_APK;
    if (fs_under(g, "/system") || fs_under(g, "/system_ext") || fs_under(g, "/vendor") || fs_under(g, "/product") ||
        fs_under(g, "/apex") || fs_under(g, "/odm") || fs_under(g, "/oem") || fs_under(g, "/vendor_dlkm") || fs_under(g, "/system_dlkm"))
        return FS_OWN_SYSTEM;
    if (fs_under(g, "/proc/self")) return FS_OWN_APP;
    if (fs_under(g, "/proc") || fs_under(g, "/sys") || fs_under(g, "/dev") || fs_under(g, "/acct") || fs_under(g, "/config") ||
        fs_under(g, "/sbin") || fs_under(g, "/storage") || fs_under(g, "/mnt") || fs_under(g, "/cache") || !strcmp(g, "/") || !strcmp(g, "/data"))
        return FS_OWN_ROOT;
    return FS_OWN_APP;                                              /* /data/data/<pkg>, /data/user/0/<pkg>, /data/local/tmp, /tmp */
}

/*
 * The errno with which the app's attempt to write (create, truncate, unlink, rename, chmod, set times at) the path `g` is
 * refused by its real Android ownership, or 0 when ownership does not stand in the way (the host file's own mode then
 * decides, as before). The system image is a read-only filesystem (EROFS); the installed package is the system's on a
 * read-write filesystem, which the app does not own (EACCES). The debug flag files-writable-apk lifts only the APK, for
 * tracing an app that wrongly relies on writing its own files; the default is Android-truthful.
 */
static int fs_write_denied(const char *g)
{
    switch (fs_owner_of(g)) {
    case FS_OWN_SYSTEM: return GE_ROFS;
    case FS_OWN_APK: return mg_flag("files-writable-apk") ? 0 : GE_ACCES;
    default: return 0;
    }
}

char *mg_fs_host_path(const char *guest_path)
{
    char *g = normalize(guest_path), *h = host_of_normal(g);
    free(g);
    return h;
}

char *mg_fs_app_path_host(const char *path)
{
    char *g, *h = NULL;
    const mount *m;
    if (!path || path[0] != '/') return NULL;
    g = normalize(path);
    m = g ? mount_of(g) : NULL;
    if (m && m->glen > 1) h = host_of_normal(g);
    free(g);
    return h;
}

/* ------------------------------------------------------- made-up files */

typedef struct textbuf {
    char *s;
    size_t n, cap;
} textbuf;

static void tb_add(textbuf *t, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (t->cap - t->n < 512) {
        t->cap = t->cap ? t->cap * 2 : 2048;
        t->s = (char *)mg_realloc(t->s, t->cap);
    }
    va_start(ap, fmt);
    n = vsnprintf(t->s + t->n, t->cap - t->n, fmt, ap);
    va_end(ap);
    if (n > 0) t->n += (size_t)n < t->cap - t->n ? (size_t)n : t->cap - t->n - 1;
}

/* The process's executable, as Android names it: the zygote of the ABI's width, which /proc/self/exe names. */
#define EXE_PATH (MG_GUEST_LP64 ? "/system/bin/app_process64" : "/system/bin/app_process32")

/*
 * /proc/self/maps, smaps and map_files: the mappings of files there are, in the order of their addresses, as Linux lists
 * them -- the loaded libraries' segments and what the app mapped of files itself (mg_mmap_files) -- each with its access
 * ("r-xp"), the file's offset at its start, its inode and its path.
 */
typedef struct map_entry {
    u64 lo, hi, offset;
    u32 ino;
    char perms[5];
    char *path;
} map_entry;

typedef struct map_list {
    map_entry *e;
    u32 n, cap;
} map_list;

static void map_add(map_list *l, u64 lo, u64 hi, const char *perms, u64 offset, u32 ino, char *path)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->e = (map_entry *)mg_realloc(l->e, l->cap * sizeof(*l->e));
    }
    l->e[l->n].lo = lo;
    l->e[l->n].hi = hi;
    l->e[l->n].offset = offset;
    l->e[l->n].ino = ino;
    mg_strlcpy(l->e[l->n].perms, perms, sizeof(l->e[l->n].perms));
    l->e[l->n].path = path;
    l->n++;
}

static void map_list_free(map_list *l)
{
    u32 i;
    for (i = 0; i < l->n; i++) free(l->e[i].path);
    free(l->e);
    memset(l, 0, sizeof(*l));
}

/*
 * What smaps says of a region after its maps line: its size, the kernel's page size (Instagram reads KernelPageSize there to
 * learn the page size, and ended at its start with "Could not get page size" when the file was not there), and nothing
 * resident, which is not known here.
 */
static void smaps_details(textbuf *t, u32 size, int prot)
{
    tb_add(t, "Size:           %8u kB\nKernelPageSize:        4 kB\nMMUPageSize:           4 kB\nRss:                   0 kB\nPss:                   0 kB\n"
              "Shared_Clean:          0 kB\nShared_Dirty:          0 kB\nPrivate_Clean:         0 kB\nPrivate_Dirty:         0 kB\n"
              "Referenced:            0 kB\nAnonymous:             0 kB\nAnonHugePages:         0 kB\nSwap:                  0 kB\nSwapPss:               0 kB\n"
              "Locked:                0 kB\nVmFlags:%s%s%s mr mw me\n",
           (unsigned)(size >> 10), (prot & PF_R) ? " rd" : "", (prot & PF_W) ? " wr" : "", (prot & PF_X) ? " ex" : "");
}

/*
 * A loaded library's path, as Android has it: the app's own libraries are its APK's (/data/app/<package>-1/lib/<isa>/), and
 * Android's own, which the runtime loads from its root (libjavacore.so, libicuuc.so, libcrypto.so and the rest:
 * mg_ld_load_runtime), and the system's libraries, the system's, where Android keeps them. Malloc'd.
 */
char *mg_fs_lib_path(const char *name, bool system)
{
    return system ? mg_sprintf(MG_SYSTEM_LIB_DIR "/%s", name) : mg_sprintf("/data/app/%s-1/lib/" MG_GUEST_ISA "/%s", g_package, name);
}

/*
 * A loaded library's segments, as the kernel's maps has them: addresses of eight hex digits at least, as many as they take,
 * and the library's path (mg_ld_lib_path). They were all named the app's: Zona (package 573) looks in maps for libraries in
 * its folder that its APK does not have, called Android's eight "EXTRA .SO FOUND", and was then served the same decoy video
 * for every film.
 */
static u32 path_hash(const char *s);

static int maps_one(mg_addr bias, const char *name, const void *phdr, unsigned phnum, void *user)
{
    map_list *l = (map_list *)user;
    const ElfW(Phdr) *ph = (const ElfW(Phdr) *)phdr;
    const mg_lib *lib = NULL;
    char *path;
    mg_addr rlo = 0, rhi = 0;
    unsigned i;
    for (i = 0; i < phnum && !lib; i++)
        if (ph[i].p_type == PT_LOAD) lib = mg_ld_lib_of((const void *)(bias + (mg_addr)ph[i].p_vaddr));
    /* (A library's path as its loader names it: the system's lib folder's, the linker's /system/bin/linker, an app's file's.) */
    path = lib ? mg_strdup(mg_ld_lib_path((mg_lib *)lib)) : mg_fs_lib_path(name, false);
    /* Its RELRO, made read-only once relocated (ld/mg_ld.c, seal_protect: the whole pages inside it), [rlo, rhi). */
    for (i = 0; i < phnum; i++)
        if (ph[i].p_type == PT_GNU_RELRO) {
            rlo = (mg_addr)MG_ALIGN_UP(ph[i].p_vaddr, MG_PAGE);
            rhi = (mg_addr)MG_ALIGN_DOWN(ph[i].p_vaddr + ph[i].p_memsz, MG_PAGE);
        }
    for (i = 0; i < phnum; i++) {
        mg_addr lo, hi, off;
        char perms[5];
        if (ph[i].p_type != PT_LOAD) continue;
        lo = (mg_addr)MG_ALIGN_DOWN(ph[i].p_vaddr, MG_PAGE);
        hi = (mg_addr)MG_ALIGN_UP(ph[i].p_vaddr + ph[i].p_memsz, MG_PAGE);
        off = (mg_addr)MG_ALIGN_DOWN(ph[i].p_offset, MG_PAGE);
        perms[0] = (ph[i].p_flags & PF_R) ? 'r' : '-';
        perms[1] = (ph[i].p_flags & PF_W) ? 'w' : '-';
        perms[2] = (ph[i].p_flags & PF_X) ? 'x' : '-';
        perms[3] = 'p';
        perms[4] = 0;
        /*
         * A writable segment's RELRO is its own line, r--p, as Android's maps shows it once the linker has protected it
         * (the system's libc.so's whole data is RELRO: its GOT).
         */
        if ((ph[i].p_flags & PF_W) && rlo < rhi && rlo <= lo && rhi > lo) {
            mg_addr end = rhi < hi ? rhi : hi;
            map_add(l, (u64)(bias + lo), (u64)(bias + end), "r--p", (u64)off, path_hash(path), mg_strdup(path));
            off += end - lo;
            lo = end;
            if (lo >= hi) continue;
        }
        /* (The segments of one file are of one inode.) */
        map_add(l, (u64)(bias + lo), (u64)(bias + hi), perms, (u64)off, path_hash(path), mg_strdup(path));
    }
    free(path);
    return 0;
}

static int g_open(const char *path, int flags, int mode);
static int g_close(int fd);
static int g_open_said(const char *path, int flags, int mode);

/*
 * The app's APK as maps shows it on Android, where the runtime maps its base.apk to read its resources and code: the first
 * 64 KB of it, mapped read-only and shared (a view of the file) the first time maps is read, and kept: a mapping of the
 * app's own (mg_mmap_files) from then on. Zona looks for the APK's path in such a line to check its signature, and with
 * none ("apkPath = ", "isGoodApk = 0") took itself for tampered.
 */
static void maps_apk(void)
{
    static volatile i32 state;                     /* 0 not tried, 1 being mapped, 2 done */
    if (mg_atomic_cas(&state, 0, 1) == 0) {
        char *path = mg_sprintf("/data/app/%s-1/base.apk", g_package);
        int fd = g_open(path, 0 /* O_RDONLY */, 0);
        if (fd >= 0) {
            mg_g_mmap2(NULL, 65536, 1 /* PROT_READ */, 1 /* MAP_SHARED */, fd, 0);
            g_close(fd);
        }
        free(path);
        mg_atomic_xchg(&state, 2);
    }
}

static int map_order(const void *a, const void *b)
{
    const map_entry *x = (const map_entry *)a, *y = (const map_entry *)b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

/* The runtime's memory listed as a system library's (mg_fs_maps_add_system): made at the runtime's start, never taken out. */
typedef struct maps_system {
    mg_addr lo, hi;
    const char *name;
    const char *perms;
} maps_system;
static maps_system g_maps_system[8];
static volatile i32 g_nmaps_system;

static void maps_add_system(const void *lo, const void *hi, const char *name, const char *perms)
{
    i32 n = g_nmaps_system;
    if (n >= (i32)MG_COUNT(g_maps_system) || !lo || hi <= lo) return;
    g_maps_system[n].lo = (mg_addr)MG_ALIGN_DOWN((mg_addr)lo, MG_PAGE);
    g_maps_system[n].hi = (mg_addr)MG_ALIGN_UP((mg_addr)hi, MG_PAGE);
    g_maps_system[n].name = name;
    g_maps_system[n].perms = perms;
    mg_atomic_xchg(&g_nmaps_system, n + 1);
}

void mg_fs_maps_add_system(const void *lo, const void *hi, const char *name) { maps_add_system(lo, hi, name, "r--p"); }
void mg_fs_maps_add_system_code(const void *lo, const void *hi, const char *name) { maps_add_system(lo, hi, name, "r-xp"); }
/* The lines of `name` added so, gone from maps: the runtime's own memory that a library file of its name has taken over
   (libart.so's: jni/mg_jni.c, mg_jni_runtime_tables). */
void mg_fs_maps_drop_system(const char *name)
{
    i32 i;
    for (i = 0; i < g_nmaps_system; i++)
        if (g_maps_system[i].name && !strcmp(g_maps_system[i].name, name)) g_maps_system[i].name = NULL;
}

/* The mappings of files there are, in the order of their addresses (see map_entry). */
static void maps_collect(map_list *l)
{
    mg_mmap_file *files;
    u32 n = 0, i;
    memset(l, 0, sizeof(*l));
    maps_apk();
    {
        /* The executable, app_process, where its image is (ld/mg_ld_debug.c), mapped from the file of that name (synthetic()). */
        mg_addr lo = 0, hi = 0;
        if (mg_ld_exe_phdr(NULL, NULL, &lo, &hi) && hi > lo) map_add(l, (u64)lo, (u64)hi, "r-xp", 0, path_hash(EXE_PATH), mg_strdup(EXE_PATH));
    }
    mg_ld_iterate(maps_one, l);
    files = mg_mmap_files(&n);
    for (i = 0; i < n; i++) {
        char perms[5];
        perms[0] = (files[i].prot & 1) ? 'r' : '-';
        perms[1] = (files[i].prot & 2) ? 'w' : '-';
        perms[2] = (files[i].prot & 4) ? 'x' : '-';
        perms[3] = files[i].shared ? 's' : 'p';
        perms[4] = 0;
        map_add(l, (u64)files[i].lo, (u64)files[i].hi, perms, files[i].offset, files[i].ino, files[i].path);
        files[i].path = NULL;
    }
    mg_mmap_files_free(files, n);
    /*
     * The runtime's memory Android has in a library of its own: the JNI function table, which is libart.so's on Android
     * (art::gJniNativeInterface, in its RELRO, r--p), each thread's JNIEnv pointing to it. Discord Phoenix's runtime finds
     * the table's page in maps to make it writable and patch it, and with no line there said "JNI table patch failed:
     * 0x1119000 is not in any mapping" (0.1.0.758). The page is the core's own (mprotect leaves it as it is and says it
     * did, bionic/mg_libc_mem.c), at an offset into the file past its ELF header's page, as a RELRO is.
     */
    for (i = 0; i < (u32)g_nmaps_system; i++) {
        const maps_system *m = &g_maps_system[i];
        u32 k;
        bool overlaps = false;
        char *path;
        if (!m->name) continue;                    /* (dropped: mg_fs_maps_drop_system) */
        for (k = 0; k < l->n && !overlaps; k++) overlaps = l->e[k].lo < (u64)m->hi && (u64)m->lo < l->e[k].hi;
        if (overlaps) continue;
        path = mg_fs_lib_path(m->name, true);
        map_add(l, (u64)m->lo, (u64)m->hi, m->perms, 0x400000u + ((u64)m->lo & 0xff000u), path_hash(path), path);
    }
    if (l->n > 1) qsort(l->e, l->n, sizeof(*l->e), map_order);
}

/* maps, or smaps (`details`): each mapping, and in smaps its sizes after it, as Linux writes them. */
static void maps_text(textbuf *t, bool details)
{
    map_list l;
    u32 i;
    maps_collect(&l);
    for (i = 0; i < l.n; i++) {
        const map_entry *e = &l.e[i];
        tb_add(t, "%08llx-%08llx %s %08llx 103:01 %u %s\n", (unsigned long long)e->lo, (unsigned long long)e->hi, e->perms,
               (unsigned long long)e->offset, (unsigned)e->ino, e->path);
        if (details)
            smaps_details(t, (u32)(e->hi - e->lo), (e->perms[0] == 'r' ? PF_R : 0) | (e->perms[1] == 'w' ? PF_W : 0) | (e->perms[2] == 'x' ? PF_X : 0));
    }
    map_list_free(&l);
}

/*
 * /proc/self/map_files, as Linux 4.4 (Android 9's) has it for an app: a directory (dr-x------) with a symbolic link for each
 * mapping of a file in maps, named by its start and end in hex with no leading zeros ("7f0a1000-7f0a3000"); readlink of
 * one says the file's path, lstat says a link (lr--------, lrw------- for a mapping that may be written: Linux's is the
 * file's open mode, which is not kept here); following one -- stat, open, access -- needs CAP_SYS_ADMIN, which an app
 * has not: EPERM. A name
 * that is no mapping's is not there. Knowunity's and DevCheck's protection, Google Play's PairIP (libpairipcore.so), lists
 * the directory as it starts, after it has mapped its own APK and read maps; it was not there at all (ENOENT), and the
 * app ended in a fault in the library right after (package 758, a Lumia 650; issue 20).
 */
#define MAP_FILES "/proc/self/map_files"
#define MAP_FILES_LEN 20

static bool map_hex(const char **p, u64 *v)
{
    const char *s = *p;
    u64 x = 0;
    int digits = 0;
    for (;; s++, digits++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;
        if (d < 0 || digits > 16) break;
        x = x * 16 + (u64)d;
    }
    if (!digits) return false;
    *p = s;
    *v = x;
    return true;
}

/*
 * What a normalized path is in /proc/self/map_files: -1 not in it, 0 nothing there (ENOENT), 1 the directory, 2 a mapping's
 * link, whose entry (its path the caller's, with map_list_free) is in `*out` when it is not NULL.
 */
static int map_files_what(const char *g, map_entry *out)
{
    const char *p;
    u64 lo, hi;
    map_list l;
    u32 i;
    int what = 0;
    if (strncmp(g, MAP_FILES, MAP_FILES_LEN) || (g[MAP_FILES_LEN] && g[MAP_FILES_LEN] != '/')) return -1;
    if (!g[MAP_FILES_LEN]) return 1;
    p = g + MAP_FILES_LEN + 1;
    if (!map_hex(&p, &lo) || *p++ != '-' || !map_hex(&p, &hi) || *p) return 0;
    maps_collect(&l);
    for (i = 0; i < l.n && !what; i++) {
        if (l.e[i].lo != lo || l.e[i].hi != hi) continue;
        what = 2;
        if (out) {
            *out = l.e[i];
            l.e[i].path = NULL;
        }
    }
    map_list_free(&l);
    return what;
}

/* The directory's entries, after "." and "..": each mapping's, a link (DT_LNK). */
static void map_files_list(void (*add)(const char *name, void *user), void *user)
{
    map_list l;
    u32 i;
    maps_collect(&l);
    for (i = 0; i < l.n; i++) {
        char name[48];
        /* (Two mappings of one range are one entry: Linux has one mapping there.) */
        if (i && l.e[i].lo == l.e[i - 1].lo && l.e[i].hi == l.e[i - 1].hi) continue;
        snprintf(name, sizeof(name), "%llx-%llx", (unsigned long long)l.e[i].lo, (unsigned long long)l.e[i].hi);
        add(name, user);
    }
    map_list_free(&l);
}

/*
 * The command line Chromium-based apps (Brave and its kind) read at start. Renderer and GPU run as Android services in
 * processes of their own: in a single process the renderer runs on threads of the browser's, and the GPU too.
 *
 * Google's Chrome has its renderer in a process of its own (chrome_itself): an isolated service bound by
 * bindIsolatedService, which runs here as a process of the app's own (megler.Processes.instance) with a copy of its own of
 * libchrome.so. Chrome 158 does not support a single process -- its renderer, on a thread of the browser's, ended at a CHECK
 * that the process is a renderer's ("type") as it registered its URL schemes. Its GPU stays on a thread of the browser's,
 * and one renderer process serves every tab: each copy of libchrome.so is 100 MB of the 2 GB of addresses a process has on
 * the phone, which have room for two beside the rest and hardly for a third.
 *
 * And no site of its own process: --disable-site-isolation-trials, the partial site isolation Android's Chrome leaves out
 * on a phone under 1900 MB. On the HP Elite x3 (3.2 GB) Chrome locked its renderer to a site that sent
 * Cross-Origin-Opener-Policy (Google's search, DuckDuckGo's) or where a password was typed, and the limit of one renderer
 * gives way to that lock: the next site had a process started for it past the limit, whose copy of libchrome.so found no
 * 101 MB of addresses left in one piece (0.1.0.794: browserbench.org from DuckDuckGo's results, "no address space for 101
 * MB", 395 MB free, the largest stretch 40) and never showed. Every app's processes share one 2 GB of addresses here, less
 * than such a phone's Chrome counts on.
 *
 * And Chrome is told it runs on a low-end phone (--enable-low-end-device-mode: base's SysInfo::IsLowEndDevice and the Java
 * SysUtils.isLowEndDevice say so): it keeps less memory, its GPU's too. Its GPU lost its context on 0.1.0.793-794 when a
 * texture found no room at about 1 GB in use. Only Chrome is told: other apps hear what the phone is (the owner's choice,
 * 2026-11-24).
 *
 * On a 64-bit Megler (ARM64, x64: Windows 10 Mobile's ARM64 builds, a PC) every Chromium-based app has its renderer in a
 * process of its own so (chromium_processes), with Chrome's --in-process-gpu, --renderer-process-limit=1 and
 * --disable-site-isolation-trials but not its low-end mode: its addresses are no limit there, and a single process fails
 * Chromium's own checks. Microsoft Edge's renderer, on a thread of the browser's, added an observer to a registry of the
 * browser's as its first navigation committed (RenderFrameImpl::DidCommitNavigation, a function-local static's first use),
 * and Chromium's ObserverList::AddObserver checked that it was the registry's own sequence: brk at libchrome.so+0x6d5b5f8
 * (Lumia 950 XL, 0.1.0.817). The flag chromium-single-process keeps such an app in one process; a 32-bit Megler keeps
 * every one but Chrome there, for its 2 GB of addresses.
 *
 * And its GPU's rasterization draws no paths multisampled (--gpu-rasterization-msaa-sample-count=0: Skia's coverage
 * antialiasing instead, as Chrome has where the GPU does no MSAA). Speedometer's charts had it make renderbuffers of four
 * samples for every path and canvas -- 128x128, 512x16, a canvas of 1472x608 and its stencil, each four times its pixels --
 * and Direct3D's memory grew by 150 MB in four minutes, in the addresses Chrome ran out of (HP Elite x3, 0.1.0.802). The flag
 * chrome-msaa leaves it to Chrome, as before 0.1.0.804.
 */
#define CHROME_COMMAND_LINE "/data/local/chrome-command-line"

static bool chrome_itself(void)
{
    return !strcmp(g_package, "com.android.chrome") || !strcmp(g_package, "com.chrome.beta") || !strcmp(g_package, "com.chrome.dev")
        || !strcmp(g_package, "com.chrome.canary");
}

/* Whether the app's Chromium has its renderer in a process of its own (above): Chrome's always; on a 64-bit Megler every one's. */
static bool chromium_processes(void)
{
    if (chrome_itself()) return true;
#if UINTPTR_MAX > 0xFFFFFFFFu
    return !mg_flag("chromium-single-process");
#else
    return false;
#endif
}

/*
 * The kernel's UUIDs, as text: /proc/sys/kernel/random/boot_id, one for as long as the phone has been up (made from the
 * minute it started, which the realtime and monotonic clocks give alike in every process), and .../uuid, a new random one
 * at every read. Facebook reads the boot's ("Error reading boot_id from procfs" where there was none).
 */
static u64 mix64(u64 x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static void kernel_uuid(textbuf *t, bool boot)
{
    u8 b[16];
    int i;
    if (boot) {
        u64 minute = (mg_time_realtime_ns() - mg_time_monotonic_ns()) / 60000000000ull, hi = mix64(minute ^ 0x6D65676C6572ull), lo = mix64(hi);
        for (i = 0; i < 8; i++) {
            b[i] = (u8)(hi >> (8 * i));
            b[8 + i] = (u8)(lo >> (8 * i));
        }
    } else {
        mg_random(b, sizeof(b));
    }
    b[6] = (u8)((b[6] & 0x0F) | 0x40);   /* version 4 */
    b[8] = (u8)((b[8] & 0x3F) | 0x80);   /* the RFC 4122 variant */
    tb_add(t, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
           b[11], b[12], b[13], b[14], b[15]);
}

/* A made-up file's mode: the executable's as Android's (-rwxr-xr-x), the others' read-only. */
static unsigned synthetic_mode(const char *g) { return !strcmp(g, EXE_PATH) || !strcmp(g, "/proc/self/exe") ? 0755u : 0444u; }

/*
 * The process's threads as /proc/self/task lists them: each guest thread of the calling thread's process (the app's other
 * processes are theirs: mg_bionic_process_pid of its scope; the app's own is 4242) that has not ended, by the id gettid()
 * gives it, with its name.
 */
typedef struct task_list {
    i32 pid;
    i32 tids[512];
    char names[512][16];
    int n;
} task_list;

static i32 process_of_scope(int scope)
{
    i32 pid = scope ? mg_bionic_process_pid(scope) : 0;
    return pid ? pid : 4242;
}

static void task_one(mg_gthread *t, void *user)
{
    task_list *l = (task_list *)user;
    if (l->n >= (int)MG_COUNT(l->tids) || t->exited || process_of_scope(t->ld_scope) != l->pid) return;
    l->tids[l->n] = t->tid;
    mg_strlcpy(l->names[l->n], t->name, sizeof(l->names[0]));
    l->n++;
}

static task_list *process_tasks(void)
{
    task_list *l = (task_list *)mg_alloc(sizeof(*l));
    memset(l, 0, sizeof(*l));
    l->pid = process_of_scope(mg_ld_scope());
    mg_gthreads_each(task_one, l);
    return l;
}

/* "/proc/self/task/<tid>" (and what follows it, in *rest): the thread's index in `l`, -1 where the path names none of them. */
static int task_of(const task_list *l, const char *g, const char **rest)
{
    const char *p = g + 16;
    i32 tid = 0;
    int i;
    if (strncmp(g, "/proc/self/task/", 16) || *p < '0' || *p > '9') return -1;
    while (*p >= '0' && *p <= '9') tid = tid * 10 + (*p++ - '0');
    if (*p && *p != '/') return -1;
    for (i = 0; i < l->n; i++)
        if (l->tids[i] == tid) {
            if (rest) *rest = p;
            return i;
        }
    return -1;
}

/* Whether a path is one of the files synthetic() makes up. */
static bool is_synthetic(const char *g)
{
    return !strncmp(g, "/proc/", 6) || !strncmp(g, "/sys/", 5) || !strcmp(g, CHROME_COMMAND_LINE) || !strcmp(g, EXE_PATH);
}

/*
 * The content of a /proc or /sys file some code reads to learn about the device, or of the Chromium command line; NULL
 * when there is none by that name.
 */
#if MG_ARCH_X86_64 || MG_ARCH_X86
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static void cpuid(u32 leaf, u32 sub, u32 r[4])
{
    int v[4];
    __cpuidex(v, (int)leaf, (int)sub);
    r[0] = (u32)v[0]; r[1] = (u32)v[1]; r[2] = (u32)v[2]; r[3] = (u32)v[3];
}
#else
#include <cpuid.h>
static void cpuid(u32 leaf, u32 sub, u32 r[4]) { __cpuid_count(leaf, sub, r[0], r[1], r[2], r[3]); }
#endif

/*
 * The x86 processor as Linux's /proc/cpuinfo says it, from cpuid: its vendor, family, model and stepping, its name, and the
 * features Linux names, so that code choosing its routines by the file finds what the processor has (code that asks
 * cpuid itself gets the processor's own answer: the instruction is not the system's to answer).
 */
typedef struct x86_cpu {
    char vendor[13], name[49], flags[640];
    int family, model, stepping;
    u32 max_leaf;
} x86_cpu;

static void x86_cpu_read(x86_cpu *c)
{
    static const struct { u8 leaf, reg, bit; const char *name; } features[] = {
        /* leaf 1: edx (reg 3), ecx (reg 2); leaf 7: ebx (reg 1), ecx (reg 2), edx (reg 3); 0x81 (0x80000001): ecx, edx */
        { 1, 3, 0, "fpu" }, { 1, 3, 1, "vme" }, { 1, 3, 2, "de" }, { 1, 3, 3, "pse" }, { 1, 3, 4, "tsc" }, { 1, 3, 5, "msr" },
        { 1, 3, 6, "pae" }, { 1, 3, 7, "mce" }, { 1, 3, 8, "cx8" }, { 1, 3, 9, "apic" }, { 1, 3, 11, "sep" }, { 1, 3, 12, "mtrr" },
        { 1, 3, 13, "pge" }, { 1, 3, 14, "mca" }, { 1, 3, 15, "cmov" }, { 1, 3, 16, "pat" }, { 1, 3, 17, "pse36" },
        { 1, 3, 19, "clflush" }, { 1, 3, 23, "mmx" }, { 1, 3, 24, "fxsr" }, { 1, 3, 25, "sse" }, { 1, 3, 26, "sse2" },
        { 1, 3, 28, "ht" }, { 0x81, 3, 11, "syscall" }, { 0x81, 3, 20, "nx" }, { 0x81, 3, 27, "rdtscp" }, { 0x81, 3, 29, "lm" },
        { 1, 2, 0, "pni" }, { 1, 2, 1, "pclmulqdq" }, { 1, 2, 9, "ssse3" }, { 1, 2, 12, "fma" }, { 1, 2, 13, "cx16" },
        { 1, 2, 19, "sse4_1" }, { 1, 2, 20, "sse4_2" }, { 1, 2, 22, "movbe" }, { 1, 2, 23, "popcnt" }, { 1, 2, 25, "aes" },
        { 1, 2, 26, "xsave" }, { 1, 2, 28, "avx" }, { 1, 2, 29, "f16c" }, { 1, 2, 30, "rdrand" }, { 1, 2, 31, "hypervisor" },
        { 0x81, 2, 0, "lahf_lm" }, { 0x81, 2, 5, "abm" }, { 0x81, 2, 8, "3dnowprefetch" },
        { 7, 1, 0, "fsgsbase" }, { 7, 1, 3, "bmi1" }, { 7, 1, 5, "avx2" }, { 7, 1, 8, "bmi2" }, { 7, 1, 9, "erms" },
        { 7, 1, 16, "avx512f" }, { 7, 1, 17, "avx512dq" }, { 7, 1, 18, "rdseed" }, { 7, 1, 19, "adx" },
        { 7, 1, 23, "clflushopt" }, { 7, 1, 28, "avx512cd" }, { 7, 1, 29, "sha_ni" }, { 7, 1, 30, "avx512bw" },
        { 7, 1, 31, "avx512vl" }, { 7, 2, 9, "vaes" }, { 7, 2, 10, "vpclmulqdq" },
    };
    u32 r[4], l1[4] = { 0 }, l7[4] = { 0 }, x1[4] = { 0 }, max_ext;
    size_t i, n = 0;
    memset(c, 0, sizeof(*c));
    cpuid(0, 0, r);
    c->max_leaf = r[0];
    memcpy(c->vendor, &r[1], 4);
    memcpy(c->vendor + 4, &r[3], 4);
    memcpy(c->vendor + 8, &r[2], 4);
    if (c->max_leaf >= 1) cpuid(1, 0, l1);
    if (c->max_leaf >= 7) cpuid(7, 0, l7);
    cpuid(0x80000000u, 0, r);
    max_ext = r[0];
    if (max_ext >= 0x80000001u) cpuid(0x80000001u, 0, x1);
    if (max_ext >= 0x80000004u) {
        cpuid(0x80000002u, 0, r); memcpy(c->name, r, 16);
        cpuid(0x80000003u, 0, r); memcpy(c->name + 16, r, 16);
        cpuid(0x80000004u, 0, r); memcpy(c->name + 32, r, 16);
    }
    for (i = 0; c->name[i] == ' '; i++) {}
    if (i) memmove(c->name, c->name + i, strlen(c->name + i) + 1);
    if (!c->name[0]) mg_strlcpy(c->name, "x86 processor", sizeof(c->name));
    c->family = (int)((l1[0] >> 8) & 15);
    c->model = (int)((l1[0] >> 4) & 15);
    if (c->family == 15) c->family += (int)((l1[0] >> 20) & 255);
    if (c->family == 6 || c->family >= 15) c->model |= (int)((l1[0] >> 12) & 0xF0);
    c->stepping = (int)(l1[0] & 15);
    for (i = 0; i < MG_COUNT(features); i++) {
        const u32 *regs = features[i].leaf == 1 ? l1 : features[i].leaf == 7 ? l7 : x1;
        int len;
        if (!(regs[features[i].reg] >> features[i].bit & 1)) continue;
        len = snprintf(c->flags + n, sizeof(c->flags) - n, "%s%s", n ? " " : "", features[i].name);
        if (len < 0 || (size_t)len >= sizeof(c->flags) - n) break;
        n += (size_t)len;
    }
}
#endif

/* "/sys/devices/system/cpu/cpu<N>/<rest>": <rest>, with N in *n; NULL for any other path. */
static const char *cpu_file(const char *g, int *n)
{
    const char *p = g + 27;
    if (strncmp(g, "/sys/devices/system/cpu/cpu", 27) || *p < '0' || *p > '9') return NULL;
    for (*n = 0; *p >= '0' && *p <= '9' && *n < 100000; p++) *n = *n * 10 + (*p - '0');
    return *p == '/' ? p + 1 : NULL;
}

/* Every one of `cpus` processors, as the kernel writes a list of them: "0-3". */
static void cpu_list(textbuf *t, int cpus)
{
    if (cpus > 1) tb_add(t, "0-%d\n", cpus - 1);
    else tb_add(t, "0\n");
}

/* The processors from `from` up to `to` of `cpus`, as the kernel writes a set of them: hexadecimal, 32 processors a group,
   the highest group first, with as many digits as the processors there are need. */
static void cpu_mask(textbuf *t, int from, int to, int cpus)
{
    int groups = (cpus + 31) / 32, k;
    for (k = groups - 1; k >= 0; k--) {
        int bits = k == groups - 1 && cpus % 32 ? cpus % 32 : 32, b;
        u32 v = 0;
        for (b = 0; b < 32; b++) {
            if (k * 32 + b >= from && k * 32 + b < to) v |= (u32)1 << b;
        }
        tb_add(t, "%0*x%s", (bits + 3) / 4, (unsigned)v, k ? "," : "\n");
    }
}

/*
 * The process's sizes in bytes as /proc/self/status, statm and stat say them to the process that reads them: what it has
 * resident, and of that what is shared (files' pages and shared memory, which its private footprint leaves out). Every
 * process of the app is one process here, whose memory Windows counts as one. An isolated process -- Chrome's renderer,
 * whose native code has a scope of the linker's own -- has what its own copies of the libraries hold and what their code
 * mapped (mg_mem_scope_usage); the app's own process the rest of Windows' count. Chrome's renderer had read the whole of it
 * for its own from the statm 0.1.0.804 added, 850 MB, and paused its page as one that used too much memory: Speedometer's
 * Start Test did nothing, and a page opened next stayed black (HP Elite x3, 0.1.0.806). The flag statm-whole gives every
 * process the whole again. The scope the sizes are of, 0 for the app's own process.
 */
static int process_sizes(u64 *resident, u64 *shared)
{
    const int scope = mg_ld_scope();
    const bool whole = mg_flag("statm-whole");
    u64 own, views, others = 0;
    int k;
    if (!whole && scope > 0 && scope < MG_LD_MAX_SCOPES && mg_bionic_process_pid(scope)) {
        mg_mem_scope_usage(scope, &own, &views);
        *shared = views + mg_ld_scope_bytes(scope);
        *resident = own + *shared;
        return scope;
    }
    *resident = mg_mem_usage();
    *shared = 0;
    if (whole) return 0;
    for (k = 1; k < MG_LD_MAX_SCOPES; k++) {
        if (!mg_bionic_process_pid(k)) continue;
        mg_mem_scope_usage(k, &own, &views);
        others += own;
    }
    /* (A quarter of the count at least: what is counted for the others is Windows' too, but asked at another moment.) */
    *resident = others < *resident - *resident / 4 ? *resident - others : *resident / 4;
    return 0;
}

static u32 process_rss_kb(void)
{
    u64 resident, shared;
    process_sizes(&resident, &shared);
    return (u32)(resident >> 10);
}

static char *synthetic(const char *g, size_t *size)
{
    textbuf t;
    const char *rest;
    int cpus = mg_cpu_count(), i, threads = 1;
    /* A thread's own files, /proc/self/task/<tid>/comm, status and stat: the process's, with the thread's id and name. */
    i32 task_tid = 0;
    char task_name[16], leaf[40];
    task_name[0] = 0;
    memset(&t, 0, sizeof(t));
    /* (The list only for the files that say the threads: walking them is not for every read of maps.) */
    if (!strncmp(g, "/proc/self/task/", 16) || !strcmp(g, "/proc/self/status") || !strcmp(g, "/proc/self/stat")) {
        task_list *l = process_tasks();
        int k = task_of(l, g, &rest);
        threads = l->n ? l->n : 1;
        if (!strncmp(g, "/proc/self/task/", 16)) {
            if (k < 0 || !*rest || strlen(rest) >= sizeof(leaf) - 10) {
                free(l);
                return NULL;
            }
            task_tid = l->tids[k];
            mg_strlcpy(task_name, l->names[k], sizeof(task_name));
            snprintf(leaf, sizeof(leaf), "/proc/self%s", rest);
            g = leaf;
        }
        free(l);
    }
    if (!strcmp(g, "/proc/cpuinfo")) {
        /* The processor's own, as Linux's file for it says it: what an app chooses its code by (NEON, sse4_2, asimd). */
#if MG_ARCH_X86_64 || MG_ARCH_X86
        x86_cpu c;
        x86_cpu_read(&c);
        for (i = 0; i < cpus; i++)
            tb_add(&t, "processor\t: %d\nvendor_id\t: %s\ncpu family\t: %d\nmodel\t\t: %d\nmodel name\t: %s\nstepping\t: %d\n"
                       "cpu MHz\t\t: 2000.000\ncache size\t: 4096 KB\nphysical id\t: 0\nsiblings\t: %d\ncore id\t\t: %d\ncpu cores\t: %d\n"
                       "fpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: %u\nwp\t\t: yes\nflags\t\t: %s\nbogomips\t: 4000.00\n"
                       "clflush size\t: 64\ncache_alignment\t: 64\naddress sizes\t: 39 bits physical, 48 bits virtual\n\n",
                   i, c.vendor, c.family, c.model, c.name, c.stepping, cpus, i, cpus, (unsigned)c.max_leaf, c.flags);
#elif MG_ARCH_ARM64
        /* (ARMv8's features every Windows on ARM device has: Advanced SIMD, the cryptographic extension, CRC32.) */
        for (i = 0; i < cpus; i++)
            tb_add(&t, "processor\t: %d\nBogoMIPS\t: 38.40\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid\n"
                       "CPU implementer\t: 0x51\nCPU architecture: 8\nCPU variant\t: 0xd\nCPU part\t: 0x805\nCPU revision\t: 14\n\n", i);
        tb_add(&t, "Hardware\t: Qualcomm Technologies, Inc\n");
#else
        /* (A processor with no SDIV is a Surface RT's Cortex-A9 (mg_cpu_arm_divide), which has no VFPv4 or LPAE either: an
           app that chose VFPv4's code by them would fault on it, Windows emulating no floating point, and one that chose
           SDIV would be trapped at every division. A phone's, and a Surface 2's Cortex-A15, have all three.) */
        const bool divide = mg_cpu_arm_divide();
        for (i = 0; i < cpus; i++)
            tb_add(&t, "processor\t: %d\nmodel name\t: ARMv7 Processor rev 4 (v7l)\nBogoMIPS\t: 38.40\n"
                       "Features\t: half thumb fastmult vfp edsp neon vfpv3 tls %s\n"
                       "CPU implementer\t: 0x41\nCPU architecture: 7\nCPU variant\t: 0x0\nCPU part\t: %s\nCPU revision\t: 4\n\n",
                   i, divide ? "vfpv4 idiva idivt vfpd32 lpae" : "vfpd32", divide ? "0xd03" : "0xc09");
        tb_add(&t, "Hardware\t: Qualcomm Technologies, Inc MSM\nRevision\t: 0000\nSerial\t\t: 0000000000000000\n");
#endif
    } else if (!strcmp(g, "/proc/meminfo")) {
        u64 limit = mg_mem_told(), used = mg_mem_usage(); /* (the flag memory-<MB>'s, else the process's limit) */
        if (!limit) limit = 1024ull * 1024 * 1024;
        tb_add(&t, "MemTotal:       %u kB\nMemFree:        %u kB\nMemAvailable:   %u kB\nBuffers:        0 kB\nCached:         0 kB\n"
                   "SwapTotal:      0 kB\nSwapFree:       0 kB\n",
               (unsigned)(limit >> 10), (unsigned)((limit > used ? limit - used : 0) >> 10), (unsigned)((limit > used ? limit - used : 0) >> 10));
    } else if (!strcmp(g, "/proc/self/maps") || !strcmp(g, "/proc/self/smaps")) {
        const bool details = g[11] == 's';
        maps_text(&t, details);
        /* (With no library loaded yet, smaps still says the page size, of a region of the app's heap.) */
        if (details && !t.n) {
            tb_add(&t, "10000000-10001000 rw-p 00000000 00:00 0 [anon:libc_malloc]\n");
            smaps_details(&t, MG_PAGE, PF_R | PF_W);
        }
        if (!t.s) tb_add(&t, "%s", "");
    } else if (!strcmp(g, "/proc/self/auxv")) {
        /*
         * The auxiliary vector, as the kernel's file has it (bionic/mg_libc_misc.c, mg_bionic_auxv_words): the page size,
         * AT_RANDOM's 16 bytes, the hardware's capabilities, the vDSO. Go's runtime, loaded as a library on Android, reads
         * its vector from here, having none from its loader: without the file it probed the page size with mincore and
         * read its clocks by number, thousands of faults a second, where the vDSO's clock is a call.
         */
        gulong words[64];
        size_t n = mg_bionic_auxv_words(words, MG_COUNT(words));
        t.s = (char *)mg_realloc(NULL, n * sizeof(gulong) + 1);
        memcpy(t.s, words, n * sizeof(gulong));
        t.n = n * sizeof(gulong);
    } else if (!strcmp(g, "/proc/self/cmdline")) {
        tb_add(&t, "%s", process_name());
        t.n++;                 /* the terminating NUL is part of the file */
    } else if (!strcmp(g, "/proc/self/status")) {
        /* The memory lines as the kernel writes them: what the process uses (Windows' count of it) is its resident and
           anonymous size, and its high-water mark the most it has been seen to use. Google Play services' memory metric
           reads VmHWM, and "failed to find: VmHWM" when it was not there (package 576). */
        static volatile u32 hwm_kb[MG_LD_MAX_SCOPES];
        u64 resident, shared;
        const int slot = process_sizes(&resident, &shared);
        u32 rss = (u32)(resident >> 10), file = (u32)(shared >> 10), hwm;
        char *comm = task_name[0] ? mg_strdup(task_name) : comm_name();
        if (file > rss) file = rss;
        if (rss > hwm_kb[slot]) hwm_kb[slot] = rss;
        hwm = hwm_kb[slot] > rss ? hwm_kb[slot] : rss;
        /* Every line Android 9's kernel (4.4) writes, in its order: an app's groups (inet, everybody, its cache's and its
           shared group), the namespaces' numbers, no capabilities, the system call filter every app has on Android 8 and
           later (Seccomp 2), and all processors allowed. Google Play's PairIP (libpairipcore.so) reads the file as it
           starts, with its maps and map_files. */
        /* (The process's id: 4242, or that of the app's other process whose code asks, as getpid answers there.) */
        const int me = process_of_scope(mg_ld_scope());
        tb_add(&t, "Name:\t%s\nState:\tR (running)\nTgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t1\nTracerPid:\t0\nUid:\t10100\t10100\t10100\t10100\n"
                   "Gid:\t10100\t10100\t10100\t10100\nFDSize:\t256\nGroups:\t3003 9997 20100 50100 \nNStgid:\t%d\nNSpid:\t%d\nNSpgid:\t%d\n"
                   "NSsid:\t%d\n", comm, me, task_tid ? (int)task_tid : me, me, task_tid ? (int)task_tid : me, me, me);
        free(comm);
        tb_add(&t, "VmPeak:\t%8u kB\nVmSize:\t%8u kB\nVmLck:\t%8u kB\nVmPin:\t%8u kB\nVmHWM:\t%8u kB\nVmRSS:\t%8u kB\n"
                   "RssAnon:\t%8u kB\nRssFile:\t%8u kB\nRssShmem:\t%8u kB\nVmData:\t%8u kB\nVmStk:\t%8u kB\nVmExe:\t%8u kB\n"
                   "VmLib:\t%8u kB\nVmPTE:\t%8u kB\nVmPMD:\t%8u kB\nVmSwap:\t%8u kB\nThreads:\t%d\n",
               hwm, rss, 0u, 0u, hwm, rss, rss - file, file, 0u, rss - file, 136u, 20u, 0u, 0u, 0u, 0u, threads);
        tb_add(&t, "SigQ:\t0/13342\nSigPnd:\t0000000000000000\nShdPnd:\t0000000000000000\nSigBlk:\t0000000000000000\nSigIgn:\t0000000000000000\n"
                   "SigCgt:\t0000000000000000\nCapInh:\t0000000000000000\nCapPrm:\t0000000000000000\nCapEff:\t0000000000000000\n"
                   "CapBnd:\t0000000000000000\nCapAmb:\t0000000000000000\nSeccomp:\t2\n");
        tb_add(&t, "Cpus_allowed:\t%x\nCpus_allowed_list:\t", cpus >= 32 ? 0xFFFFFFFFu : (1u << cpus) - 1u);
        cpu_list(&t, cpus);
        tb_add(&t, "Mems_allowed:\t1\nMems_allowed_list:\t0\nvoluntary_ctxt_switches:\t100\nnonvoluntary_ctxt_switches:\t10\n");
    } else if (!strcmp(g, "/proc/self/statm")) {
        /*
         * The process's sizes in pages, the kernel's seven: size, resident, shared, text, lib (0 since Linux 2.6), data and
         * dirty (0 likewise), as status says them in kilobytes. 2GIS's updater reads it (QtAppCoreUtil's SystemInformationCore)
         * and logged it missing just before it aborted (HP Elite x3, 0.1.0.803). The process's own (process_sizes).
         */
        u64 resident, shared;
        u32 pages, shared_pages;
        process_sizes(&resident, &shared);
        pages = (u32)(resident >> 12);
        shared_pages = (u32)(shared >> 12);
        if (shared_pages > pages) shared_pages = pages;
        tb_add(&t, "%u %u %u 34 0 %u 0\n", pages, pages, shared_pages, pages - shared_pages);
    } else if (!strcmp(g, "/proc/self/stat")) {
        /*
         * The process's line, the kernel's 52 fields: its number, its name in parentheses (the main thread's, as status
         * says it), state, parent, group and session as getppid, getpgrp and getsid answer them, its processor time in
         * ticks of 100 a second (all of it user time: Windows' count is one), its start after the boot, its sizes as
         * status says them, and the executable's and the first stack's places: the code's span (startcode, endcode, and
         * the data's and the heap's start after it), the first stack (startstack: argc, then argv, envp and the auxiliary
         * vector, bionic/mg_libc_misc.c), argv's strings and envp's (none).
         * Mir Pay's protection library (libgp.so) opens it as its first act, takes startstack for its way to the auxiliary
         * vector and on to the linker's list of libraries (ld/mg_ld_debug.c), and read through null when the file was not
         * there (package 759).
         */
        mg_addr code_lo = 0, code_hi = 0, stack = mg_bionic_initial_stack();
        const char *arg0 = ((char **)(void *)(stack + sizeof(mg_addr)))[0];
        mg_addr args_lo = (mg_addr)arg0, args_hi = args_lo + strlen(arg0) + 1;
        u64 cpu = mg_process_cpu_ns() / 10000000ull, start = mg_time_process_start_ns() / 10000000ull;
        u32 rss = process_rss_kb();
        char *comm = task_name[0] ? mg_strdup(task_name) : comm_name();
        mg_ld_exe_phdr(NULL, NULL, &code_lo, &code_hi);
        const int me = process_of_scope(mg_ld_scope());
        tb_add(&t, "%d (%s) R 1 %d %d 0 -1 4194368 0 0 0 0 %llu 0 0 0 20 0 %d 0 %llu %llu %u %llu %llu %llu %llu 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 "
                   "%llu %llu %llu %llu %llu %llu %llu 0\n",
               task_tid ? (int)task_tid : me, comm, me, me, (unsigned long long)cpu, threads, (unsigned long long)start, (unsigned long long)rss * 1024ull, rss / 4u,
               (unsigned long long)(MG_GUEST_LP64 ? ~0ull : 0xFFFFFFFFull), (unsigned long long)code_lo, (unsigned long long)code_hi, (unsigned long long)stack,
               (unsigned long long)code_hi, (unsigned long long)code_hi, (unsigned long long)code_hi, (unsigned long long)args_lo,
               (unsigned long long)args_hi, (unsigned long long)args_hi, (unsigned long long)args_hi);
        free(comm);
    } else if (!strcmp(g, "/proc/self/comm")) {
        /* The thread's name, the process's main thread's for the process (comm_name), as prctl and pthread_setname_np set it. */
        char *comm = task_name[0] ? mg_strdup(task_name) : comm_name();
        tb_add(&t, "%s\n", comm);
        free(comm);
    } else if (!strcmp(g, EXE_PATH) || !strcmp(g, "/proc/self/exe")) {
        /*
         * The executable, as a file: the image of app_process the process is shown to have (ld/mg_ld_debug.c), the bytes
         * that maps says are mapped from it at its place -- its ELF header, program headers and dynamic section, as the
         * file has them where Android's kernel mapped the real one. Code that finds the linker's list from the file reads
         * them so: T-Bank's and Mir Pay's protection (their unpacked code) reads /proc/self/exe's link, opens the file,
         * takes PT_DYNAMIC's distance from the first PT_LOAD, adds it to the file's first line in maps and looks there for
         * DT_DEBUG. Neither the file nor the line was there, and the code read r_debug from a null it kept.
         */
        mg_addr lo = 0, hi = 0;
        if (!mg_ld_exe_phdr(NULL, NULL, &lo, &hi) || hi <= lo) return NULL;
        t.s = (char *)mg_realloc(NULL, (size_t)(hi - lo) + 1);
        memcpy(t.s, (const void *)lo, (size_t)(hi - lo));
        t.n = (size_t)(hi - lo);
    } else if (!strcmp(g, "/proc/stat")) {
        tb_add(&t, "cpu  100 0 100 10000 0 0 0 0 0 0\n");
        for (i = 0; i < cpus; i++) tb_add(&t, "cpu%d 100 0 100 10000 0 0 0 0 0 0\n", i);
    } else if (!strcmp(g, "/proc/sys/kernel/random/boot_id") || !strcmp(g, "/proc/sys/kernel/random/uuid")) {
        kernel_uuid(&t, !strcmp(g, "/proc/sys/kernel/random/boot_id"));
    } else if (!strcmp(g, "/proc/version")) {
#if defined(__APPLE__)
        tb_add(&t, "Linux version 4.4.0-megler (megler@ios) #1 SMP PREEMPT\n");
#else
        tb_add(&t, "Linux version 4.4.0-megler (megler@w10m) #1 SMP PREEMPT\n");
#endif
    } else if (!strcmp(g, "/sys/devices/system/cpu/possible") || !strcmp(g, "/sys/devices/system/cpu/present") ||
               !strcmp(g, "/sys/devices/system/cpu/online")) {
        cpu_list(&t, cpus);
    } else if (!strncmp(g, "/sys/devices/system/cpu/cpu", 27) && strstr(g, "/cpufreq/")) {
        const char *leaf = strrchr(g, '/') + 1;
        const int n = atoi(g + 27);
        /*
         * A big.LITTLE phone's, as a Snapdragon 820 has them (the Elite x3's: two Kryo cores at 1.59 GHz, two at 2.15): the
         * first half of the cores little, the rest big. One frequency for every core left games that sort their cores by it
         * with an empty group: Asphalt 9 took the first of its (hw.cpuLittleMask/hw.cpuBigMask) and read address 0.
         */
        const bool big = cpus < 2 || n >= cpus / 2;
        if (n >= cpus) return NULL;
        if (!strcmp(leaf, "cpuinfo_max_freq") || !strcmp(leaf, "scaling_max_freq") || !strcmp(leaf, "scaling_cur_freq"))
            tb_add(&t, big ? "2150400\n" : "1593600\n");
        else if (!strcmp(leaf, "cpuinfo_min_freq") || !strcmp(leaf, "scaling_min_freq")) tb_add(&t, "307200\n");
        /* (The governor of a frequency that is the highest there is at every read, as these leaves say this one is: the
           kernel's "performance", which keeps it there. CPU-Z shows the governor, and logged FileNotFoundException for it.) */
        else if (!strcmp(leaf, "scaling_governor")) tb_add(&t, "performance\n");
        else return NULL;
    } else if ((rest = cpu_file(g, &i)) != NULL && (!strncmp(rest, "topology/", 9) || !strcmp(rest, "cpu_capacity"))) {
        /* A processor's place among the others, for code that spreads its threads over the cores by these files: one package
           of cores of one thread each, all of the kernel's whole capacity. Goofish's Flutter engine stops with "siblings file
           failed" and writes through a null pointer without them; Unity 6 reads cpu_capacity. Both the names the kernel has
           had for a package's and a core's processors are answered. */
        const char *leaf = rest + 9;
        if (i >= cpus) return NULL;
        if (!strcmp(rest, "cpu_capacity")) tb_add(&t, "1024\n");
        else if (!strcmp(leaf, "core_siblings_list") || !strcmp(leaf, "package_cpus_list")) cpu_list(&t, cpus);
        else if (!strcmp(leaf, "core_siblings") || !strcmp(leaf, "package_cpus")) cpu_mask(&t, 0, cpus, cpus);
        else if (!strcmp(leaf, "thread_siblings_list") || !strcmp(leaf, "core_cpus_list") || !strcmp(leaf, "core_id")) tb_add(&t, "%d\n", i);
        else if (!strcmp(leaf, "thread_siblings") || !strcmp(leaf, "core_cpus")) cpu_mask(&t, i, i + 1, cpus);
        else if (!strcmp(leaf, "physical_package_id")) tb_add(&t, "0\n");
        else return NULL;
    } else if (!strcmp(g, CHROME_COMMAND_LINE)) {
        if (chrome_itself())
            tb_add(&t, "chrome --in-process-gpu --renderer-process-limit=1 --disable-site-isolation-trials --enable-low-end-device-mode%s\n",
                   mg_flag("chrome-msaa") ? "" : " --gpu-rasterization-msaa-sample-count=0");
        else if (chromium_processes()) tb_add(&t, "chrome --in-process-gpu --renderer-process-limit=1 --disable-site-isolation-trials\n");
        else tb_add(&t, "chrome --single-process --in-process-gpu\n");
    } else {
        return NULL;
    }
    *size = t.n;
    return t.s;
}

/* ----------------------------------------------------- open descriptions */

enum { OBJ_FILE = 1, OBJ_MEM, OBJ_NULL, OBJ_RANDOM, OBJ_PIPE_R, OBJ_PIPE_W, OBJ_EVENT, OBJ_LOG, OBJ_EPOLL, OBJ_DIRFD, OBJ_EXT, OBJ_TIMER, OBJ_INOTIFY,
       OBJ_SIGNAL, OBJ_FIFO };

#define PIPE_CAP 65536u

typedef struct pipe_buf {
    u8 data[PIPE_CAP];
    u32 head, count;
    int readers, writers;
    i32 writes;                    /* writes that put something in it, under g_io_lock: each an edge for EPOLLET (epoll_check) */
    /* A named pipe's (OBJ_FIFO, "Named pipes" below): its opens for reading and for writing so far, whose change a blocking
       open waits for, and the node that names it while one does. */
    u32 r_opens, w_opens;
    struct fifo_node *node;
} pipe_buf;

/* A named pipe open now: its node's file on the host, and the pipe every descriptor opened by it shares. Among g_fifos, under
   g_io_lock, from its first open until its pipe's last end is closed or its name goes (unlink, rename over it). */
typedef struct fifo_node {
    char *host;
    pipe_buf *pipe;
    struct fifo_node *next;
} fifo_node;
static fifo_node *g_fifos;
/* What a node's file holds, all of it ("Named pipes" below). */
#define FIFO_MARK "megler: a named pipe (mkfifo), whose bytes are its process's own, never this file's\n"
#define FIFO_MARK_LEN (sizeof(FIFO_MARK) - 1)
static void fifo_unlinked(const char *h);
static void fifo_renamed(const char *a, const char *b);

typedef struct epoll_item {
    int fd;
    u32 events;
    u64 data;
    int last;                      /* what was last reported and still holds (EPOLLET) */
    i32 seq;                       /* the object's io_seq when it was last reported */
    bool disarmed;                 /* reported once with EPOLLONESHOT */
} epoll_item;

typedef struct gobj {
    int type;
    /* Its holds: the descriptors that name it, the calls under way on it, a shared mapping's (mg_fd_hold). Changed atomically
       (mg_fd_held_ref adds one without the lock); the last one let go under the lock (fd_put). */
    volatile i32 refs;
    int flags;                     /* the guest's O_* flags */
    mg_file *file;
    char *path;                    /* guest path, for files and directories */
    u32 ino;                       /* OBJ_FILE: its inode number (file_ino), its own for as long as it is open */
    const mg_lib *locker;          /* OBJ_FILE: the library whose code first set a lock on it with fcntl (db_locked) */
    bool sqlite;                   /* OBJ_FILE: SQLite locks it (its lock bytes at 1 GB: db_locked), whatever its name */
    u8 *mem;
    size_t mem_size;
    u64 pos;
    pipe_buf *pipe;
    /* OBJ_FIFO opened read-only without blocking: its pipe's w_opens then, so that POLLHUP waits for a writer that came after,
       as Linux's does (fifo_open) */
    u32 fifo_seen;
    u64 counter;                   /* eventfd */
    bool semaphore;
    /* timerfd: when it next expires, on the monotonic clock (0: disarmed); its interval; the expirations not read yet */
    u64 timer_next, timer_interval, timer_ticks;
    int timer_clock;
    u64 sig_mask;                  /* signalfd: its signals, bit n-1 for signal n (below) */
    char line[512];                /* a standard stream's unfinished line */
    u32 line_len;
    int log_level;
    epoll_item *items;
    int nitems, epoll_next;
    const mg_fd_ops *ops;          /* OBJ_EXT: another module's object (a socket) */
    void *ext;
    volatile i32 io_seq;           /* OBJ_EXT: the app's calls on it that have ended; OBJ_EVENT: its writes (epoll_check, EPOLLET) */
    /* OBJ_MEM made as shared memory (mg_fd_shm_create): writable, resized by ftruncate, and the protection mmap allows. */
    bool shm;
    int shm_prot;
    int shm_seals;                 /* memfd's F_ADD_SEALS */
    bool shm_written;              /* written, or mapped shared and writable, since it was made: else all zero (mg_fd_shm_zero) */
    /*
     * Its pages: a section of the host's (mg_section), of which every mmap is a view (mg_fd_shm_map), all the same memory,
     * as Linux's mappings of an ashmem region or a memfd are. `capacity` is what the section holds; NULL while the size is
     * 0. The descriptor keeps no view of its own: read and write map what they copy for as long as they copy it
     * (shm_copy). A view of its own took the region's size in address space once more while the descriptor was open:
     * Chromium in a single process maps each image it decodes twice, so that made three stretches of its size, and
     * Spotify's WebView ended out of memory on one of 126 MB with 135 MB the largest stretch free.
     *
     * Made only once something needs its pages (shm_section): a shared mapping of it, or a write. Until then it is all zero,
     * which a private mapping or a read needs no section for. Windows charges a section's whole size to the commit as it is
     * made, and ART makes each of its spaces an ashmem region it maps privately and closes at once: its 512 MB main space
     * in dex2oat was 512 MB more for an instant beside the private mapping's own (Spotify's compile, 0.1.0.952, 574 MB).
     */
    mg_section *section;
    size_t capacity;
    /* inotify (OBJ_INOTIFY, below): its watches, the events not read yet (oldest first), their count and bytes as read() gives
       them, the number of its next watch, and the next inotify among them all (g_inotify) */
    struct ino_watch *ino_watches;
    struct ino_event *ino_first, *ino_last;
    u32 ino_count, ino_bytes;
    i32 ino_next_wd;
    struct gobj *ino_next;
} gobj;

#define G_O_ACCMODE 3
#define G_O_CREAT 0100
#define G_O_EXCL 0200
#define G_O_TRUNC 01000
#define G_O_APPEND 02000
#define G_O_NONBLOCK 04000
/* (The one of these that is the processor's: ARM's and arm64's 040000, the x86s' 0200000, where 040000 is O_DIRECT.) */
#define G_O_DIRECTORY (MG_ARCH_X86_64 || MG_ARCH_X86 ? 0200000 : 040000)
#define G_O_CLOEXEC 02000000

/* Whether an object is an end of a pipe that reads, or one that writes: an anonymous pipe's, or a named pipe's by the way it
   was opened (O_RDWR: both). */
static bool pipe_reads(const gobj *o) { return o->type == OBJ_PIPE_R || (o->type == OBJ_FIFO && (o->flags & G_O_ACCMODE) != 1); }
static bool pipe_writes(const gobj *o) { return o->type == OBJ_PIPE_W || (o->type == OBJ_FIFO && (o->flags & G_O_ACCMODE) != 0); }

/* inotify's events and flags, as Linux numbers them (linux/inotify.h). */
#define G_IN_ACCESS 0x1u
#define G_IN_MODIFY 0x2u
#define G_IN_ATTRIB 0x4u
#define G_IN_CLOSE_WRITE 0x8u
#define G_IN_CLOSE_NOWRITE 0x10u
#define G_IN_OPEN 0x20u
#define G_IN_MOVED_FROM 0x40u
#define G_IN_MOVED_TO 0x80u
#define G_IN_CREATE 0x100u
#define G_IN_DELETE 0x200u
#define G_IN_DELETE_SELF 0x400u
#define G_IN_MOVE_SELF 0x800u
#define G_IN_ALL_EVENTS 0xFFFu
#define G_IN_Q_OVERFLOW 0x4000u
#define G_IN_IGNORED 0x8000u
#define G_IN_ONLYDIR 0x01000000u
#define G_IN_DONT_FOLLOW 0x02000000u
#define G_IN_EXCL_UNLINK 0x04000000u
#define G_IN_MASK_CREATE 0x10000000u
#define G_IN_MASK_ADD 0x20000000u
#define G_IN_ISDIR 0x40000000u
#define G_IN_ONESHOT 0x80000000u
/* The watches of every inotify there is: none, and the file calls look nothing up for them. */
static volatile i32 g_ino_watches;
static void ino_path(const char *g, u32 mask, u32 cookie, bool is_dir);
static void ino_self(const char *g, u32 mask, bool is_dir);
static void ino_destroy(struct gobj *o);

#define MAX_FDS 1024
static gobj *g_fds[MAX_FDS];
/* Each descriptor's fdsan owner tag (android_fdsan_exchange_owner_tag, below g_close), 0 for none. */
static u64 g_fd_tags[MAX_FDS];
static u8 g_cloexec[MAX_FDS];
static u8 g_fork_fd_unavailable[MAX_FDS];
/*
 * The process each descriptor is its own: the linker scope of one of the app's other processes whose code made it, or was
 * handed it (mg_fd_set_process: a ParcelFileDescriptor detached there), 0 for the app's own process. When such a process
 * ends its own are closed (mg_fd_close_process), as the kernel closes a dead process's: the WebView's renderer in a process
 * of its own, ended, kept its end of the Mojo channel open, and the browser, never told, waited for good on its
 * synchronous compositor's call to it.
 */
static u8 g_fd_process[MAX_FDS];
static void fd_made(int fd);
static mg_lock g_io_lock = MG_LOCK_NAMED("the descriptors' lock");
static bool g_io_inited;
static u32 file_ino(const char *host_path);

void mg_fd_fork_child(void)
{
    for (int fd = 0; fd < MAX_FDS; ++fd) {
        const gobj *o = g_fds[fd];
        if (!o || o->type == OBJ_FILE || o->type == OBJ_LOG || o->type == OBJ_NULL || o->type == OBJ_RANDOM) continue;
        /* Keep the descriptor number reserved. The child may close it or overwrite it. */
        g_fds[fd] = NULL;
        g_fork_fd_unavailable[fd] = 1;
    }
}

static int fd_lookup_error(int fd)
{
    return fd >= 0 && fd < MAX_FDS && g_fork_fd_unavailable[fd] ? GE_OPNOTSUPP : GE_BADF;
}

/*
 * A file's execute bit, which Windows has nowhere to keep. Android makes an app's files without one (FileOutputStream's
 * 0666 under the app's umask, 077), and access(X_OK) -- File.canExecute -- says no of such a file; here it said yes of
 * every file there was, though stat never gave one an execute bit. Facebook's apps load a module they downloaded only
 * when File.canWrite and File.canExecute say no of it and File.canRead yes: Messenger 586 on 0.1.0.734 made its language
 * pack read-only (which works since 0.1.0.672) and still said "Downloaded module file must be read only: ... download.zip
 * exists: true, read only:false / NoSplitFile" at every start, and the pack never loaded.
 *
 * What chmod gives a file -- its owner's execute bit, which is what access goes by for the app that owns it -- is kept
 * here, by the file's path on the host, for as long as the process runs: a rename takes it along (a directory's renamed
 * takes those of its files), an unlink drops it, and so does a file made anew at the path. A new start finds such a file
 * as Android makes one, without. The files of the app's own library folder have one, as Android's package manager gives
 * the libraries it puts there 0755. A directory has its own (0771): it may be searched.
 */
static mg_lock g_exec_lock = MG_LOCK_NAMED("exec's lock");
static char **g_exec;
static volatile i32 g_nexec;
static i32 g_exec_cap;

static i32 exec_find(const char *h)
{
    i32 i;
    for (i = 0; i < g_nexec; i++) {
        if (!strcmp(g_exec[i], h)) return i;
    }
    return -1;
}

static void exec_drop(i32 i)
{
    free(g_exec[i]);
    g_exec[i] = g_exec[g_nexec - 1];
    g_nexec = g_nexec - 1;
}

/* Whether the file at the host path `h` (not a directory's) has an execute bit. */
static bool exec_bit(const char *h)
{
    bool yes;
    if (g_lib_dir && !strncmp(h, g_lib_dir, strlen(g_lib_dir))) return true;
    if (!g_nexec) return false;
    mg_lock_acquire(&g_exec_lock);
    yes = exec_find(h) >= 0;
    mg_lock_release(&g_exec_lock);
    return yes;
}

/* The file at the host path `h` given an execute bit, or its bit taken away (chmod; an unlink; a file made anew). */
static void exec_set(const char *h, bool on)
{
    i32 i;
    if (!on && !g_nexec) return;
    mg_lock_acquire(&g_exec_lock);
    i = exec_find(h);
    if (on && i < 0) {
        if (g_nexec == g_exec_cap) {
            g_exec_cap = g_exec_cap ? g_exec_cap * 2 : 8;
            g_exec = (char **)mg_realloc(g_exec, (size_t)g_exec_cap * sizeof(*g_exec));
        }
        g_exec[g_nexec] = mg_strdup(h);
        g_nexec = g_nexec + 1;
    } else if (!on && i >= 0) {
        exec_drop(i);
    }
    mg_lock_release(&g_exec_lock);
}

/* The host path `a` renamed to `b`: what was at `b` is gone, and `a`'s bit goes along, and those of the files under `a`. */
static void exec_renamed(const char *a, const char *b)
{
    size_t n = strlen(a);
    i32 i;
    if (!g_nexec || !strcmp(a, b)) return;
    mg_lock_acquire(&g_exec_lock);
    i = exec_find(b);
    if (i >= 0) exec_drop(i);
    for (i = 0; i < g_nexec; i++) {
        if (!strncmp(g_exec[i], a, n) && (g_exec[i][n] == 0 || g_exec[i][n] == '/')) {
            char *moved = mg_sprintf("%s%s", b, g_exec[i] + n);
            free(g_exec[i]);
            g_exec[i] = moved;
        }
    }
    mg_lock_release(&g_exec_lock);
}

/*
 * exec_bit of a file by its guest path (normalized), the host's asked for only where a bit may be. A descriptor the core
 * opened by a host path (mg_fd_open_host: a ParcelFileDescriptor's file, an APK's) has no guest path, and no bit.
 */
static bool exec_bit_of(const char *g)
{
    char *h;
    bool yes;
    if (!g) return false;
    if (!g_nexec && !strstr(g, "/lib/")) return false;
    h = host_of_normal(g);
    yes = h && exec_bit(h);
    free(h);
    return yes;
}

/*
 * The descriptors' lock is never taken by a thread that holds the mappings' lock (mg_libc_mem.c). A thread that holds this
 * one and meets a page the app gave back with madvise -- a pipe's bytes copied into the app's buffer, epoll_wait's events
 * written into it, a select's sets or an epoll_ctl's event read from it -- is mended by the fault handler, which takes the
 * mappings' lock; a thread that held the mappings' lock and waited here meanwhile waited for good, and so did the other,
 * and every mmap, munmap, mprotect, madvise and descriptor of the app's after them. The write-back's hold of its file was
 * taken so, and mmap's hold of a shared file's descriptor. Should anything take it so again, the log says where at once,
 * and mg_fd_lock_taken_under_mappings counts it (the tests look).
 */
static volatile i32 g_io_under_mappings;
static void io_lock_wanted(const char *site)
{
    if (!mg_mem_lock_mine()) return;
    if (mg_atomic_add(&g_io_under_mappings, 1) == 1)
        mg_log(MG_LOG_ERROR, "io: the descriptors' lock is taken in %s by a thread that holds the mappings' lock: a thread that holds the "
               "descriptors' lock and meets a page given back waits for the mappings' lock, and the two may wait for each other for good", site);
}
#define mg_lock_acquire(l) ((l) == &g_io_lock ? (io_lock_wanted(__func__), mg_lock_acquire(l)) : mg_lock_acquire(l))
u32 mg_fd_lock_taken_under_mappings(void) { return (u32)g_io_under_mappings; }

/*
 * Who waits for what. Every thread that waits for descriptors -- poll, select and epoll_wait (wait_ready), a read or a
 * write of a pipe or an eventfd, the calls of a socket (bionic/mg_net.c, mg_fd_wait_locked) -- waits on a condition of
 * its own (mg_gthread.io_cond), and a change wakes those that wait on what changed: the objects their last look looked at
 * (ready_locked notes each), a pipe by either of its ends. A change of an object whose module announces its changes
 * without saying which (a socket: mg_fd_notify) wakes those that look at any such object.
 *
 * Every change woke every waiter, which each looked again at all of its own, in turn, under the one lock: 2000 bytes
 * passed back and forth between two threads over pipes took 87 ms with no other waiter and 1.76 s while 32 other threads
 * waited in epoll_wait each on an eventfd of its own, as an app's Loopers do (core/tests, t_wait_herd), and Play Store
 * downloaded apps at 270 KB/s, each of its QUIC packets of 1.3 KB waking all of its threads and Google Play services'
 * (package 575).
 */
#define IO_WATCH 32
/*
 * A wait that looks at an announcing object looks again after this at the latest: a change its module failed to announce
 * is seen within it, as the many other changes, which each woke every waiter, made it seen before. (Their callers work out
 * their own limits: a wait that ends so is one more look.)
 */
static u64 io_announced_look_ns(void)
{
#if MG_ARCH_ARM64
    /* The translated scheduler cannot enter guest code from Winsock's host callbacks. (Asked once: every wait of every
     * ARM64 Megler comes here.) */
    static volatile i32 translated = -1;
    if (translated < 0) translated = !strcmp(mg_host_name(), "win32-x64-arm64-translated");
    if (translated) return 8000000ull;
#endif
    return 200000000ull;
}
typedef struct io_waiter {
    struct io_waiter *prev, *next;     /* among g_waiters while it waits */
    mg_cond *cond;
    const void *watch[IO_WATCH];       /* what it waits on: an object, or for either end of a pipe its buffer */
    int nwatch;
    bool all;                          /* more than IO_WATCH, or not said: woken by every change */
    bool announced;                    /* among them an object whose module announces its changes (mg_fd_notify) */
} io_waiter;
static io_waiter *g_waiters;           /* those waiting now */
static io_waiter *g_looking;           /* the one whose look (wait_ready's check) is under way: ready_locked notes for it */

/* What every signalfd's waiters wait on: a signal that comes for one may be for any of them (mg_fd_signals_changed). */
static const u8 g_signalfd_key = 0;

static const void *wake_key(const gobj *o)
{
    if (o->type == OBJ_SIGNAL) return &g_signalfd_key;
    return o->pipe ? (const void *)o->pipe : (const void *)o;
}
static bool announces(const gobj *o) { return o->type == OBJ_EXT && o->ops && o->ops->announces; }

static void watch_note(io_waiter *w, const gobj *o)
{
    const void *k = wake_key(o);
    int i;
    if (announces(o)) w->announced = true;
    for (i = 0; i < w->nwatch; i++)
        if (w->watch[i] == k) return;
    if (w->nwatch < IO_WATCH) w->watch[w->nwatch++] = k;
    else w->all = true;
}

/* Wakes, with the lock held, those that wait on `o`; NULL: every waiter. */
static void wake_for(const gobj *o)
{
    const void *k = o ? wake_key(o) : NULL;
    io_waiter *w;
    int i;
    for (w = g_waiters; w; w = w->next) {
        bool hit = !o || w->all;
        for (i = 0; !hit && i < w->nwatch; i++) hit = w->watch[i] == k;
        if (hit) mg_cond_signal(w->cond);
    }
}

/* Wakes, with the lock held, those that look at an object whose module announces its changes. */
static void wake_announced(void)
{
    io_waiter *w;
    for (w = g_waiters; w; w = w->next)
        if (w->all || w->announced) mg_cond_signal(w->cond);
}

static void io_init(void)
{
    gobj *o;
    int i;
    if (g_io_inited) return;
    g_io_inited = true;
    /* 0 reads as end of file; 1 and 2 are the log. */
    o = (gobj *)mg_alloc(sizeof(*o));
    o->type = OBJ_NULL;
    o->refs = 1;
    g_fds[0] = o;
    for (i = 1; i <= 2; i++) {
        o = (gobj *)mg_alloc(sizeof(*o));
        o->type = OBJ_LOG;
        o->refs = 1;
        o->flags = 1;
        o->log_level = i == 1 ? MG_LOG_INFO : MG_LOG_WARN;
        g_fds[i] = o;
    }
}

/* Called with the lock held. */
static int fd_alloc_locked(gobj *o, int at_least)
{
    int fd;
    for (fd = at_least < 0 ? 0 : at_least; fd < MAX_FDS; fd++) {
        if (!g_fds[fd] && !g_fork_fd_unavailable[fd]) {
            int scope = mg_ld_scope();
            g_fds[fd] = o;
            g_cloexec[fd] = 0;
            g_fd_process[fd] = scope > 0 && scope < 256 && mg_bionic_process_pid(scope) ? (u8)scope : 0;
            fd_made(fd);
            return fd;
        }
    }
    return -1;
}

static int fd_new(gobj *o)
{
    int fd;
    io_init();
    mg_lock_acquire(&g_io_lock);
    fd = fd_alloc_locked(o, 3);
    mg_lock_release(&g_io_lock);
    if (fd < 0) mg_set_errno(GE_MFILE);
    return fd;
}

static gobj *fd_get(int fd)
{
    gobj *o;
    io_init();
    if (fd < 0 || fd >= MAX_FDS) return NULL;
    mg_lock_acquire(&g_io_lock);
    o = g_fds[fd];
    if (o) mg_atomic_add(&o->refs, 1);
    mg_lock_release(&g_io_lock);
    return o;
}

static void obj_destroy(gobj *o)
{
    /* The last descriptor of an open file closed: what its watches are told (inotify, below), as Linux tells them when the
       file is released -- whether it was open for writing, and a directory's. */
    if (g_ino_watches && o->path && ((o->type == OBJ_FILE && o->file) || o->type == OBJ_DIRFD))
        ino_path(o->path, (o->flags & G_O_ACCMODE) ? G_IN_CLOSE_WRITE : G_IN_CLOSE_NOWRITE, 0, o->type == OBJ_DIRFD);
    if (o->type == OBJ_INOTIFY) ino_destroy(o);
    if (o->type == OBJ_SIGNAL) mg_signalfd_watch(o->sig_mask, 0);
    if (o->file) mg_file_close(o->file);
    if (o->type == OBJ_EXT && o->ops && o->ops->close) o->ops->close(o->ext);
    if (o->type == OBJ_LOG && o->line_len) mg_log(o->log_level, "%.*s", (int)o->line_len, o->line);
    /* Shared memory: the app's own views keep the pages until they are unmapped. */
    if (o->section) mg_section_close(o->section);
    free(o->mem);
    free(o->path);
    free(o->items);
    free(o);
}

/* A named pipe's node taken off g_fifos (its pipe's last end closed, or its name gone), with the lock held: the pipe, if it
   lives on, is its descriptors' alone, and the next open of the name makes another. */
static void fifo_node_drop(fifo_node *n)
{
    fifo_node **at;
    for (at = &g_fifos; *at; at = &(*at)->next) {
        if (*at == n) {
            *at = n->next;
            break;
        }
    }
    if (n->pipe) n->pipe->node = NULL;
    free(n->host);
    free(n);
}

static void fd_put(gobj *o)
{
    bool last;
    pipe_buf *p = NULL;
    mg_lock_acquire(&g_io_lock);
    last = mg_atomic_add(&o->refs, -1) == 0;
    if (last && o->pipe) {
        p = o->pipe;
        if (pipe_reads(o)) p->readers--;
        if (pipe_writes(o)) p->writers--;
        /* (A named pipe's bytes go with its last end, as Linux's: the next open finds it empty.) */
        if (p->readers || p->writers) p = NULL;
        else if (p->node) fifo_node_drop(p->node);
        wake_for(o);
    }
    mg_lock_release(&g_io_lock);
    if (last) {
        free(p);
        obj_destroy(o);
    }
}

int mg_fd_register_with(const mg_fd_ops *ops, void *ext, int flags)
{
    gobj *o = (gobj *)mg_alloc(sizeof(*o));
    int fd;
    o->type = OBJ_EXT;
    o->refs = 1;
    o->ops = ops;
    o->ext = ext;
    o->flags = flags & (G_O_ACCMODE | G_O_NONBLOCK);
    fd = fd_new(o);
    if (fd < 0) free(o);
    else if (flags & G_O_CLOEXEC) g_cloexec[fd] = 1;
    return fd;
}

int mg_fd_register(const mg_fd_ops *ops, void *ext) { return mg_fd_register_with(ops, ext, 2); }

void *mg_fd_ext(int fd, const mg_fd_ops *ops)
{
    gobj *o = fd_get(fd);
    void *e = NULL;
    if (!o) return NULL;
    if (o->type == OBJ_EXT && o->ops == ops) e = o->ext;
    fd_put(o);
    return e;
}

void *mg_fd_ext_hold(int fd, const mg_fd_ops *ops, void **held, int *flags)
{
    gobj *o = fd_get(fd);
    *held = NULL;
    if (!o) {
        mg_set_errno(GE_BADF);
        return NULL;
    }
    if (o->type != OBJ_EXT || o->ops != ops) {
        fd_put(o);
        mg_set_errno(GE_NOTSOCK);
        return NULL;
    }
    *held = o;
    if (flags) *flags = o->flags;
    return o->ext;
}

MG_HOSTCB void mg_fd_notify(void)
{
    mg_lock_acquire(&g_io_lock);
    wake_announced();
    mg_lock_release(&g_io_lock);
}

/* ------------------------------------------------------------------ open */

int mg_fd_open_host(const char *host_path, int host_flags)
{
    int err = 0, fd;
    mg_file *f = mg_file_open(host_path, host_flags, &err);
    gobj *o;
    if (!f) {
        mg_set_errno(mg_errno_of(err));
        return -1;
    }
    o = (gobj *)mg_alloc(sizeof(*o));
    o->type = OBJ_FILE;
    o->refs = 1;
    o->file = f;
    o->ino = file_ino(host_path);
    o->flags = (host_flags & MG_O_WRITE) ? ((host_flags & MG_O_READ) ? 2 : 1) : 0;
    fd = fd_new(o);
    if (fd < 0) obj_destroy(o);
    return fd;
}

/*
 * The flags trace-files-<library>: each file the code of a library whose name starts with <library> opens or looks at
 * through the C library (open, openat, stat, lstat, fstatat, access, faccessat, readlink, opendir), said with the path and
 * what the call gave, at most 3000 lines a run. What a library that checks the device it runs on looks at: Google Play
 * services' DroidGuard opens /proc/cpuinfo so (its calls by number, /sys/fs/selinux/enforce, are trace-syscalls'). Known
 * by the call's return address, which is the library's where its code calls the C library directly, as on a 32-bit ARM
 * host; a call from another function of this layer is not said. Code that is no library's -- a protector's, which unpacks
 * itself into memory of its own (Mir Pay's libgp.so) -- is "anonymous" (trace-files-anonymous), said by its address.
 */
const char *megler_data_dir(void);
const char *mg_ld_symbol_at(const void *addr, const char **lib_name, const void **sym_addr, const void **lib_base);
static char g_files_traced[4][64];
static volatile i32 g_files_traced_n = -1, g_files_lines;

static void files_traced_add(const char *rest, void *user)
{
    (void)user;
    if (g_files_traced_n < (i32)MG_COUNT(g_files_traced) && *rest) mg_strlcpy(g_files_traced[g_files_traced_n++], rest, sizeof(g_files_traced[0]));
}

static void file_said(const char *what, const char *path, long result, const void *ret)
{
    const char *lib = NULL;
    const void *sym = NULL, *base = NULL;
    char err[24];
    i32 i;
    if (g_files_traced_n < 0) {
        if (!megler_data_dir()[0]) return;
        g_files_traced_n = 0;
        mg_flags_each("trace-files-", files_traced_add, NULL);
    }
    if (!g_files_traced_n || !ret) return;
    mg_ld_symbol_at(ret, &lib, &sym, &base);
    /* (trace-files-anonymous: code of no library's -- a protector's, unpacked into memory of its own, as Mir Pay's is.) */
    if (!lib) {
        if (!mg_mmap_holds(ret)) return;          /* (the layer's own code: Megler's opens of the Android root) */
        lib = "anonymous";
        base = NULL;
    }
    for (i = 0; i < g_files_traced_n; i++) {
        if (strncmp(lib, g_files_traced[i], strlen(g_files_traced[i]))) continue;
        err[0] = 0;
        if (result < 0) snprintf(err, sizeof(err), " (errno %d)", *mg_errno_ptr());
        if (mg_atomic_add(&g_files_lines, 1) <= 3000)
            mg_info("files: %s+0x%x %s(\"%s\") = %ld%s", lib, (unsigned)((const u8 *)ret - (const u8 *)base), what, path ? path : "(null)", result, err);
        return;
    }
}
/* Where the function this is written in returns to: called by a guest, an address in the guest's code (as mg_libc_mem.c's). */
#if defined(_MSC_VER)
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
#define FILE_CALLER() _ReturnAddress()
#else
#define FILE_CALLER() MG_HOST_CALLER()
#endif
#define FILE_SAID(what, path, result) file_said(what, path, (long)(result), FILE_CALLER())

/*
 * What goes wrong with a database's files is said, 40 lines a run at the most: a write that failed or came short, a size
 * that could not be set, a flush the disk refused, the database unlinked, renamed or replaced while a descriptor of it is
 * open, and one database locked by two libraries (db_locked). Signal's and Telegram's databases were found malformed on
 * phones (0.1.0.696 and 0.1.0.699), and their logs had nothing of the file layer's that tells why. A database is known
 * by its name: one that ends with .db, .sqlite or .sqlite3, and the files SQLite keeps beside it.
 */
static volatile i32 g_db_lines;

/* 1: a database's own file, by its name; 2: its write-ahead log, the index of that, or its rollback journal; 0: neither. */
static int db_file(const char *path)
{
    static const char *const ends[] = { ".db", ".sqlite", ".sqlite3" };
    static const char *const beside[] = { "-wal", "-shm", "-journal" };
    size_t n = path ? strlen(path) : 0, i, k;
    for (k = 0; k <= MG_COUNT(beside); k++) {
        size_t m = n;
        if (k) {
            size_t b = strlen(beside[k - 1]);
            if (n <= b || memcmp(path + n - b, beside[k - 1], b)) continue;
            m = n - b;
        }
        for (i = 0; i < MG_COUNT(ends); i++) {
            size_t e = strlen(ends[i]);
            if (m > e && !memcmp(path + m - e, ends[i], e)) return k ? 2 : 1;
        }
    }
    return 0;
}

static bool db_line(void) { return mg_atomic_add(&g_db_lines, 1) <= 40; }

/*
 * A file SQLite locks: its locks are at its lock bytes, 1 GB into the file (os_unix.c's PENDING_BYTE 0x40000000, the
 * RESERVED byte after it, the 510 SHARED bytes after that), wherever the struct flock's start is -- 4 bytes in on a 32-bit
 * ABI's flock, 8 in its flock64 and on the 64-bit ABIs'. Viber's databases have no name a database's has (viber_messages,
 * viber_data, viber_prefs), and the lines of what went wrong with them were not said (0.1.0.758, where Viber's SQLite
 * found one of them malformed at every start).
 */
static bool sqlite_lock_at(const void *flock)
{
    u64 at4 = mg_rd32((const u8 *)flock + 4), at8 = mg_rd32((const u8 *)flock + 8) | ((u64)mg_rd32((const u8 *)flock + 12) << 32);
    return (at4 >= 0x40000000u && at4 < 0x40000200u) || (at8 >= 0x40000000u && at8 < 0x40000200u);
}

/* Whether the descriptor's file is a database's: by its name (db_file), or as SQLite locks it (sqlite_lock_at). */
static int db_obj(const gobj *o) { return o->sqlite ? 1 : db_file(o->path); }

/*
 * A file opened over and over: the first 200 opens of one path within 10 s are said once, with the Java frames of the
 * thread that opened it last (mg_core_thread_detail), as an app's loop shows itself (Google Play services read its module
 * configuration and rewrote ChimeraConfigService.xml a hundred times a second, on several threads, in every app). A few
 * paths at most are said; the table is by a hash of the path, and a collision only starts a count again. stat is counted
 * the same way (stat_counted), in a table of its own: the Play Store's main thread spent a third to three quarters of its
 * time in File.lastModified on the BlackBerry Leap, where a stat costs a millisecond or more.
 */
static void path_counted(int kind, const char *path)
{
    enum { SLOTS = 64, TIMES = 200, WINDOW_MS = 10000, SAID_MAX = 6 };
    static struct { volatile u32 hash, count, from, said; } slots[2][SLOTS];
    static volatile i32 said_total[2];
    u32 h = 2166136261u, now = (u32)(mg_time_monotonic_ns() / 1000000ull), i;
    const char *c;
    char frames[1500];
    for (c = path; *c; c++) h = (h ^ (u8)*c) * 16777619u;
    i = h % SLOTS;
    if (slots[kind][i].hash != h || now - slots[kind][i].from > WINDOW_MS) {
        slots[kind][i].hash = h;
        slots[kind][i].from = now;
        slots[kind][i].count = 1;
        return;
    }
    if (++slots[kind][i].count != TIMES || slots[kind][i].said || mg_atomic_add(&said_total[kind], 1) > SAID_MAX) return;
    slots[kind][i].said = 1;
    mg_core_thread_detail(frames, sizeof(frames));
    mg_warn("%s: %s %s %u times in %u ms%s", kind ? "stat" : "open", path, kind ? "asked of" : "opened", (unsigned)TIMES,
            (unsigned)(now - slots[kind][i].from), frames[0] ? frames : " (not from Java)");
}
static void open_counted(const char *path) { path_counted(0, path); }
static void stat_counted(const char *path) { path_counted(1, path); }

static bool fifo_marked(const char *h, u64 size);
static int fifo_open(gobj *o, const char *h);

static int g_open(const char *path, int flags, int mode)
{
    char *g, *h;
    gobj *o;
    mg_stat st;
    int fd, err = 0, hf = 0, acc = flags & G_O_ACCMODE, mf;
    (void)mode;
    mg_trace("open(%s, 0x%x)", path ? path : "(null)", (unsigned)flags);
    if (path && *path) open_counted(path);
    if (!path || !*path) {
        mg_set_errno(GE_NOENT);
        return -1;
    }
    g = normalize(path);
    o = (gobj *)mg_alloc(sizeof(*o));
    o->refs = 1;
    o->flags = flags;
    o->path = g;
    if (!strcmp(g, "/dev/null") || !strcmp(g, "/dev/zero")) {
        o->type = OBJ_NULL;
    } else if (!strcmp(g, "/dev/urandom") || !strcmp(g, "/dev/random")) {
        o->type = OBJ_RANDOM;
    } else if (!strcmp(g, "/dev/ashmem")) {
        /* ashmem as libcutils (and Chromium's copy of it) opens it: a region of no size yet, named and sized by ioctl. */
        o->type = OBJ_MEM;
        o->shm = true;
        o->shm_prot = 7;
        o->mem = (u8 *)mg_alloc(1);
        o->mem_size = 0;
    } else if ((mf = map_files_what(g, NULL)) >= 0) {
        /* /proc/self/map_files: the directory opens as one; its links are not followed for an app (EPERM). */
        if (mf != 1 || acc) {
            obj_destroy(o);
            mg_set_errno(mf == 1 ? GE_ISDIR : mf == 2 ? GE_PERM : GE_NOENT);
            return -1;
        }
        o->type = OBJ_DIRFD;
    } else if (is_synthetic(g)) {
        size_t n = 0;
        o->mem = (u8 *)synthetic(g, &n);
        if (!o->mem) {
            obj_destroy(o);
            mg_set_errno(GE_NOENT);
            return -1;
        }
        o->mem_size = n;
        o->type = OBJ_MEM;
    } else {
        bool is_dir, asked = true, read_only = false, existed = true, fifo = false;
        int why = 0;
        h = host_of_normal(g);
        /*
         * Whether it is a directory decides the rest, and an ordinary path is asked first. A foreign one is not: asking costs it a
         * call to whoever owns it (on a phone, Windows' broker), and so does opening. It is opened as a file, and the answer to
         * that says when it was a directory after all.
         */
        if (!h) {
            is_dir = leads_to_mount(g);
            if (!is_dir) why = acc ? GE_ACCES : GE_NOENT;
        } else if (mg_path_is_foreign(h) && !(flags & G_O_DIRECTORY)) {
            is_dir = asked = false;
        } else if (mg_path_stat(h, &st, NULL)) {
            is_dir = st.is_dir;
            read_only = st.read_only;
            fifo = !is_dir && fifo_marked(h, st.size);
        } else {
            /* (A directory that is only the way to a mount is one with nothing of the host's behind it.) */
            is_dir = leads_to_mount(g);
            existed = is_dir;
        }
        if (!why && !is_dir && (flags & G_O_DIRECTORY)) why = GE_NOTDIR;
        /* A file made read-only (chmod) is not opened for writing, whoever this process is on the host (root under qemu). */
        if (!why && !is_dir && acc && read_only) why = GE_ACCES;
        /* A named pipe (mkfifo, "Named pipes" below): an end of its pipe, never its file's bytes, which O_TRUNC leaves alone. */
        if (!why && fifo) {
            if ((flags & (G_O_CREAT | G_O_EXCL)) == (G_O_CREAT | G_O_EXCL)) why = GE_EXIST;
            else why = fifo_open(o, h);
        }
        /* Nor is a file of the host's own, which Android has on a file system mounted read-only (/system). */
        if (!why && !fifo && !is_dir && (acc || (flags & G_O_TRUNC)) && in_fixed_file(g)) why = GE_ROFS;
        /*
         * Nor is the system image or the installed APK, by its real Android owner: the app owns neither, and cannot write,
         * create or truncate there (fs_write_denied, "the Android filesystem's owners" above). EROFS for /system, EACCES
         * for the APK -- an Android app cannot write its own base.apk. Reads are left alone (both are world-readable).
         */
        if (!why && !fifo && !is_dir && (acc || (flags & (G_O_CREAT | G_O_TRUNC)))) {
            int denied = fs_write_denied(g);
            if (denied) why = denied;
        }
        if (!why && !fifo && !is_dir) {
            if (acc == 0) hf = MG_O_READ;
            else if (acc == 1) hf = MG_O_WRITE;
            else hf = MG_O_READ | MG_O_WRITE;
            if (flags & G_O_CREAT) hf |= MG_O_CREATE;
            if (flags & G_O_EXCL) hf |= MG_O_EXCL;
            if (flags & G_O_TRUNC) hf |= MG_O_TRUNC;
            if (flags & G_O_APPEND) hf |= MG_O_APPEND;
            o->file = mg_file_open(h, hf, &err);
            if (o->file) {
                o->type = OBJ_FILE;
                o->ino = file_ino(h);
            } else if (!asked && err == MG_E_ISDIR) is_dir = true;
            else {
                /* (An error the layer has no name for, an I/O error to the app: said with the host's number, the first 10.) */
                static volatile i32 said;
                if (err == MG_E_IO && mg_atomic_add(&said, 1) <= 10)
                    mg_warn("file: an open of %s (0x%x) failed: the host's error %u, an I/O error to the app", g, (unsigned)flags,
                            (unsigned)mg_host_last_error());
                why = mg_errno_of(err);
            }
        }
        if (!why && is_dir) {
            if (acc) why = GE_ISDIR;
            else o->type = OBJ_DIRFD;
        }
        /* (A file made where there was none has no execute bit, whatever one that was there once had.) */
        if (!why && o->type == OBJ_FILE && (flags & G_O_CREAT) && !existed) exec_set(h, false);
        free(h);
        if (why) {
            obj_destroy(o);
            mg_set_errno(why);
            return -1;
        }
        /* What its watches and its directory's are told (inotify, below): a file made, one emptied by O_TRUNC, the open. */
        if (g_ino_watches) {
            if (o->type == OBJ_FILE && (flags & G_O_CREAT) && !existed) ino_path(g, G_IN_CREATE, 0, false);
            else if (o->type == OBJ_FILE && (flags & G_O_TRUNC) && acc) ino_path(g, G_IN_MODIFY, 0, false);
            ino_path(g, G_IN_OPEN, 0, o->type == OBJ_DIRFD);
        }
    }
    fd = fd_new(o);
    if (fd < 0) {
        /* (A named pipe's end goes as one closed: its pipe counted it.) */
        if (o->pipe) fd_put(o);
        else obj_destroy(o);
        return -1;
    }
    if (flags & G_O_CLOEXEC) g_cloexec[fd] = 1;
    return fd;
}

static int g_openat(int dirfd, const char *path, int flags, int mode)
{
    /* AT_FDCWD is -100. Relative to another directory: join the two paths. */
    if (dirfd != -100 && path && path[0] != '/') {
        gobj *d = fd_get(dirfd);
        char *full;
        int r;
        if (!d || !d->path) {
            if (d) fd_put(d);
            mg_set_errno(GE_BADF);
            return -1;
        }
        full = mg_sprintf("%s/%s", d->path, path);
        fd_put(d);
        r = g_open(full, flags, mode);
        free(full);
        return r;
    }
    return g_open(path, flags, mode);
}

static int g_creat(const char *path, int mode) { return g_open(path, 1 | G_O_CREAT | G_O_TRUNC, mode); }
/* What _FORTIFY_SOURCE calls for an open whose flags need no mode: the same, with none. */
static int g_open_2(const char *path, int flags) { return g_open(path, flags, 0); }
static int g_openat_2(int dirfd, const char *path, int flags) { return g_openat(dirfd, path, flags, 0); }

/*
 * Who closed each descriptor last (its thread's id and its process's linker scope), for the line a close of one that is
 * not open says: all of an app's processes share one table here, and a descriptor one closes under another's feet is
 * found so (the WebView's renderer apart: Chromium ends the app when a close fails).
 */
static i32 g_fd_closed_tid[MAX_FDS];
static u8 g_fd_closed_scope[MAX_FDS];
/* And who made it (its thread's id and the linker scope then): fd_alloc_locked, g_dup3. */
static i32 g_fd_made_tid[MAX_FDS];
static u8 g_fd_made_scope[MAX_FDS];
/* (The first 20 such closes are said.) */
static volatile i32 g_fd_ebadf_said;
static void fd_made(int fd)
{
    if (mg_guest_tp_get()) {
        int scope = mg_ld_scope();
        g_fd_made_tid[fd] = mg_gthread_self()->tid;
        g_fd_made_scope[fd] = scope > 0 && scope < 256 ? (u8)scope : 0;
    } else {
        g_fd_made_tid[fd] = 0;
        g_fd_made_scope[fd] = 0;
    }
}

static int g_close(int fd)
{
    gobj *o;
    bool unavailable;
    io_init();
    if (fd < 0 || fd >= MAX_FDS) {
        mg_set_errno(GE_BADF);
        return -1;
    }
    mg_lock_acquire(&g_io_lock);
    o = g_fds[fd];
    g_fds[fd] = NULL;
    unavailable = g_fork_fd_unavailable[fd] != 0;
    g_fork_fd_unavailable[fd] = 0;
    mg_lock_release(&g_io_lock);
    if (unavailable) return 0;
    if (!o) {
        if (mg_guest_tp_get() && mg_atomic_add(&g_fd_ebadf_said, 1) < 20) {
            int scope = mg_ld_scope();
            mg_warn("close(%d): not open (EBADF), asked by thread %d of scope %d; it was made by thread %d of scope %d and closed last by"
                    " thread %d of scope %d", fd, (int)mg_gthread_self()->tid, scope, (int)g_fd_made_tid[fd], (int)g_fd_made_scope[fd],
                    (int)g_fd_closed_tid[fd], (int)g_fd_closed_scope[fd]);
        }
        mg_set_errno(GE_BADF);
        return -1;
    }
    if (mg_guest_tp_get()) {
        int scope = mg_ld_scope();
        g_fd_closed_tid[fd] = mg_gthread_self()->tid;
        g_fd_closed_scope[fd] = scope > 0 && scope < 256 ? (u8)scope : 0;
    }
    g_fd_tags[fd] = 0;
    fd_put(o);
    return 0;
}

/*
 * fdsan, bionic's file descriptor sanitizer (Android 10 on, <android/fdsan.h>): the owner tag of each descriptor
 * (android_fdsan_exchange_owner_tag, _close_with_tag, _get_owner_tag), the tags' parts, and the process's error level. Its
 * functions were not here at all, and Android 9's libc.so has none: QQ Music's libfd_scan_setter.so, told the device is
 * Android 14, takes android_fdsan_set_error_level by dlsym and calls it unchecked, and the app ended calling address 0
 * (0.1.0.880); Tencent's RMonitor and Cronet import them weakly. The tags are kept and answered as bionic's are -- an
 * exchange takes only from the tag expected, a close drops the tag -- but nothing is checked: a mismatch, or a plain close
 * of an owned descriptor, which Android reports at the error level (or aborts at FATAL), passes here unsaid. The level is
 * kept and told; it starts at WARN_ONCE, an app's process's on Android.
 */
static volatile i32 g_fdsan_level = 1;           /* ANDROID_FDSAN_ERROR_LEVEL_WARN_ONCE */

static u64 g_fdsan_create_owner_tag(u32 type, u64 tag)
{
    if (!tag) return 0;
    return ((u64)(type & 0xFF) << 56) | (tag & ((1ull << 56) - 1));
}

static void g_fdsan_exchange_owner_tag(int fd, u64 expected, u64 tag)
{
    if (fd < 0 || fd >= MAX_FDS) return;
    mg_lock_acquire(&g_io_lock);
    if (g_fd_tags[fd] == expected) g_fd_tags[fd] = tag;
    mg_lock_release(&g_io_lock);
}

static u64 g_fdsan_get_owner_tag(int fd)
{
    return fd >= 0 && fd < MAX_FDS ? g_fd_tags[fd] : 0;
}

static int g_fdsan_close_with_tag(int fd, u64 tag)
{
    (void)tag;
    return g_close(fd);
}

static const char *g_fdsan_get_tag_type(u64 tag)
{
    static const char *const names[] = { "native object of unknown type", "FILE*", "DIR*", "unique_fd", "sqlite", "FileInputStream",
                                         "FileOutputStream", "RandomAccessFile", "ParcelFileDescriptor", "ART FdFile",
                                         "DatagramSocketImpl", "SocketImpl", "ZipArchive", "native_handle_t", "Parcel" };
    u32 type = (u32)(tag >> 56);
    if (type == 0xFF) return "Java object of unknown type";
    return type < MG_COUNT(names) ? names[type] : names[0];
}

static u64 g_fdsan_get_tag_value(u64 tag) { return (u64)((i64)(tag << 8) >> 8); }
static int g_fdsan_get_error_level(void) { return g_fdsan_level; }
static int g_fdsan_set_error_level(int level) { return mg_atomic_xchg(&g_fdsan_level, level); }
static int g_fdsan_set_error_level_from_property(int level) { return g_fdsan_set_error_level(level); }

/*
 * An open or a close that bionic makes inside its C library for an app's call -- fopen's open, fclose's close, mkstemp's,
 * zlib's gzopen's -- made through libc.so's open and close as there (tools/libc-calls.c), which go on through __openat and
 * ___close: an inline hook an app put there (AppGuard's, Ark ReCode's) sees it, as on Android. The core's own files are
 * not opened so. With no libc.so of the system's (or the flag libc-direct), the core's functions. No lock of the core's is
 * held around the call: the hook is the app's code, which may open, close and read files of its own.
 */
int mg_guest_open(const char *path, int flags, int mode)
{
    void *fn = mg_ld_libc_function("open");
    if (fn) return MG_GFN(int (*)(const char *, int, int), fn)(path, flags, mode);
    return g_open_said(path, flags, mode);
}

int mg_guest_close(int fd)
{
    void *fn = mg_ld_libc_function("close");
    if (fn) return MG_GFN(int (*)(int), fn)(fd);
    return g_close(fd);
}

/* ------------------------------------------------------------ read, write */

/*
 * The earliest time an armed timer looked at during a wait's check expires (0: none), so that the wait looks again then
 * (wait_ready). Set by timer_catch_up, read and cleared by wait_ready; all of it under the lock.
 */
static u64 g_timer_wake;

/* A timer's expirations up to now counted, and when it next expires noted in g_timer_wake. Called with the lock held. */
static void timer_catch_up(gobj *o)
{
    u64 now;
    if (!o->timer_next) return;
    now = mg_time_monotonic_ns();
    if (now >= o->timer_next) {
        if (o->timer_interval) {
            u64 k = (now - o->timer_next) / o->timer_interval + 1;
            o->timer_ticks += k;
            o->timer_next += k * o->timer_interval;
        } else {
            o->timer_ticks++;
            o->timer_next = 0;
        }
    }
    if (o->timer_next && (!g_timer_wake || o->timer_next < g_timer_wake)) g_timer_wake = o->timer_next;
}

/*
 * Waits, with the lock held, for a change of what `w` waits on (who waits for what, above), on the thread's own
 * condition. A signal sent to the thread ends the wait, and its handler runs -- with the lock let go of -- before this
 * returns. Returns MG_FD_* (mg_fd.h): woken, the time (0: none) ran out, or a handler ran, and whether that one asked for
 * SA_RESTART.
 */
static int io_wait_as(io_waiter *w, u64 ns)
{
    mg_gthread *t = mg_gthread_self();
    i32 handled = t->sig_handled, unrestarted = t->sig_unrestarted;
    bool ok = true;
    if (!t->io_cond_ready) {
        mg_cond_init(&t->io_cond);
        t->io_cond_ready = true;
    }
    w->cond = &t->io_cond;
    w->prev = NULL;
    w->next = g_waiters;
    if (g_waiters) g_waiters->prev = w;
    g_waiters = w;
    t->sig_wait_cond = w->cond;
    /* (A thread of a process that ends meanwhile goes back to none of its code: mg_gwait says how.) */
    mg_atomic_xchg(&t->waiting, 1);
    if (!mg_signals_ready(t)) {
        mg_thread_wait_say("the app's wait for descriptors (poll, epoll, a socket's read)");
        if (ns) ok = mg_cond_wait_ns(w->cond, &g_io_lock, ns);
        else mg_cond_wait(w->cond, &g_io_lock);
    }
    mg_atomic_xchg(&t->waiting, 0);
    t->sig_wait_cond = NULL;
    if (w->prev) w->prev->next = w->next;
    else g_waiters = w->next;
    if (w->next) w->next->prev = w->prev;
    if (mg_signals_ready(t)) {
        mg_lock_release(&g_io_lock);
        mg_signals_check();
        mg_lock_acquire(&g_io_lock);
    }
    if (t->sig_unrestarted != unrestarted) return MG_FD_INTERRUPTED;
    if (t->sig_handled != handled) return MG_FD_HANDLER_RAN;
    return ok ? MG_FD_WOKEN : MG_FD_TIMED_OUT;
}

/* io_wait_as for a change of one object (NULL: of anything), as a read or a write of a pipe or an eventfd waits. */
static int io_wait_for(const gobj *o, u64 ns)
{
    io_waiter w;
    w.nwatch = 0;
    w.all = !o;
    w.announced = false;
    if (o) watch_note(&w, o);
    return io_wait_as(&w, ns);
}

void mg_fd_lock(void)
{
    io_init();
    mg_lock_acquire(&g_io_lock);
}
void mg_fd_unlock(void) { mg_lock_release(&g_io_lock); }
void mg_fd_notify_locked(void) { wake_announced(); }
/* A socket's call waits for a change of a socket (bionic/mg_net.c), which its module announces without saying which. */
int mg_fd_wait_locked(u64 timeout_ns)
{
    io_waiter w;
    w.nwatch = 0;
    w.all = false;
    w.announced = true;
    const u64 look = io_announced_look_ns();
    if (!timeout_ns || timeout_ns > look) timeout_ns = look;
    return io_wait_as(&w, timeout_ns);
}

static bool shm_copy(gobj *o, u64 at, void *buf, size_t n, bool write);
static i32 ino_read(gobj *o, void *buf, u32 n);
static i32 signalfd_read(gobj *o, void *buf, u32 n);

/*
 * A read of a file the host refused with an error the layer has no name for (an I/O error to the app), said with the host's
 * own number, the first 10: Play Store's counters read EIO on the BlackBerry Leap (RandomAccessFile.readLong).
 */
static void read_failed(const gobj *o, u32 n, u32 host_error)
{
    static volatile i32 said;
    if (mg_atomic_add(&said, 1) > 10) return;
    mg_warn("file: a read of %u bytes of %s failed: the host's error %u, an I/O error to the app (opened 0x%x)", (unsigned)n,
            o->path ? o->path : "(no path)", (unsigned)host_error, (unsigned)o->flags);
}

static i32 obj_read(gobj *o, void *buf, u32 n, bool positioned, u64 offset)
{
    int err = 0;
    i64 r;
    switch (o->type) {
    case OBJ_FILE:
        r = positioned ? mg_file_pread(o->file, buf, n, offset, &err) : mg_file_read(o->file, buf, n, &err);
        if (r < 0 && err == MG_E_IO) read_failed(o, n, mg_host_last_error());
        if (r < 0) mg_set_errno(mg_errno_of(err));
        else if (r > 0 && g_ino_watches) ino_path(o->path, G_IN_ACCESS, 0, false);
        return (i32)r;
    case OBJ_MEM: {
        u64 at = positioned ? offset : o->pos;
        u32 left = at < o->mem_size ? (u32)(o->mem_size - at) : 0;
        if (n > left) n = left;
        if (!o->shm) {
            memcpy(buf, o->mem + at, n);
        } else if (!shm_copy(o, at, buf, n, false)) {
            mg_set_errno(GE_NOMEM);
            return -1;
        }
        if (!positioned) o->pos += n;
        return (i32)n;
    }
    case OBJ_NULL:
        if (o->path && !strcmp(o->path, "/dev/zero")) {
            memset(buf, 0, n);
            return (i32)n;
        }
        return 0;
    case OBJ_RANDOM:
        mg_random(buf, n);
        return (i32)n;
    case OBJ_PIPE_R:
    case OBJ_FIFO: {
        pipe_buf *p = o->pipe;
        u32 got = 0;
        if (!pipe_reads(o)) break;     /* (a named pipe opened write-only: EBADF) */
        mg_lock_acquire(&g_io_lock);
        while (!p->count) {
            if (!p->writers) {
                mg_lock_release(&g_io_lock);
                return 0;
            }
            if (o->flags & G_O_NONBLOCK) {
                mg_lock_release(&g_io_lock);
                mg_set_errno(GE_AGAIN);
                return -1;
            }
            io_wait_for(o, 0);
        }
        while (got < n && p->count) {
            ((u8 *)buf)[got++] = p->data[p->head];
            p->head = (p->head + 1) % PIPE_CAP;
            p->count--;
        }
        wake_for(o);
        mg_lock_release(&g_io_lock);
        return (i32)got;
    }
    case OBJ_EVENT: {
        u64 v;
        if (n < 8) {
            mg_set_errno(GE_INVAL);
            return -1;
        }
        mg_lock_acquire(&g_io_lock);
        while (!o->counter) {
            if (o->flags & G_O_NONBLOCK) {
                mg_lock_release(&g_io_lock);
                mg_set_errno(GE_AGAIN);
                return -1;
            }
            io_wait_for(o, 0);
        }
        v = o->semaphore ? 1 : o->counter;
        o->counter -= v;
        wake_for(o);
        mg_lock_release(&g_io_lock);
        memcpy(buf, &v, 8);
        return 8;
    }
    case OBJ_TIMER: {
        /* The expirations since the last read, as a u64; none yet: EAGAIN, or a wait until the next. */
        u64 v;
        if (n < 8) {
            mg_set_errno(GE_INVAL);
            return -1;
        }
        mg_lock_acquire(&g_io_lock);
        for (;;) {
            u64 now;
            timer_catch_up(o);
            if (o->timer_ticks) break;
            if (o->flags & G_O_NONBLOCK) {
                mg_lock_release(&g_io_lock);
                mg_set_errno(GE_AGAIN);
                return -1;
            }
            now = mg_time_monotonic_ns();
            io_wait_for(o, o->timer_next ? (o->timer_next > now ? o->timer_next - now : 1) : 0);
        }
        v = o->timer_ticks;
        o->timer_ticks = 0;
        mg_lock_release(&g_io_lock);
        memcpy(buf, &v, 8);
        return 8;
    }
    case OBJ_EXT:
        if (o->ops->read) {
            i32 got = o->ops->read(o->ext, buf, n, (o->flags & G_O_NONBLOCK) != 0);
            mg_atomic_add(&o->io_seq, 1);
            return got;
        }
        break;
    case OBJ_INOTIFY:
        return ino_read(o, buf, n);
    case OBJ_SIGNAL:
        return signalfd_read(o, buf, n);
    default:
        break;
    }
    mg_set_errno(o->type == OBJ_DIRFD ? GE_ISDIR : GE_BADF);
    return -1;
}

static i32 obj_write(gobj *o, const void *buf, u32 n, bool positioned, u64 offset)
{
    int err = 0;
    i64 r;
    switch (o->type) {
    case OBJ_MEM: {
        /* Shared memory only, and inside its size: it grows by ftruncate, as memfd's does, not by writing past its end. */
        u64 at = positioned ? offset : o->pos;
        u32 left;
        if (!o->shm) {
            mg_set_errno(GE_BADF);
            return -1;
        }
        left = at < o->mem_size ? (u32)(o->mem_size - at) : 0;
        if (n > left) n = left;
        if (!shm_copy(o, at, (void *)buf, n, true)) {
            mg_set_errno(GE_NOMEM);
            return -1;
        }
        if (n) o->shm_written = true;
        if (!positioned) o->pos += n;
        return (i32)n;
    }
    case OBJ_FILE:
        r = positioned ? mg_file_pwrite(o->file, buf, n, offset, &err) : mg_file_write(o->file, buf, n, &err);
        if ((r < 0 || (u64)r < n) && db_obj(o) && db_line())
            mg_warn("files: a write of %u bytes to %s came to %ld (errno %d)", (unsigned)n, o->path, (long)r, r < 0 ? mg_errno_of(err) : 0);
        if (r < 0) {
            mg_set_errno(mg_errno_of(err));
        } else if (r > 0 && mg_mem_file_copies()) {
            /* What was written, into the copies of the file that are mapped shared (mg_mem_file_written): where it went. */
            i64 end = positioned ? (i64)offset + r : mg_file_seek(o->file, 0, 1, &err);
            if (end >= r) mg_mem_file_written(o, (u64)(end - r), buf, (size_t)r);
        }
        if (r > 0 && g_ino_watches) ino_path(o->path, G_IN_MODIFY, 0, false);
        return (i32)r;
    case OBJ_NULL:
        return (i32)n;
    case OBJ_RANDOM:
        /* The kernel reads what is written to the pool (copy_from_user): EFAULT from memory the app may not read. */
        if (n && !mg_mmap_readable(buf, n)) {
            mg_set_errno(GE_FAULT);
            return -1;
        }
        return (i32)n;
    case OBJ_LOG: {
        /* A line at a time: what the app prints arrives in pieces. */
        u32 i;
        mg_lock_acquire(&g_io_lock);
        for (i = 0; i < n; i++) {
            char c = ((const char *)buf)[i];
            if (c == '\n' || o->line_len == sizeof(o->line) - 1) {
                o->line[o->line_len] = 0;
                mg_lock_release(&g_io_lock);
                mg_log(o->log_level, "%s", o->line);
                mg_lock_acquire(&g_io_lock);
                o->line_len = 0;
                if (c == '\n') continue;
            }
            o->line[o->line_len++] = c;
        }
        mg_lock_release(&g_io_lock);
        return (i32)n;
    }
    case OBJ_PIPE_W:
    case OBJ_FIFO: {
        pipe_buf *p = o->pipe;
        u32 put = 0;
        if (!pipe_writes(o)) break;    /* (a named pipe opened read-only: EBADF) */
        mg_lock_acquire(&g_io_lock);
        while (put < n) {
            if (!p->readers) {
                mg_lock_release(&g_io_lock);
                mg_set_errno(GE_PIPE);
                return put ? (i32)put : -1;
            }
            if (p->count == PIPE_CAP) {
                if (o->flags & G_O_NONBLOCK) {
                    mg_lock_release(&g_io_lock);
                    if (put) return (i32)put;
                    mg_set_errno(GE_AGAIN);
                    return -1;
                }
                wake_for(o);
                io_wait_for(o, 0);
                continue;
            }
            p->data[(p->head + p->count) % PIPE_CAP] = ((const u8 *)buf)[put++];
            p->count++;
        }
        if (put) p->writes++;
        wake_for(o);
        mg_lock_release(&g_io_lock);
        return (i32)put;
    }
    case OBJ_EVENT: {
        u64 v;
        if (n < 8) {
            mg_set_errno(GE_INVAL);
            return -1;
        }
        memcpy(&v, buf, 8);
        mg_lock_acquire(&g_io_lock);
        o->counter += v;
        o->io_seq++;
        wake_for(o);
        mg_lock_release(&g_io_lock);
        return 8;
    }
    case OBJ_EXT:
        if (o->ops->write) {
            i32 put = o->ops->write(o->ext, buf, n, (o->flags & G_O_NONBLOCK) != 0);
            mg_atomic_add(&o->io_seq, 1);
            return put;
        }
        break;
    default:
        break;
    }
    mg_set_errno(GE_BADF);
    return -1;
}

#define WITH_FD(fd, o, fail)        \
    gobj *o = fd_get(fd);           \
    if (!o) {                       \
        mg_set_errno(fd_lookup_error(fd)); \
        return fail;                \
    }

/* (A count of more than MG_RW_MAX is a short read or write of that many, as on Linux: mg_rw_count.) */
static gssize g_read(int fd, void *buf, size_t n)
{
    i32 r;
    WITH_FD(fd, o, -1)
    r = obj_read(o, buf, mg_rw_count(n), false, 0);
    fd_put(o);
    return r;
}

static gssize g_write(int fd, const void *buf, size_t n)
{
    i32 r;
    WITH_FD(fd, o, -1)
    r = obj_write(o, buf, mg_rw_count(n), false, 0);
    fd_put(o);
    return r;
}

i32 mg_fd_read(int fd, void *buf, u32 n) { return (i32)g_read(fd, buf, n); }
i32 mg_fd_write(int fd, const void *buf, u32 n) { return (i32)g_write(fd, buf, n); }
int mg_fd_close(int fd) { return g_close(fd); }

void mg_fd_set_process(int fd, int ld_scope)
{
    if (fd < 0 || fd >= MAX_FDS || ld_scope < 0 || ld_scope >= 256) return;
    mg_lock_acquire(&g_io_lock);
    if (g_fds[fd]) g_fd_process[fd] = (u8)ld_scope;
    mg_lock_release(&g_io_lock);
}

int mg_fd_close_process(int ld_scope)
{
    int fd, n = 0;
    if (ld_scope <= 0 || ld_scope >= 256) return 0;
    io_init();
    for (fd = 3; fd < MAX_FDS; fd++) {
        bool its, shared = false;
        int other, e;
        mg_lock_acquire(&g_io_lock);
        its = g_fds[fd] && g_fd_process[fd] == (u8)ld_scope;
        for (other = 0; its && !shared && other < MAX_FDS; other++)
            shared = other != fd && g_fds[other] == g_fds[fd] && g_fd_process[other] != (u8)ld_scope;
        mg_lock_release(&g_io_lock);
        if (!its || shared) continue;
        /*
         * A socket no live process holds a descriptor of is shut, as the last close of it is on Linux: its peer hears the end.
         * The number itself stays taken: whose a descriptor is goes by the thread that made it, and the browser's own code
         * runs on the renderer's threads here (the binder's calls back are made on the caller's thread), so a descriptor of
         * the browser's may be counted the renderer's; closed, the browser's own close of it later failed (EBADF), and
         * Chromium's ScopedFD ends the app on that. Left open, it costs a slot of the table.
         */
        e = *mg_errno_ptr();
        if (mg_net_shutdown_fd(fd) == 0) n++;
        mg_set_errno(e);
    }
    return n;
}

char *mg_fd_file_path(int fd, u32 *ino)
{
    gobj *o = fd_get(fd);
    char *path = NULL;
    if (!o) return NULL;
    if (o->type == OBJ_FILE && o->path) {
        path = mg_strdup(o->path);
        if (ino) *ino = o->ino;
    }
    fd_put(o);
    return path;
}

i32 mg_fd_pread(int fd, void *buf, u32 n, u64 offset)
{
    i32 r;
    WITH_FD(fd, o, -1)
    r = obj_read(o, buf, n, true, offset);
    fd_put(o);
    return r;
}

void *mg_fd_hold(int fd)
{
    /* A file of the host's, or shared memory: a mapping of anything else (a pipe, a made-up file) has nothing to be written back to. */
    gobj *o = fd_get(fd);
    if (o && o->type != OBJ_FILE && !(o->type == OBJ_MEM && o->shm)) {
        fd_put(o);
        o = NULL;
    }
    return o;
}
/* A count alone, without the lock: `held` is held already, so it cannot go meanwhile, and the write-back asks under the
   mappings' lock, under which the descriptors' lock is not to be taken (io_lock_wanted). */
void *mg_fd_held_ref(void *held)
{
    gobj *o = (gobj *)held;
    if (!o) return NULL;
    mg_atomic_add(&o->refs, 1);
    return o;
}
/* (A shared mapping's own pages, which a write-back copies and writes with the mappings' lock let go: the file is written, and
   the other mappings of it are given the bytes by the one writing back, mg_libc_mem.c.) */
i32 mg_fd_held_pwrite(void *held, const void *buf, u32 n, u64 offset)
{
    gobj *o = (gobj *)held;
    int err = 0;
    i64 r;
    if (!o) return -1;
    if (o->type != OBJ_FILE) return obj_write(o, buf, n, true, offset);
    r = mg_file_pwrite(o->file, buf, n, offset, &err);
    if (r < 0) mg_set_errno(mg_errno_of(err));
    return (i32)r;
}
i32 mg_fd_held_pread(void *held, void *buf, u32 n, u64 offset)
{
    gobj *o = (gobj *)held;
    int err = 0;
    i64 r;
    if (!o) return -1;
    if (o->type != OBJ_FILE) return obj_read(o, buf, n, true, offset);
    r = mg_file_pread(o->file, buf, n, offset, &err);
    if (r < 0) mg_set_errno(mg_errno_of(err));
    return (i32)r;
}
bool mg_fd_held_same(const void *a, const void *b)
{
    const gobj *x = (const gobj *)a, *y = (const gobj *)b;
    return x == y || (x && y && x->type == OBJ_FILE && y->type == OBJ_FILE && x->ino == y->ino && x->path && y->path && !strcmp(x->path, y->path));
}
void mg_fd_let_go(void *held)
{
    if (held) fd_put((gobj *)held);
}
void *mg_fd_ref(int fd)
{
    gobj *o = fd_get(fd);
    if (!o) mg_set_errno(GE_BADF);
    return o;
}
int mg_fd_install(void *ref, bool cloexec)
{
    int fd;
    if (!ref) {
        mg_set_errno(GE_BADF);
        return -1;
    }
    io_init();
    mg_lock_acquire(&g_io_lock);
    fd = fd_alloc_locked((gobj *)ref, 0);
    if (fd >= 0) g_cloexec[fd] = cloexec;
    mg_lock_release(&g_io_lock);
    if (fd < 0) mg_set_errno(GE_MFILE);
    return fd;
}
/* Data went through a held socket (send, recv, accept, and their kin in mg_net.c): epoll_check's EPOLLET reports it anew. Not
   for the calls that move none (getsockopt, setsockopt, names): an app that made one for each report would be told again
   and again. */
void mg_fd_moved(void *held)
{
    if (held && ((gobj *)held)->type == OBJ_EXT) mg_atomic_add(&((gobj *)held)->io_seq, 1);
}

/* (An off_t is a long: 32 bits in 32-bit Android, where pread's is taken as unsigned, as it always was here.) */
static gssize g_pread(int fd, void *buf, size_t n, goff offset) { return mg_fd_pread(fd, buf, mg_rw_count(n), (u64)(gulong)offset); }
static gssize g_pread64(int fd, void *buf, size_t n, i64 offset) { return mg_fd_pread(fd, buf, mg_rw_count(n), (u64)offset); }

static gssize g_pwrite64(int fd, const void *buf, size_t n, i64 offset)
{
    i32 r;
    WITH_FD(fd, o, -1)
    r = obj_write(o, buf, mg_rw_count(n), true, (u64)offset);
    fd_put(o);
    return r;
}
static gssize g_pwrite(int fd, const void *buf, size_t n, goff offset) { return g_pwrite64(fd, buf, n, (i64)(gulong)offset); }

typedef struct g_iovec {
    void *base;
    size_t len;
} g_iovec;

static gssize g_readv(int fd, const g_iovec *iov, int count)
{
    gssize total = 0;
    int i;
    for (i = 0; i < count; i++) {
        gssize r = g_read(fd, iov[i].base, iov[i].len);
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].len) break;
    }
    return total;
}

static gssize g_writev(int fd, const g_iovec *iov, int count)
{
    gssize total = 0;
    int i;
    for (i = 0; i < count; i++) {
        gssize r = g_write(fd, iov[i].base, iov[i].len);
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].len) break;
    }
    return total;
}

/* preadv and pwritev, and their 64-bit names: readv and writev at an offset, which they leave the file's position as it was. */
static gssize g_preadv64(int fd, const g_iovec *iov, int count, i64 offset)
{
    gssize total = 0;
    int i;
    for (i = 0; i < count; i++) {
        gssize r = mg_fd_pread(fd, iov[i].base, mg_rw_count(iov[i].len), (u64)(offset + total));
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].len) break;
    }
    return total;
}
static gssize g_pwritev64(int fd, const g_iovec *iov, int count, i64 offset)
{
    gssize total = 0;
    int i;
    for (i = 0; i < count; i++) {
        gssize r = g_pwrite64(fd, iov[i].base, iov[i].len, offset + total);
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].len) break;
    }
    return total;
}
static gssize g_preadv(int fd, const g_iovec *iov, int count, goff offset) { return g_preadv64(fd, iov, count, (i64)(gulong)offset); }
static gssize g_pwritev(int fd, const g_iovec *iov, int count, goff offset) { return g_pwritev64(fd, iov, count, (i64)(gulong)offset); }

/*
 * vmsplice: the memory given goes into the pipe, or, from a pipe's reading end, what the pipe has comes into it. Linux
 * moves the pages themselves where it can; a copy is the same to a caller that does not write to them after (with
 * SPLICE_F_GIFT it promises not to). Anything but a pipe is EBADF, as Linux's. VLC's libvlc.so imports it (issue #28).
 */
static gssize g_vmsplice(int fd, const g_iovec *iov, gulong count, unsigned flags)
{
    int type, access;
    (void)flags;
    {
        WITH_FD(fd, o, -1)
        type = o->type;
        access = o->flags;
        fd_put(o);
    }
    if (type == OBJ_PIPE_W) return g_writev(fd, iov, (int)count);
    if (type == OBJ_PIPE_R) return g_readv(fd, iov, (int)count);
    /* (A named pipe's end: into the pipe where it may write, as Linux's vmsplice takes one opened O_RDWR.) */
    if (type == OBJ_FIFO) return (access & G_O_ACCMODE) ? g_writev(fd, iov, (int)count) : g_readv(fd, iov, (int)count);
    mg_set_errno(GE_BADF);
    return -1;
}

i64 mg_fd_seek(int fd, i64 offset, int whence)
{
    i64 r = -1;
    int err = 0;
    WITH_FD(fd, o, -1)
    if (o->type == OBJ_FILE) {
        r = mg_file_seek(o->file, offset, whence, &err);
        if (r < 0) mg_set_errno(mg_errno_of(err));
    } else if (o->type == OBJ_MEM) {
        i64 at = whence == 0 ? offset : whence == 1 ? (i64)o->pos + offset : (i64)o->mem_size + offset;
        if (at < 0) mg_set_errno(GE_INVAL);
        else {
            o->pos = (u64)at;
            r = at;
        }
    } else if (o->type == OBJ_NULL || o->type == OBJ_RANDOM) {
        r = 0;
    } else if (o->type == OBJ_DIRFD) {
        /* A directory's: where getdents64 goes on from, the start again (Go's rewinddir) or a d_off it gave. */
        if (whence == 0 && offset >= 0) {
            o->pos = (u64)offset;
            r = offset;
        } else if (whence == 1 && offset == 0) {
            r = (i64)o->pos;
        } else {
            mg_set_errno(GE_INVAL);
        }
    } else {
        mg_set_errno(GE_SPIPE);
    }
    fd_put(o);
    return r;
}

static goff g_lseek(int fd, goff offset, int whence)
{
    i64 r = mg_fd_seek(fd, offset, whence);
    /* A position past a 32-bit off_t (32-bit Android's) is EOVERFLOW, as there: lseek64 says it. */
    if (sizeof(goff) < sizeof(i64) && r > 0x7FFFFFFF) {
        mg_set_errno(GE_OVERFLOW);
        return -1;
    }
    return (goff)r;
}
static i64 g_lseek64(int fd, i64 offset, int whence) { return mg_fd_seek(fd, offset, whence); }

/*
 * `n` bytes of a section from `at`, copied into `buf` or out of it (write), or zeroed (write, `buf` NULL): through a view
 * of just those pages, made for the copy and unmapped after it. False when no view could be made.
 */
static bool section_copy(mg_section *s, u64 at, void *buf, size_t n, bool write)
{
    u64 page = at & ~(u64)(MG_PAGE - 1);
    size_t delta = (size_t)(at - page);
    void *base = NULL;
    u8 *v;
    if (!n) return true;
    v = (u8 *)mg_section_map(s, page, delta + n, write, &base);
    if (!v) return false;
    if (!write) memcpy(buf, v + delta, n);
    else if (buf) memcpy(v + delta, buf, n);
    else memset(v + delta, 0, n);
    mg_section_unmap(base, (size_t)(v - (u8 *)base) + delta + n);
    return true;
}

/*
 * The section of shared memory, made now where it is not yet (see the struct), for its size so far: false, errno ENOMEM,
 * where it cannot be. Two threads making it at once keep the first one's.
 */
static bool shm_section(gobj *o)
{
    mg_section *s;
    size_t capacity = MG_ALIGN_UP(o->mem_size, MG_PAGE);
    if (o->section) return true;
    if (!capacity || !(s = mg_section_create(capacity))) {
        mg_set_errno(GE_NOMEM);
        return false;
    }
    if (mg_atomic_cas_ptr((void *volatile *)(void *)&o->section, NULL, s) != NULL) {
        mg_section_close(s);
        return true;
    }
    o->capacity = capacity;
    return true;
}

/* Shared memory's bytes for read and write (see the struct). */
static bool shm_copy(gobj *o, u64 at, void *buf, size_t n, bool write)
{
    if (!n) return true;
    /* (No section yet: all of it is zero -- read as zero, zeroed already; written, the section made first.) */
    if (!o->section && !write) {
        memset(buf, 0, n);
        return true;
    }
    if (!o->section && !buf) return true;
    return shm_section(o) && section_copy(o->section, at, buf, n, write);
}

/*
 * Shared memory's new size: the bytes past the old end are zero. Within what its section holds that is only a number;
 * beyond it a new section is made and what there was copied in, both mapped for the copy only. Views the app mapped
 * before keep the old pages, which is where Linux too leaves a mapping of a region that grows past it (nothing here maps
 * a region before sizing it).
 */
static bool shm_resize(gobj *o, size_t size)
{
    mg_section *s;
    size_t capacity = MG_ALIGN_UP(size, MG_PAGE);
    if (size <= o->capacity && o->section) {
        size_t lo = size < o->mem_size ? size : o->mem_size, hi = size < o->mem_size ? o->mem_size : size;
        if (!section_copy(o->section, lo, NULL, hi - lo, true)) {
            mg_set_errno(GE_NOMEM);
            return false;
        }
        o->mem_size = size;
        return true;
    }
    if (!size) {
        o->mem_size = 0;
        return true;
    }
    /* (No section yet and nothing written: a new size alone, all of it zero still. The section is made when needed.) */
    if (!o->section && !o->shm_written) {
        o->mem_size = size;
        return true;
    }
    s = mg_section_create(capacity);
    if (!s) {
        mg_set_errno(GE_NOMEM);
        return false;
    }
    if (o->section && o->mem_size) {
        size_t keep = o->mem_size < size ? o->mem_size : size;
        void *base = NULL;
        u8 *from = (u8 *)mg_section_map(o->section, 0, keep, false, &base);
        bool copied = from && section_copy(s, 0, from, keep, true);
        if (from) mg_section_unmap(base, (size_t)(from - (u8 *)base) + keep);
        if (!copied) {
            mg_section_close(s);
            mg_set_errno(GE_NOMEM);
            return false;
        }
    }
    if (o->section) mg_section_close(o->section);
    free(o->mem);
    o->mem = NULL;
    o->section = s;
    o->capacity = capacity;
    o->mem_size = size;
    return true;
}

/*
 * The bytes of a regular file of `st` that a view of [offset, offset + len) maps: `len`, or what the file has from `offset`
 * where `len` goes past its end within its last page, the view holding that page whole, zero past the end, as Linux's
 * mapping does. ART's MemMap asks for whole pages, and a file ends where it ends: dex2oat's class loader context maps
 * megler-framework.dex (7.7 MB) so, and it was a copy for that alone (Spotify's compile under qemu, 0.1.0.953). 0 where the
 * range goes further.
 */
static size_t view_bytes(const mg_stat *st, u64 offset, size_t len)
{
    if (offset >= st->size || offset + len > MG_ALIGN_UP(st->size, (u64)MG_PAGE)) return 0;
    return offset + len > st->size ? (size_t)(st->size - offset) : len;
}

/*
 * A view of a descriptor's shared memory for mmap(MAP_SHARED) (bionic/mg_libc_mem.c): the same pages as every other
 * mapping of it, writable when the region still allows writing. NULL, with errno, when the descriptor is no shared memory
 * (ENODEV: the caller makes a private copy as before) or the range is past its end.
 */
void *mg_fd_file_map(int fd, u64 offset, size_t len, void **base, size_t *mapped)
{
    void *p = NULL;
    mg_stat st;
    size_t n = 0;
    WITH_FD(fd, o, NULL)
    if (o->type != OBJ_FILE || (o->flags & G_O_ACCMODE) != 0 || !mg_file_stat(o->file, &st) || !(n = view_bytes(&st, offset, len))) {
        mg_set_errno(GE_NODEV);
    } else {
        p = mg_file_map(o->file, offset, n, base, mapped);
        if (!p) mg_set_errno(GE_NODEV);
    }
    fd_put(o);
    return p;
}

void *mg_fd_file_map_cow(int fd, u64 offset, size_t len, void **base, size_t *mapped)
{
    void *p = NULL;
    mg_stat st;
    size_t n = 0;
    WITH_FD(fd, o, NULL)
    if (o->type != OBJ_FILE || (o->flags & G_O_ACCMODE) == 1 || !mg_file_stat(o->file, &st) || !(n = view_bytes(&st, offset, len))) {
        mg_set_errno(GE_NODEV);
    } else {
        p = mg_file_map_cow(o->file, offset, n, base, mapped);
        if (!p) mg_set_errno(GE_NODEV);
    }
    fd_put(o);
    return p;
}

/* (To the file's end where the length goes past it within its last page, view_bytes: the DEX dex2oat copied into the vdex.) */
void *mg_fd_file_map_shared(int fd, u64 offset, size_t len, void **base, size_t *mapped)
{
    void *p = NULL;
    mg_stat st;
    size_t n = 0;
    WITH_FD(fd, o, NULL)
    if (o->type != OBJ_FILE || (o->flags & G_O_ACCMODE) != 2 || !mg_file_stat(o->file, &st) || !(n = view_bytes(&st, offset, len))) {
        mg_set_errno(GE_NODEV);
    } else {
        p = mg_file_map_shared(o->file, offset, n, base, mapped);
        if (!p) mg_set_errno(GE_NODEV);
    }
    fd_put(o);
    return p;
}

/*
 * The same view for a private read-only mapping, of a file of the host's own alone (mg_fs_mount_host_file): nobody here
 * writes such a file, so the view shows what a copy made now would hold for as long as it is mapped. NULL for any other
 * descriptor, with errno as it was: the caller makes its copy.
 */
void *mg_fd_host_file_map(int fd, u64 offset, size_t len, void **base, size_t *mapped)
{
    void *p = NULL;
    mg_stat st;
    const mount *m;
    WITH_FD(fd, o, NULL)
    if (o->type == OBJ_FILE && (o->flags & G_O_ACCMODE) == 0 && o->path && (m = mount_longest(o->path)) != NULL && m->host_file &&
        !o->path[m->glen] && mg_file_stat(o->file, &st) && offset + len <= st.size)
        p = mg_file_map(o->file, offset, len, base, mapped);
    fd_put(o);
    return p;
}

void *mg_fd_shm_map(int fd, u64 offset, size_t len, bool code, bool *writable, void **base, size_t *mapped)
{
    void *p = NULL;
    WITH_FD(fd, o, NULL)
    if (o->type != OBJ_MEM || !o->shm) {
        mg_set_errno(GE_NODEV);
    } else if (!o->mem_size || offset + len > MG_ALIGN_UP(o->mem_size, MG_PAGE) || (offset & (MG_PAGE - 1))) {
        mg_set_errno(GE_INVAL);
    } else if (!shm_section(o)) {
        /* (errno ENOMEM: the section could not be made.) */
    } else {
        *writable = (o->shm_prot & 2) != 0;
        p = code ? mg_section_map_code(o->section, offset, MG_ALIGN_UP(len, MG_PAGE), base) : NULL;
        if (p) *writable = false;
        else p = mg_section_map(o->section, offset, MG_ALIGN_UP(len, MG_PAGE), *writable, base);
        if (p && *writable) o->shm_written = true;
        if (!p) mg_set_errno(GE_NOMEM);
        else *mapped = MG_ALIGN_UP(len, MG_PAGE) + (size_t)((u8 *)p - (u8 *)*base);
    }
    fd_put(o);
    return p;
}

static int g_ftruncate64(int fd, i64 size)
{
    int err = 0, r = -1;
    WITH_FD(fd, o, -1)
    if (o->type == OBJ_MEM && o->shm) {
        /* Shared memory: a new size, the bytes past the old end zero. */
        if (size < 0 || size > 0x40000000) mg_set_errno(GE_INVAL);
        else if (shm_resize(o, (size_t)size)) r = 0;
        fd_put(o);
        return r;
    }
    if (o->type != OBJ_FILE) {
        mg_set_errno(GE_INVAL);
    } else if (!mg_file_truncate(o->file, (u64)size, &err)) {
        if (db_obj(o) && db_line())
            mg_warn("files: %s could not be cut or grown to %lld bytes (errno %d)", o->path, (long long)size, mg_errno_of(err));
        mg_set_errno(mg_errno_of(err));
    } else {
        r = 0;
    }
    if (!r && g_ino_watches) ino_path(o->path, G_IN_MODIFY, 0, false);
    fd_put(o);
    return r;
}
static int g_ftruncate(int fd, goff size) { return g_ftruncate64(fd, size); }

/* posix_fadvise: advice, taken and not acted on; the descriptor must be one. Returns the error, as POSIX has it. */
static int g_posix_fadvise64(int fd, i64 offset, i64 len, int advice)
{
    gobj *o = fd_get(fd);
    (void)offset;
    (void)len;
    if (!o) return GE_BADF;
    fd_put(o);
    return advice < 0 || advice > 5 ? GE_INVAL : 0;
}
static int g_posix_fadvise(int fd, goff offset, goff len, int advice) { return g_posix_fadvise64(fd, offset, len, advice); }

static int g_fsync(int fd)
{
    WITH_FD(fd, o, -1)
    /* (The answer is 0 as it always was here; a database's flush that the disk refused is said. Not a descriptor's that
       only reads, which Windows does not flush.) */
    if (o->type == OBJ_FILE && !mg_file_sync(o->file) && (o->flags & 3) && db_obj(o) && db_line())
        mg_warn("files: %s could not be flushed to the disk (fsync, which answers 0 all the same)", o->path);
    fd_put(o);
    return 0;
}

/* ------------------------------------------------------------------- stat */

/*
 * bionic's struct stat (and stat64, the same), as each ABI lays it out: the kernel's stat64 on 32-bit ARM and on x86 (whose
 * 64-bit fields are 4-byte aligned, as the compiler aligns them for the core too), the generic one on arm64, x86_64's own.
 * (The 64-bit ABIs' longs are written i64 and u64 here: the same in their builds, and the same layout in MSVC's x64 one,
 * whose long is 32 bits.)
 */
#if MG_ARCH_X86_64
typedef struct g_stat {
    u64 st_dev, st_ino;
    u64 st_nlink;
    u32 st_mode, st_uid, st_gid, pad0;
    u64 st_rdev;
    i64 st_size;
    i64 st_blksize, st_blocks;
    i64 at_sec, at_nsec, mt_sec, mt_nsec, ct_sec, ct_nsec;
    i64 unused[3];
} g_stat;
#elif MG_ARCH_ARM64
typedef struct g_stat {
    u64 st_dev, st_ino;
    u32 st_mode, st_nlink, st_uid, st_gid;
    u64 st_rdev;
    u64 pad1;
    i64 st_size;
    i32 st_blksize, pad2;
    i64 st_blocks;
    i64 at_sec, at_nsec, mt_sec, mt_nsec, ct_sec, ct_nsec;
    u32 unused4, unused5;
} g_stat;
#else
typedef struct g_stat {
    u64 st_dev;
    u8 pad0[4];
    u32 st_ino32;
    u32 st_mode, st_nlink, st_uid, st_gid;
    u64 st_rdev;
    u8 pad3[4];
    i64 st_size;
    u32 st_blksize;
    u64 st_blocks;
    gtime at_sec;
    glong at_nsec;
    gtime mt_sec;
    glong mt_nsec;
    gtime ct_sec;
    glong ct_nsec;
    u64 st_ino;
} g_stat;
#endif

#define G_S_IFREG 0100000u
#define G_S_IFLNK 0120000u
#define G_S_IFDIR 0040000u
#define G_S_IFCHR 0020000u
#define G_S_IFIFO 0010000u

static u32 path_hash(const char *s)
{
    u32 h = 2166136261u;
    for (; s && *s; s++) h = (h ^ (u8)*s) * 16777619u;
    return h ? h : 1;
}

/*
 * A file's inode number (st_ino), which with the device's is what a program knows an open file by. SQLite keeps what it
 * holds of an open file -- its locks, the index of its write-ahead log and the mapping of that -- under the two numbers,
 * once for all the connections of the process (os_unix.c's unixInodeInfo). The number is the hash of the file's path on
 * the host, so that one file under the two names of a folder mounted twice (/data/data/<package> and
 * /data/user/0/<package>) is one file, until a file open at the path is unlinked, renamed away or replaced by a rename:
 * the open file keeps its number, as an inode's stays with its file, and what is at the path next has another. Telegram
 * made its database again at its path while a connection to the old one was still open (the close had failed on an
 * unfinalized statement, after "database disk image is malformed"): by the path's hash alone SQLite took the new file
 * for the old one, with the old write-ahead log's index, and from then on every statement failed with "no such table".
 *
 * `g_inos`: the paths, by their hash, whose number is not that hash, few at a time; one is dropped once no open file has
 * its number or the hash (inos_swept, when the list grows). All of it under g_io_lock. A file held only by a mapping,
 * with no descriptor left, is not seen here: its path may get its number again, as every path did before.
 */
typedef struct ino_named {
    u32 key, ino;
} ino_named;
#define INOS_MAX 64
static ino_named g_inos[INOS_MAX];
static volatile i32 g_ninos;
static u32 g_inos_made;

static ino_named *inos_find(u32 key)
{
    i32 i;
    for (i = 0; i < g_ninos; i++) {
        if (g_inos[i].key == key) return &g_inos[i];
    }
    return NULL;
}

static u32 ino_of_key(u32 key)
{
    ino_named *e = g_ninos ? inos_find(key) : NULL;
    return e ? e->ino : key;
}

/* How many descriptors' files have the number. */
static int ino_open(u32 ino)
{
    int i, n = 0;
    for (i = 0; i < MAX_FDS; i++) {
        if (g_fds[i] && g_fds[i]->type == OBJ_FILE && g_fds[i]->ino == ino) n++;
    }
    return n;
}

static void inos_swept(void)
{
    i32 i, kept = 0;
    for (i = 0; i < g_ninos; i++) {
        if (ino_open(g_inos[i].ino) || ino_open(g_inos[i].key)) g_inos[kept++] = g_inos[i];
    }
    g_ninos = kept;
}

/* A number that no open file has, for the path with the hash `key`. */
static u32 ino_fresh(u32 key)
{
    u32 ino;
    do ino = key ^ (++g_inos_made * 2654435761u); while (!ino || ino == key || ino_open(ino));
    return ino;
}

/* The path with the hash `key` has the number `ino` from now on. */
static void inos_set(u32 key, u32 ino)
{
    ino_named *e = inos_find(key);
    if (!e) {
        if (g_ninos >= 16) inos_swept();
        e = &g_inos[g_ninos < INOS_MAX ? g_ninos++ : (i32)(++g_inos_made % INOS_MAX)];
        e->key = key;
    }
    e->ino = ino;
}

static u32 file_ino(const char *host_path)
{
    u32 key = path_hash(host_path), ino = key;
    if (g_ninos) {
        mg_lock_acquire(&g_io_lock);
        ino = ino_of_key(key);
        mg_lock_release(&g_io_lock);
    }
    return ino;
}

/*
 * The name at the host path `h` is gone (unlink; `g`, the guest's name of it): a file still open there keeps its number,
 * and the path has a new one. A database's is said: not its write-ahead log's or the index of that, which SQLite unlinks
 * with their descriptors open whenever the last connection closes.
 */
static void file_unlinked(const char *h, const char *g)
{
    u32 key = path_hash(h);
    int open;
    exec_set(h, false);
    mg_lock_acquire(&g_io_lock);
    open = ino_open(ino_of_key(key));
    if (open) inos_set(key, ino_fresh(key));
    mg_lock_release(&g_io_lock);
    if (open && db_file(g) == 1 && db_line()) mg_warn("files: the database %s was unlinked while %d descriptor(s) of it are open", g, open);
}

/*
 * The host path `a` was renamed to `b`. An open file that was at `a` is at `b` now, with its number, and `a` has a new
 * one; a file that was at `b` and is still open is at no path any more, and `b` has another number than its.
 */
static void file_renamed(const char *a, const char *b, const char *ga, const char *gb)
{
    u32 ka = path_hash(a), kb = path_hash(b), ia;
    int moved, replaced = 0;
    if (ka == kb) return;
    mg_lock_acquire(&g_io_lock);
    ia = ino_of_key(ka);
    moved = ino_open(ia);
    if (moved) {
        inos_set(kb, ia);
        inos_set(ka, ino_fresh(ka));
    } else if ((replaced = ino_open(ino_of_key(kb))) != 0) {
        inos_set(kb, ino_fresh(kb));
    }
    mg_lock_release(&g_io_lock);
    /* (Said of a database, as its unlinking is: `ga` and `gb` are the guest's names of the two.) */
    if (moved && db_file(ga) == 1 && db_line()) mg_warn("files: the database %s was renamed to %s while %d descriptor(s) of it are open", ga, gb, moved);
    if (replaced && db_file(gb) == 1 && db_line())
        mg_warn("files: the database %s was replaced by a rename of %s while %d descriptor(s) of it are open", gb, ga, replaced);
}

static void fill_stat(g_stat *out, const mg_stat *st, u32 ino, bool exec, const char *gpath)
{
    fs_own own = fs_owner_of(gpath);
    memset(out, 0, sizeof(*out));
    out->st_dev = 0x801;
    out->st_ino = ino;
#if !MG_GUEST_LP64
    out->st_ino32 = (u32)out->st_ino;              /* (the kernel's stat64 has it twice) */
#endif
    /*
     * The owner and the mode by where the file is (fs_owner_of, "the Android filesystem's owners" above). The system image
     * and the installed APK read as root:root / system:system, world-readable and read-only to the app, whatever the host's
     * own attribute; the app's own files keep the host's writability (a file made read-only by chmod -- its write bits taken
     * away, mg_path_set_writable -- says so) and the owner's execute bit (exec_bit).
     */
    switch (own) {
    case FS_OWN_SYSTEM:
        out->st_uid = out->st_gid = AID_ROOT;
        out->st_mode = st->is_dir ? (G_S_IFDIR | 0755) : (G_S_IFREG | 0644 | (exec ? 0111 : 0));
        break;
    case FS_OWN_APK:
        out->st_uid = out->st_gid = AID_SYSTEM;
        out->st_mode = st->is_dir ? (G_S_IFDIR | 0755) : (G_S_IFREG | 0644 | (exec ? 0111 : 0));
        break;
    case FS_OWN_ROOT:
        out->st_uid = out->st_gid = AID_ROOT;
        out->st_mode = st->is_dir ? (G_S_IFDIR | 0755) : (G_S_IFREG | (st->read_only ? 0444 : 0644) | (exec ? 0111 : 0));
        break;
    case FS_OWN_SDCARD:
        out->st_uid = AID_APP;
        out->st_gid = AID_SDCARD_RW;
        out->st_mode = st->is_dir ? (G_S_IFDIR | 0771) : (G_S_IFREG | (st->read_only ? 0440 : 0660) | (exec ? 0110 : 0));
        break;
    default:                                       /* FS_OWN_APP */
        out->st_uid = out->st_gid = AID_APP;
        out->st_mode = st->is_dir ? (G_S_IFDIR | 0771) : (G_S_IFREG | (st->read_only ? 0440 : 0660) | (exec ? 0110 : 0));
        break;
    }
    out->st_nlink = 1;
    out->st_size = (i64)st->size;
    out->st_blksize = 4096;
    out->st_blocks = (st->size + 511) / 512;
    out->at_sec = (gtime)(st->atime_ns / 1000000000ll);
    out->at_nsec = (glong)(st->atime_ns % 1000000000ll);
    out->mt_sec = (gtime)(st->mtime_ns / 1000000000ll);
    out->mt_nsec = (glong)(st->mtime_ns % 1000000000ll);
    out->ct_sec = (gtime)(st->ctime_ns / 1000000000ll);
    out->ct_nsec = (glong)(st->ctime_ns % 1000000000ll);
}

static void fill_special(g_stat *out, u32 mode, u64 size, const char *gpath)
{
    mg_stat st;
    memset(&st, 0, sizeof(st));
    st.size = size;
    st.mtime_ns = st.atime_ns = st.ctime_ns = (i64)mg_time_realtime_ns();
    fill_stat(out, &st, path_hash(gpath), false, gpath);
    out->st_mode = mode;
}

/* What a named pipe's node is, over what fill_stat said of its file: a FIFO with no size, 0600 as mkfifo makes one under an
   app's umask (077), or 0400 made read-only by chmod. Its inode number and times stay its file's. */
static void fill_fifo(g_stat *out, bool read_only)
{
    out->st_mode = G_S_IFIFO | (read_only ? 0400 : 0600);
    out->st_size = 0;
    out->st_blocks = 0;
}

/*
 * ashmem's character device, misc 10:58 here: /dev/ashmem, and every region of shared memory, which is what
 * ASharedMemory_create gives on Android. libcutils' ashmem code (Chromium has a copy) takes a descriptor for a region only
 * when its device number is /dev/ashmem's.
 */
#define G_ASHMEM_RDEV ((10u << 8) | 58u)
static void fill_ashmem(g_stat *out, u64 size, const char *gpath)
{
    fill_special(out, G_S_IFCHR | 0600, size, gpath);
    out->st_rdev = G_ASHMEM_RDEV;
}

static int g_fstat(int fd, g_stat *out);
static int fd_link_number(const char *path);

static int g_stat_path_do(const char *path, g_stat *out);

/*
 * With the flag stat-times: a stat that took 2 ms or more is said (the first 60), and every 10 s how many there were and
 * the time they took in all, the slowest's path. On the BlackBerry Leap a stat the host answers in 0.6 ms took 4 to 50 ms
 * and more, every thread of Play Store's at one priority (mg_thread_set_priority in mg_host_posix.c).
 */
static int g_stat_path(const char *path, g_stat *out)
{
    static volatile i32 timed = -1, slow_said, calls, us_sum, sums_said;
    static volatile u32 from_ms;
    static char top[160];
    static volatile u32 top_us;
    u64 t0, us;
    u32 now;
    int r;
    if (timed < 0) {
        if (!megler_data_dir()[0]) return g_stat_path_do(path, out);
        timed = mg_flag("stat-times") ? 1 : 0;
    }
    if (!timed) return g_stat_path_do(path, out);
    t0 = mg_time_monotonic_ns();
    r = g_stat_path_do(path, out);
    us = (mg_time_monotonic_ns() - t0) / 1000ull;
    now = (u32)(t0 / 1000000ull);
    if (us >= 2000 && mg_atomic_add(&slow_said, 1) < 60) mg_info("stat: %s took %u us (%d)", path ? path : "(null)", (unsigned)us, r);
    mg_atomic_add(&calls, 1);
    mg_atomic_add(&us_sum, (i32)us);
    if (us > top_us) { top_us = (u32)us; mg_strlcpy(top, path ? path : "", sizeof(top)); }
    if (!from_ms) from_ms = now;
    if (now - from_ms >= 10000) {
        from_ms = now;
        if (mg_atomic_add(&sums_said, 1) < 30)
            mg_info("stat: %d calls in 10 s, %d ms in all; the slowest %u us, %s", (int)calls, (int)(us_sum / 1000), (unsigned)top_us, top);
        calls = 0;
        us_sum = 0;
        top_us = 0;
    }
    return r;
}

static int g_stat_path_do(const char *path, g_stat *out)
{
    char *g, *h;
    mg_stat st;
    int err = 0, mf;
    size_t n = 0;
    char *text;
    if (!path || !*path) {
        mg_set_errno(GE_NOENT);
        return -1;
    }
    stat_counted(path);
    /* A descriptor's link in /proc/self/fd, followed: what the descriptor is (fstat), as Linux follows it. */
    if (!strncmp(path, "/proc/", 6) && strstr(path, "/fd/")) {
        int fd = fd_link_number(path);
        if (fd >= 0) return g_fstat(fd, out);
    }
    g = normalize(path);
    /* /proc/self/map_files: the directory; its links are not followed for an app (EPERM, map_files_what). */
    if ((mf = map_files_what(g, NULL)) >= 0) {
        free(g);
        if (mf == 1) {
            fill_special(out, G_S_IFDIR | 0500, 0, MAP_FILES);
            return 0;
        }
        mg_set_errno(mf == 2 ? GE_PERM : GE_NOENT);
        return -1;
    }
    if (!strncmp(g, "/dev/", 5) && (!strcmp(g, "/dev/null") || !strcmp(g, "/dev/zero") || !strcmp(g, "/dev/urandom") || !strcmp(g, "/dev/random"))) {
        fill_special(out, G_S_IFCHR | 0666, 0, g);
        free(g);
        return 0;
    }
    if (!strcmp(g, "/dev/ashmem")) {
        fill_ashmem(out, 0, g);
        free(g);
        return 0;
    }
    text = is_synthetic(g) ? synthetic(g, &n) : NULL;
    if (text) {
        free(text);
        fill_special(out, G_S_IFREG | synthetic_mode(g), n, g);
        free(g);
        return 0;
    }
    h = host_of_normal(g);
    if (!h || !mg_path_stat(h, &st, &err)) {
        /* A directory that is only the way to a mount ("/data", "/storage/emulated") exists too. */
        if (leads_to_mount(g)) {
            fill_special(out, G_S_IFDIR | 0771, 4096, g);
            free(h);
            free(g);
            return 0;
        }
        mg_set_errno(h ? mg_errno_of(err) : GE_NOENT);
        free(h);
        free(g);
        return -1;
    }
    /* (A directory's is its guest path's, as fstat of one opened has it.) */
    fill_stat(out, &st, st.is_dir ? path_hash(g) : file_ino(h), !st.is_dir && exec_bit(h), g);
    /* A named pipe's node ("Named pipes" below): no size, whatever its file holds. */
    if (!st.is_dir && fifo_marked(h, st.size)) fill_fifo(out, st.read_only);
    free(h);
    free(g);
    return 0;
}

/*
 * The links of /proc/self/fd (under the process's number and /proc/thread-self too, which normalize makes /proc/self): the
 * number of the descriptor `path` names, or -1 for any other path.
 */
static int fd_link_number(const char *path)
{
    char *g = path && *path ? normalize(path) : NULL;
    int fd = -1;
    if (g && !strncmp(g, "/proc/self/fd/", 14) && g[14]) {
        const char *p = g + 14;
        long v = 0;
        for (; *p >= '0' && *p <= '9' && v < 1000000; p++) v = v * 10 + (*p - '0');
        if (!*p) fd = (int)v;
    }
    free(g);
    return fd;
}

/*
 * The one symbolic link there is: the process's executable, /proc/self/exe (and under the process's number, and
 * /proc/thread-self), which readlink, below, reads -- and those of the descriptors in /proc/self/fd (fd_link).
 */
static bool is_exe_link(const char *path)
{
    char *g = path && *path ? normalize(path) : NULL;
    bool is = g && !strcmp(g, "/proc/self/exe");
    free(g);
    return is;
}

/*
 * lstat, which does not follow a link: of that one, a link's answer, as Linux gives it for a /proc link (all may follow
 * it, its size 0); of anything else, stat's. It said "no such file" of a link readlink read. Dart's runtime
 * (Platform.resolvedExecutable) asks lstat whether /proc/self/exe is a link before it reads it, takes its own -1 for a
 * length, and copies that many bytes: LocalSend's Flutter engine ended there, in memcpy, three seconds into its start.
 * (What the link names is the executable's image, a file of its own here: synthetic().)
 */
static int g_lstat_path(const char *path, g_stat *out)
{
    int fd = fd_link_number(path);
    if (is_exe_link(path)) {
        fill_special(out, G_S_IFLNK | 0777, 0, "/proc/self/exe");
        return 0;
    }
    if (fd >= 0) {
        /* (a descriptor's link, of a descriptor that is open: Linux's are lrwx------, 64 bytes) */
        gobj *o = fd_get(fd);
        if (!o) {
            mg_set_errno(GE_NOENT);
            return -1;
        }
        fd_put(o);
        fill_special(out, G_S_IFLNK | 0700, 64, path);
        return 0;
    }
    /* A link of /proc/self/map_files, itself: lr-------- (lrw------- for a mapping that may be written), 64 bytes, as Linux's. */
    if (path && !strncmp(path, "/proc/", 6)) {
        map_entry e;
        char *g = normalize(path);
        if (map_files_what(g, &e) == 2) {
            fill_special(out, G_S_IFLNK | (e.perms[1] == 'w' ? 0600 : 0400), 64, g);
            free(e.path);
            free(g);
            return 0;
        }
        free(g);
    }
    return g_stat_path(path, out);
}

static int g_fstat(int fd, g_stat *out)
{
    mg_stat st;
    int r = 0;
    WITH_FD(fd, o, -1)
    switch (o->type) {
    case OBJ_FILE:
        if (!mg_file_stat(o->file, &st)) {
            mg_set_errno(GE_IO);
            r = -1;
        } else {
            fill_stat(out, &st, o->ino ? o->ino : path_hash(o->path), !st.is_dir && exec_bit_of(o->path), o->path);
        }
        break;
    case OBJ_MEM:
        if (o->shm) fill_ashmem(out, o->mem_size, o->path);
        else fill_special(out, G_S_IFREG | (o->path ? synthetic_mode(o->path) : 0444), o->mem_size, o->path);
        break;
    case OBJ_DIRFD: fill_special(out, G_S_IFDIR | (map_files_what(o->path, NULL) == 1 ? 0500 : 0771), 4096, o->path); break;
    case OBJ_PIPE_R: case OBJ_PIPE_W: fill_special(out, G_S_IFIFO | 0600, 0, "pipe"); break;
    case OBJ_FIFO:
        /* (A named pipe's: its node's inode number, as stat of the name says it while the name is there.) */
        fill_special(out, G_S_IFIFO | 0600, 0, o->path);
        out->st_ino = o->ino;
#if !MG_GUEST_LP64
        out->st_ino32 = o->ino;
#endif
        break;
    case OBJ_EXT:
        if (o->ops->file_type) {
            fill_special(out, o->ops->file_type | 0777, 0, "ext");
            break;
        }
        /* fall through */
    default: fill_special(out, G_S_IFCHR | 0620, 0, "chr"); break;
    }
    fd_put(o);
    return r;
}

static int g_fstatat(int dirfd, const char *path, g_stat *out, int flags)
{
    /* (AT_EMPTY_PATH with an empty path: the descriptor's own file, as fstat, or the current directory's for AT_FDCWD.) */
    if ((flags & 0x1000) && path && !*path) return dirfd == -100 ? g_stat_path(".", out) : g_fstat(dirfd, out);
    if (dirfd != -100 && path && path[0] != '/') {
        gobj *d = fd_get(dirfd);
        char *full;
        int r;
        if (!d || !d->path) {
            if (d) fd_put(d);
            mg_set_errno(GE_BADF);
            return -1;
        }
        full = mg_sprintf("%s/%s", d->path, path);
        fd_put(d);
        r = (flags & 0x100) ? g_lstat_path(full, out) : g_stat_path(full, out);
        free(full);
        return r;
    }
    /* (AT_SYMLINK_NOFOLLOW is lstat.) */
    return (flags & 0x100) ? g_lstat_path(path, out) : g_stat_path(path, out);
}

/*
 * Everything that is there can be read. What cannot be written is what lies in a link the shell marked so, and a file whose
 * mode has no write bit: one made read-only by chmod (File.setReadOnly), or one of the system's (/proc's, 0444). Facebook
 * makes each module it downloads read-only and checks File.canWrite before it loads one: "Downloaded module file must be read
 * only", and no language pack of its own ever loaded. What can be executed is a directory (searched), and a file whose mode has
 * an execute bit (exec_bit): Facebook asks File.canExecute of the module too.
 */
static int access_of(const char *path, int mode, int r, const g_stat *st)
{
    if (r == 0 && (mode & 1) && st && (st->st_mode & 0170000u) != G_S_IFDIR && !(st->st_mode & 0111u)) {
        mg_set_errno(GE_ACCES);
        return -1;
    }
    if (r == 0 && (mode & 2)) {
        char *g = normalize(path);
        /* The system image and the installed APK report an owner-writable mode (0644/0755) but a root/system owner the app
           is not, so the mode bits alone would call them writable; fs_write_denied is what keeps access(W_OK) in step with
           open and the rest -- EROFS for /system, EACCES for the APK. */
        int denied = fs_write_denied(g);
        bool no = denied || in_read_only(g) || (st && (st->st_mode & 0170000u) != G_S_IFDIR && !(st->st_mode & 0222u));
        free(g);
        if (no) {
            mg_set_errno(denied ? denied : GE_ACCES);
            return -1;
        }
    }
    return r;
}

static int g_access(const char *path, int mode)
{
    g_stat st;
    return access_of(path, mode, g_stat_path(path, &st), &st);
}

static int g_faccessat(int dirfd, const char *path, int mode, int flags)
{
    g_stat st;
    int r = g_fstatat(dirfd, path, &st, flags);
    /* (A path relative to a directory other than the current one is not looked up again: such a one is only said to be there --
       but a file of it with no write bit is not writable, nor one with no execute bit executable.) */
    if (dirfd == -100 || (path && path[0] == '/')) return access_of(path, mode, r, &st);
    if (r == 0 && (st.st_mode & 0170000u) != G_S_IFDIR && (((mode & 2) && !(st.st_mode & 0222u)) || ((mode & 1) && !(st.st_mode & 0111u)))) {
        mg_set_errno(GE_ACCES);
        return -1;
    }
    return r;
}

/*
 * statfs / statvfs. Every path is on one volume as far as an app can tell:
 * the one Megler keeps its data on, whose real size and free room are the
 * answer wherever the path is -- in the app's own folders, in the shared
 * storage, in a link to one of the phone's folders (which is on that volume
 * unless the user keeps the library on a memory card; nobody can be asked
 * through a handle). 4 KB blocks. Where the host cannot say: 16 GB, 4 GB of
 * them free, which is what was always said before.
 */
/* (The kernel's statfs64, whose words other than the counts and the id are longs: 32 bits in 32-bit Android, 64 in 64-bit.) */
typedef struct g_statfs {
    gulong f_type, f_bsize;
    u64 f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    i32 f_fsid[2];
    gulong f_namelen, f_frsize, f_flags, f_spare[4];
} g_statfs;

static void volume_blocks(u64 *blocks, u64 *free_blocks)
{
    u64 total = 0, available = 0;
    *blocks = 4u * 1024 * 1024;
    *free_blocks = 1024 * 1024;
    if (g_space_dir && mg_path_space(g_space_dir, &total, &available) && total) {
        *blocks = total / 4096;
        *free_blocks = available / 4096;
    }
}

static int g_statfs_fn(const char *path, g_statfs *out)
{
    u64 blocks, free_blocks;
    (void)path;
    volume_blocks(&blocks, &free_blocks);
    memset(out, 0, sizeof(*out));
    out->f_type = 0xEF53;
    out->f_bsize = out->f_frsize = 4096;
    out->f_blocks = blocks;
    out->f_bfree = out->f_bavail = free_blocks;
    out->f_files = out->f_ffree = 1000000;
    out->f_namelen = 255;
    return 0;
}
static int g_fstatfs_fn(int fd, g_statfs *out) { (void)fd; return g_statfs_fn("", out); }

/* (Every field a long, and 24 bytes kept free at the end in 64-bit Android.) */
typedef struct g_statvfs {
    gulong f_bsize, f_frsize;
    gulong f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_favail, f_fsid, f_flag, f_namemax;
#if MG_GUEST_LP64
    u32 reserved[6];
#endif
} g_statvfs;

/* A count of blocks as a long of the guest's: 32-bit Android's holds 16 TB in 4 KB blocks before it would not fit. */
static gulong statvfs_count(u64 n)
{
#if MG_GUEST_LP64
    return (gulong)n;
#else
    return n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (gulong)n;
#endif
}

static int g_statvfs_fn(const char *path, g_statvfs *out)
{
    u64 blocks, free_blocks;
    (void)path;
    volume_blocks(&blocks, &free_blocks);
    memset(out, 0, sizeof(*out));
    out->f_bsize = out->f_frsize = 4096;
    out->f_blocks = statvfs_count(blocks);
    out->f_bfree = out->f_bavail = statvfs_count(free_blocks);
    out->f_files = out->f_ffree = out->f_favail = 1000000;
    out->f_namemax = 255;
    return 0;
}
static int g_fstatvfs_fn(int fd, g_statvfs *out) { (void)fd; return g_statvfs_fn("", out); }

/* ------------------------------------------------- names: make, remove, move */

/*
 * A name that is not the app's to take away or to give: a mount's own (the
 * shared storage, a link to one of the phone's folders, the APK) and the
 * directories that exist because something is mounted below them. Making one
 * finds it there (EEXIST); removing or renaming one is refused as for a mount
 * point (EBUSY). 0 for any other name.
 */
static int fixed_name(const char *g, int why) { return is_mount_point(g) || leads_to_mount(g) ? why : 0; }

/* (`after`: what follows when it is done, with the host path `h`; `done`: what the watches are then told, of the normalized
   path `g`: inotify, below.) */
#define PATH_OP(name, fixed, call, after, done)     \
    static int name(const char *path)               \
    {                                               \
        char *g, *h;                                \
        int err = 0, why;                           \
        bool ok;                                    \
        if (!path || !*path) {                      \
            mg_set_errno(GE_NOENT);                 \
            return -1;                              \
        }                                           \
        g = normalize(path);                        \
        why = fixed_name(g, fixed);                 \
        if (!why) why = fs_write_denied(g);         \
        h = why ? NULL : host_of_normal(g);         \
        if (!h) {                                   \
            free(g);                                \
            mg_set_errno(why ? why : GE_ACCES);     \
            return -1;                              \
        }                                           \
        ok = call;                                  \
        if (ok) after;                              \
        free(h);                                    \
        if (!ok) {                                  \
            free(g);                                \
            mg_set_errno(mg_errno_of(err));         \
            return -1;                              \
        }                                           \
        if (g_ino_watches) done;                    \
        free(g);                                    \
        return 0;                                   \
    }

/*
 * A name removed, as Linux tells the watches: the file's own that its count of links went down (IN_ATTRIB), its
 * directory's that the name went (IN_DELETE), and its own that it is gone (IN_DELETE_SELF), which ends them (IN_IGNORED).
 */
static void ino_removed(const char *g, bool dir)
{
    if (!dir) ino_self(g, G_IN_ATTRIB, false);
    ino_path(g, G_IN_DELETE, 0, dir);
    ino_self(g, G_IN_DELETE_SELF, dir);
}

PATH_OP(g_unlink, GE_BUSY, mg_path_remove(h, &err), (file_unlinked(h, g), fifo_unlinked(h)), ino_removed(g, false))
PATH_OP(g_rmdir, GE_BUSY, mg_path_rmdir(h, &err), (void)0, ino_removed(g, true))
PATH_OP(mkdir_host, GE_EXIST, mg_path_mkdir(h, &err), (void)0, ino_path(g, G_IN_CREATE, 0, true))

static char *path_at(int dirfd, const char *path);

static int g_mkdir(const char *path, int mode) { (void)mode; return mkdir_host(path); }
/*
 * mkdirat and unlinkat relative to their directory's descriptor, as openat takes it (path_at): both took the path as it was,
 * relative to the current directory. libc++'s std::filesystem::remove_all opens each directory and removes its entries by
 * name, unlinkat(dir, name, ...): every entry was "not found", and Messenger's start ended in an uncaught filesystem_error
 * ("in remove_all: No such file or directory", issue #3). unlinkat takes no flag but AT_REMOVEDIR (EINVAL, as Linux's).
 */
static int g_mkdirat(int dirfd, const char *path, int mode)
{
    char *full = path_at(dirfd, path);
    int r;
    (void)mode;
    if (!full) return -1;
    r = mkdir_host(full);
    free(full);
    return r;
}
static int g_unlinkat(int dirfd, const char *path, int flags)
{
    char *full;
    int r;
    if (flags & ~0x200) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    full = path_at(dirfd, path);
    if (!full) return -1;
    r = (flags & 0x200) ? g_rmdir(full) : g_unlink(full);
    free(full);
    return r;
}

static int g_remove(const char *path)
{
    g_stat st;
    if (g_stat_path(path, &st) != 0) return -1;
    return (st.st_mode & G_S_IFDIR) ? g_rmdir(path) : g_unlink(path);
}

static void ino_renamed(const char *from, const char *to, bool dir, bool replaced);

static int g_rename(const char *from, const char *to)
{
    char *ga, *gb, *a, *b;
    int err = 0, why;
    bool ok, replaced = false;
    mg_stat st;
    if (!from || !*from || !to || !*to) {
        mg_set_errno(GE_NOENT);
        return -1;
    }
    ga = normalize(from);
    gb = normalize(to);
    why = fixed_name(ga, GE_BUSY);
    if (!why) why = fixed_name(gb, GE_BUSY);
    /* Neither out of the system image or the APK (removing the old name) nor into it (making the new one): the app owns
       neither (fs_write_denied). EROFS for /system, EACCES for /data/app, as the write would be. */
    if (!why) why = fs_write_denied(ga);
    if (!why) why = fs_write_denied(gb);
    a = why ? NULL : host_of_normal(ga);
    b = why ? NULL : host_of_normal(gb);
    /* (Whether a name is replaced, for the watches of what it named: asked only when there are watches.) */
    if (g_ino_watches && a && b && strcmp(ga, gb)) replaced = mg_path_stat(b, &st, NULL);
    /* (Between a link and anything else the host layer says EXDEV, as between two file systems: the app copies and removes.) */
    ok = a && b && mg_path_rename(a, b, &err);
    if (ok) {
        file_renamed(a, b, ga, gb);
        exec_renamed(a, b);
        fifo_renamed(a, b);
    }
    if (!ok) mg_set_errno(why ? why : a && b ? mg_errno_of(err) : GE_ACCES);
    if (ok && g_ino_watches && strcmp(ga, gb)) ino_renamed(ga, gb, mg_path_stat(b, &st, NULL) && st.is_dir, replaced);
    free(ga);
    free(gb);
    free(a);
    free(b);
    return ok ? 0 : -1;
}
/* (Each name relative to its own directory's descriptor, as mkdirat's.) */
static int g_renameat(int d1, const char *from, int d2, const char *to)
{
    char *a = path_at(d1, from), *b = a ? path_at(d2, to) : NULL;
    int r = a && b ? g_rename(a, b) : -1;
    free(a);
    free(b);
    return r;
}

static int g_truncate(const char *path, goff size)
{
    /* (Opened without waiting: a named pipe is no file to cut, EINVAL as Linux's, whether or not anyone reads it.) */
    int fd = g_open(path, 1 | G_O_NONBLOCK, 0), r;
    if (fd < 0 && *mg_errno_ptr() == GE_NXIO) mg_set_errno(GE_INVAL);
    if (fd < 0) return -1;
    r = g_ftruncate(fd, size);
    g_close(fd);
    return r;
}

static int g_chdir(const char *path)
{
    g_stat st;
    char *g;
    if (g_stat_path(path, &st) != 0) return -1;
    if (!(st.st_mode & G_S_IFDIR)) {
        mg_set_errno(GE_NOTDIR);
        return -1;
    }
    g = normalize(path);
    mg_strlcpy(g_cwd, g, sizeof(g_cwd));
    free(g);
    return 0;
}

static char *g_getcwd(char *buf, size_t n)
{
    if (!buf) return mg_g_strdup(g_cwd);
    if (strlen(g_cwd) + 1 > n) {
        mg_set_errno(GE_RANGE);
        return NULL;
    }
    strcpy(buf, g_cwd);
    return buf;
}

static gssize g_readlink(const char *path, char *buf, size_t n);

static char *g_realpath(const char *path, char *out)
{
    g_stat st;
    char *g, link[256];
    gssize k;
    int was;
    if (!path) {
        mg_set_errno(GE_INVAL);
        return NULL;
    }
    /* The one link there is, the process's executable, is what it names (readlink, below), as on Android: there is no such file here. */
    was = *mg_errno_ptr();
    k = g_readlink(path, link, sizeof(link) - 1);
    if (k > 0) {
        link[k] = 0;
        if (!out) out = (char *)mg_g_malloc(4096);
        if (out) mg_strlcpy(out, link, 4096);
        return out;
    }
    *mg_errno_ptr() = was;
    if (g_stat_path(path, &st) != 0) return NULL;
    g = normalize(path);
    if (!out) out = (char *)mg_g_malloc(4096);
    if (out) mg_strlcpy(out, g, 4096);
    free(g);
    return out;
}

/*
 * What a descriptor's link in /proc/self/fd names, as Linux says it: the path a file or a folder was opened by, a pipe's,
 * socket's or anonymous inode's kind (with a number of the pipe's or socket's own), /dev/null for the standard streams an
 * app's process has; -1 with ENOENT for a number that is no open descriptor, which has no link. Apps read it to know what
 * they opened: MT Manager's protection library opens its own APK by a system call of its own and reads that descriptor's
 * link to see that it is the APK the package manager names; with EINVAL, the answer for every link but the executable's,
 * it registered none of its native methods, and the first of its classes whose static initialiser is one ended the app
 * (issue #36).
 */
static gssize fd_link(int fd, char *buf, size_t n)
{
    char made[64];
    const char *text = NULL;
    size_t len;
    gobj *o = fd_get(fd);
    if (!o) {
        mg_set_errno(GE_NOENT);
        return -1;
    }
    switch (o->type) {
    case OBJ_FILE: case OBJ_DIRFD: case OBJ_MEM: case OBJ_FIFO: text = o->path; break;
    case OBJ_RANDOM: text = "/dev/urandom"; break;
    case OBJ_PIPE_R: case OBJ_PIPE_W:
        snprintf(made, sizeof(made), "pipe:[%u]", (unsigned)(((mg_addr)o->pipe >> 4) & 0x7fffffff));
        text = made;
        break;
    case OBJ_EVENT: text = "anon_inode:[eventfd]"; break;
    case OBJ_EPOLL: text = "anon_inode:[eventpoll]"; break;
    case OBJ_TIMER: text = "anon_inode:[timerfd]"; break;
    case OBJ_INOTIFY: text = "anon_inode:inotify"; break;
    case OBJ_SIGNAL: text = "anon_inode:[signalfd]"; break;
    case OBJ_EXT:
        if (o->ops && o->ops->file_type == 0140000u) {
            snprintf(made, sizeof(made), "socket:[%u]", (unsigned)(((mg_addr)o->ext >> 4) & 0x7fffffff));
            text = made;
        }
        break;
    default: break;
    }
    if (!text) text = "/dev/null";
    len = strlen(text);
    if (len > n) len = n;
    memcpy(buf, text, len);
    fd_put(o);
    return (gssize)len;
}

/* readlink of /proc/self/map_files and what is in it: a mapping's file, cut to the buffer as Linux cuts it; -2 for any other path. */
static gssize map_files_readlink(const char *path, char *buf, size_t n)
{
    map_entry e;
    char *g;
    int what;
    size_t len;
    if (!path || strncmp(path, "/proc/", 6)) return -2;
    g = normalize(path);
    what = map_files_what(g, &e);
    free(g);
    if (what < 0) return -2;
    if (what != 2) {
        mg_set_errno(what == 1 ? GE_INVAL : GE_NOENT);
        return -1;
    }
    len = strlen(e.path);
    if (len > n) len = n;
    memcpy(buf, e.path, len);
    free(e.path);
    return (gssize)len;
}

static gssize g_readlink(const char *path, char *buf, size_t n)
{
    int fd;
    gssize mapped;
    /* A descriptor's link in /proc/self/fd (fd_link). */
    if (path && !strncmp(path, "/proc/", 6) && strstr(path, "/fd/") && (fd = fd_link_number(path)) >= 0) return fd_link(fd, buf, n);
    /* The one link code reads: its own executable, the zygote of the ABI's width. */
    if (is_exe_link(path)) {
        const char *exe = EXE_PATH;
        size_t len = strlen(exe);
        if (len > n) len = n;
        memcpy(buf, exe, len);
        return (gssize)len;
    }
    /* A mapping's link in /proc/self/map_files: the file mapped there. */
    if ((mapped = map_files_readlink(path, buf, n)) != -2) return mapped;
    mg_set_errno(GE_INVAL);
    return -1;
}

static int g_ok_fd(int fd, int a) { (void)fd; (void)a; return 0; }
static int g_chown(const char *path, int u, int g) { (void)path; (void)u; (void)g; return 0; }

static int g_fail_link(const char *a, const char *b)
{
    (void)a; (void)b;
    mg_set_errno(GE_PERM);
    return -1;
}
/*
 * And their *at forms, which Flutter's engine (dart:io) imports: each was missing, and its first call would have ended in the
 * unresolved stub. A relative path is relative to the directory's descriptor, as every *at call's here (path_at).
 */
static gssize g_readlinkat(int dirfd, const char *path, char *buf, size_t n)
{
    /* (Relative to a directory other than the current one: its path joined, as openat joins it. A link of /proc/self/map_files
       is read so from a descriptor of the directory.) */
    if (dirfd != -100 && path && path[0] != '/') {
        gobj *d = fd_get(dirfd);
        char *full;
        gssize r;
        if (!d || !d->path) {
            if (d) fd_put(d);
            mg_set_errno(GE_BADF);
            return -1;
        }
        full = mg_sprintf("%s/%s", d->path, path);
        fd_put(d);
        r = g_readlink(full, buf, n);
        free(full);
        return r;
    }
    return g_readlink(path, buf, n);
}
/*
 * symlinkat and linkat: link's answer, there being no second name for a file here (Discord's libappmodules.so imports
 * linkat) -- after their directories' descriptors are looked at, as Linux's: one not open is EBADF first.
 */
static int g_symlinkat(const char *target, int dirfd, const char *path)
{
    char *full = path_at(dirfd, path);
    int r = full ? g_fail_link(target, full) : -1;
    free(full);
    return r;
}
static int g_linkat(int fromfd, const char *from, int tofd, const char *to, int flags)
{
    char *a = path_at(fromfd, from), *b = a ? path_at(tofd, to) : NULL;
    int r = a && b ? g_fail_link(a, b) : -1;
    (void)flags;
    free(a);
    free(b);
    return r;
}
/* fchownat: chown's answer (the app's own files are its own already), for the file relative to its directory's descriptor. */
static int g_fchownat(int dirfd, const char *path, int u, int g, int flags)
{
    char *full = path_at(dirfd, path);
    g_stat st;
    int r;
    (void)u; (void)g;
    if (!full) return -1;
    r = (flags & 0x100) ? g_lstat_path(full, &st) : g_stat_path(full, &st);
    free(full);
    return r;
}
/*
 * chroot: an app may not change its root: the kernel's answer to a process without CAP_SYS_CHROOT is EPERM, after ENOENT
 * or ENOTDIR for a path that is not a directory, which it looks up before it asks who is calling. (Android's own filter
 * of an app's system calls does not let this one through at all; Rust's standard library, which is what imports it and
 * linkat and killpg into Discord's libraries, has it for the programs that may.)
 */
static int g_chroot(const char *path)
{
    g_stat st;
    if (g_stat_path(path, &st) != 0) return -1;
    mg_set_errno((st.st_mode & G_S_IFDIR) ? GE_PERM : GE_NOTDIR);
    return -1;
}

/* The process's mask for new files' modes: the one asked for kept, the one before returned, as Linux's. Nothing here takes
   it from a mode, a file's mode being only its write bits here (fchmodat). */
static volatile i32 g_umask_now = 022;
static int g_umask(int mask) { return (int)mg_atomic_xchg(&g_umask_now, mask & 0777); }
/* The checked forms a library built with _FORTIFY_SOURCE calls: the same, the buffer's size being the caller's business. */
static int g_umask_chk(int mask) { return g_umask(mask); }
static gssize g_pread64_chk(int fd, void *buf, size_t n, i64 offset, size_t buf_size)
{
    (void)buf_size;
    return g_pread64(fd, buf, n, offset);
}
static gssize g_pread_chk(int fd, void *buf, size_t n, goff offset, size_t buf_size)
{
    (void)buf_size;
    return g_pread(fd, buf, n, offset);
}
static gssize g_pwrite64_chk(int fd, const void *buf, size_t n, i64 offset, size_t buf_size)
{
    (void)buf_size;
    return g_pwrite64(fd, buf, n, offset);
}
static gssize g_pwrite_chk(int fd, const void *buf, size_t n, goff offset, size_t buf_size)
{
    (void)buf_size;
    return g_pwrite(fd, buf, n, offset);
}
static gssize g_readlink_chk(const char *path, char *buf, size_t n, size_t buf_size)
{
    (void)buf_size;
    return g_readlink(path, buf, n);
}

/*
 * sendfile: bytes from one descriptor to another. There is no kernel here to
 * move them without a copy, so they are read and written; with an offset the
 * source's own position is left where it was, as the call promises.
 */
static gssize send_file(int out_fd, int in_fd, i64 *offset, size_t n)
{
    char buf[4096];
    u32 done = 0, count = mg_rw_count(n);
    while (done < count) {
        u32 want = count - done < sizeof(buf) ? count - done : (u32)sizeof(buf);
        i32 got = offset ? mg_fd_pread(in_fd, buf, want, (u64)*offset) : mg_fd_read(in_fd, buf, want), put;
        if (got < 0) return done ? (gssize)done : -1;
        if (got == 0) break;
        put = mg_fd_write(out_fd, buf, (u32)got);
        if (put < 0) return done ? (gssize)done : -1;
        if (offset) *offset += put;
        else if (put < got) mg_fd_seek(in_fd, (i64)put - got, 1);    /* what was read and not taken is still to be read */
        done += (u32)put;
        if (put < got) break;
    }
    return (gssize)done;
}
static gssize g_sendfile64(int out_fd, int in_fd, i64 *offset, size_t count) { return send_file(out_fd, in_fd, offset, count); }
static gssize g_sendfile(int out_fd, int in_fd, goff *offset, size_t count)
{
    i64 at = offset ? *offset : 0;
    gssize n = send_file(out_fd, in_fd, offset ? &at : NULL, count);
    if (offset) *offset = (goff)at;
    return n;
}

/* posix_fallocate: the file is made at least that long (the host keeps no account of blocks). It answers with an error number, not through errno. */
static int g_posix_fallocate64(int fd, i64 offset, i64 len)
{
    i64 at, end;
    int saved = *mg_errno_ptr(), err;
    if (offset < 0 || len <= 0) return GE_INVAL;
    at = mg_fd_seek(fd, 0, 1);
    end = at < 0 ? -1 : mg_fd_seek(fd, 0, 2);
    if (end < 0) {
        err = *mg_errno_ptr();
        *mg_errno_ptr() = saved;
        return err ? err : GE_BADF;
    }
    mg_fd_seek(fd, at, 0);
    if (end >= offset + len) return 0;
    if (g_ftruncate64(fd, offset + len) == 0) return 0;
    err = *mg_errno_ptr();
    *mg_errno_ptr() = saved;
    return err ? err : GE_IO;
}
/* (The form of off_t's width, which bionic has beside it.) */
static int g_posix_fallocate(int fd, goff offset, goff len) { return g_posix_fallocate64(fd, offset, len); }
/*
 * fallocate, Linux's (bionic's since API 21): its plain kind, mode 0, is posix_fallocate's, answered through errno; any
 * other is refused with EOPNOTSUPP, as the system call is (mg_libc_misc.c, 352). MAX's libtracernative.so (VK's crash
 * reporter) imports it, and nothing provided it: its call would have said "done" and left the file as it was.
 */
static int g_fallocate64(int fd, int mode, i64 offset, i64 len)
{
    int err;
    if (mode != 0) {
        mg_set_errno(GE_OPNOTSUPP);
        return -1;
    }
    err = g_posix_fallocate64(fd, offset, len);
    if (err) {
        mg_set_errno(err);
        return -1;
    }
    return 0;
}
static int g_fallocate(int fd, int mode, goff offset, goff len) { return g_fallocate64(fd, mode, offset, len); }

/*
 * What this file system does not have: pipes spliced in the kernel, FIFOs and device files, extended attributes.
 * (A long -1, which is the int -1 too: splice's and getxattr's results are ssize_t.)
 */
static glong g_io_nosys(void) { mg_set_errno(GE_NOSYS); return -1; }
static glong g_io_notsup(void) { mg_set_errno(GE_OPNOTSUPP); return -1; }
/* And no descriptor is a terminal. */
static int g_io_notty(void) { mg_set_errno(GE_NOTTY); return -1; }

/*
 * The pseudo-terminals, as bionic makes them: posix_openpt (and getpt, openpty, forkpty) opens /dev/ptmx, which is not
 * here, and fails with ENOENT -- a terminal's master is for a program started on its other end, and an app's process
 * starts none here (no fork, no exec: forkAndExec in dvm/mg_dvm_art.c); grantpt has nothing to do, as bionic's; unlockpt,
 * ptsname_r and ptsname of a descriptor that is no master fail as their ioctls do, ENOTTY (EBADF for one not open). They
 * were missing: Pebrel's terminal (ghostty's libpebrel_ghostty.so) called the loader's stubs, which answer 0, and took
 * descriptor 0 for its master before its local shell failed to start (issue #30).
 */
static int pty_not_master(int fd)
{
    gobj *o = fd_get(fd);
    if (!o) return GE_BADF;
    fd_put(o);
    return GE_NOTTY;
}
static int g_posix_openpt(int flags)
{
    (void)flags;
    mg_set_errno(GE_NOENT);
    return -1;
}
static int g_getpt(void) { return g_posix_openpt(2 /* O_RDWR */); }
static int g_grantpt(int fd) { (void)fd; return 0; }
static int g_unlockpt(int fd)
{
    mg_set_errno(pty_not_master(fd));
    return -1;
}
/* ptsname_r says its error as its result too, as bionic's. */
static int g_ptsname_r(int fd, char *buf, size_t n)
{
    int e = buf ? pty_not_master(fd) : GE_INVAL;
    (void)n;
    mg_set_errno(e);
    return e;
}
static char *g_ptsname(int fd)
{
    mg_set_errno(pty_not_master(fd));
    return NULL;
}
static int g_openpty(int *master, int *slave, char *name, const void *termios, const void *winsize)
{
    (void)master; (void)slave; (void)name; (void)termios; (void)winsize;
    return g_posix_openpt(2);
}
static int g_forkpty(int *master, char *name, const void *termios, const void *winsize)
{
    (void)master; (void)name; (void)termios; (void)winsize;
    return g_posix_openpt(2);
}

/* pathconf: the limits of the one kind of file system there is. Those it has no figure for answer -1 and leave errno alone, which is how "no limit" is said. */
static glong g_pathconf(const char *path, int name)
{
    (void)path;
    switch (name) {
    case 0: return 64;                                     /* _PC_FILESIZEBITS */
    case 1: return 1;                                      /* _PC_LINK_MAX: there are no hard links */
    case 2: case 3: return 255;                            /* _PC_MAX_CANON, _PC_MAX_INPUT */
    case 4: return 255;                                    /* _PC_NAME_MAX */
    case 5: return 4096;                                   /* _PC_PATH_MAX */
    case 6: return 4096;                                   /* _PC_PIPE_BUF */
    case 8: case 9: case 11: case 12: return 4096;         /* _PC_ALLOC_SIZE_MIN, _PC_REC_INCR_XFER_SIZE, _PC_REC_MIN_XFER_SIZE, _PC_REC_XFER_ALIGN */
    case 14: return 1;                                     /* _PC_CHOWN_RESTRICTED */
    case 15: return 1;                                     /* _PC_NO_TRUNC */
    case 7: case 10: case 13: case 16: case 17: case 18: case 19: return -1;
    default: mg_set_errno(GE_INVAL); return -1;
    }
}
static glong g_fpathconf(int fd, int name) { (void)fd; return g_pathconf("", name); }

/* ------------------------------------------------------------ directories */

typedef struct g_dirent {
    u64 d_ino;
    i64 d_off;
    u16 d_reclen;
    u8 d_type;
    char d_name[256];
} g_dirent;

typedef struct g_dir {
    char **names;
    u8 *types;
    u32 count, cap, at;
    int fd;
    char *path;                     /* the guest's path of it, whole: what dirfd opens (g_dirfd) */
    g_dirent ent;
} g_dir;

static MG_HOSTCB void dir_add(const char *name, bool is_dir, void *user)
{
    g_dir *d = (g_dir *)user;
    if (d->count == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 32;
        d->names = (char **)mg_realloc(d->names, sizeof(char *) * d->cap);
        d->types = (u8 *)mg_realloc(d->types, d->cap);
    }
    d->names[d->count] = mg_strdup(name);
    d->types[d->count] = is_dir ? 4 : 8;     /* DT_DIR, DT_REG */
    d->count++;
}

/*
 * One name directly below the directory `g` that is there because of a mount
 * or an alias: `below` is that mount's (or alias's) path and `host` what the
 * mount stands for (NULL for an alias, and where it is known to be a
 * directory). The listing shows it once: a folder of the host by the same
 * name, which the mount hides, is not a second entry.
 */
static void dir_add_mounted(g_dir *d, const char *g, const char *below, const char *host, bool any_case)
{
    size_t glen = strlen(g), from = glen == 1 ? 1 : glen + 1, n = 0;
    bool is_dir = true;
    char name[256];
    u32 i;
    while (below[from + n] && below[from + n] != '/' && n < sizeof(name) - 1) n++;
    if (!n) return;
    memcpy(name, below + from, n);
    name[n] = 0;
    /* The mount itself and not the way to one: it is what its host path is, and is not there when that is not. */
    if (!below[from + n] && host) {
        mg_stat st;
        if (!mg_path_stat(host, &st, NULL)) return;
        is_dir = st.is_dir;
    }
    for (i = 0; i < d->count; i++) {
        if (strlen(d->names[i]) == n && ascii_same(d->names[i], name, n, any_case)) {
            d->types[i] = is_dir ? 4 : 8;
            return;
        }
    }
    dir_add(name, is_dir, d);
}

/*
 * The same with what the listing says of each entry (mg_path_list_stat), of the directory `g`: a named pipe's node is
 * DT_FIFO ("Named pipes" below), known by its size before its bytes are read. The directory itself, ".", is added already.
 */
typedef struct dir_listing {
    g_dir *d;
    const char *g;
} dir_listing;
static bool fifo_marked(const char *h, u64 size);

static MG_HOSTCB void dir_add_stat(const char *name, const mg_stat *st, void *user)
{
    dir_listing *l = (dir_listing *)user;
    if (!strcmp(name, ".")) return;
    dir_add(name, st->is_dir, l->d);
    if (!st->is_dir && st->size == FIFO_MARK_LEN) {
        char *g = mg_sprintf("%s/%s", strcmp(l->g, "/") ? l->g : "", name), *h = host_of_normal(g);
        if (fifo_marked(h, st->size)) l->d->types[l->d->count - 1] = 1;     /* DT_FIFO */
        free(h);
        free(g);
    }
}

/* An entry of /proc/self/map_files: a link (DT_LNK). */
static void map_files_dir_add(const char *name, void *user)
{
    g_dir *d = (g_dir *)user;
    dir_add(name, false, d);
    d->types[d->count - 1] = 10;
}

static g_dir *g_opendir_listed(const char *path)
{
    char *g, *h;
    g_dir *d;
    int err = 0, k;
    size_t glen, i;
    bool listed, any_case, has_host;
    if (!path || !*path) {
        mg_set_errno(GE_NOENT);
        return NULL;
    }
    g = normalize(path);
    /* /proc/self/map_files: a link for each mapping of a file (map_files_what); a link of it is not followed (EPERM). */
    if ((k = map_files_what(g, NULL)) >= 0) {
        free(g);
        if (k != 1) {
            mg_set_errno(k == 2 ? GE_PERM : GE_NOENT);
            return NULL;
        }
        d = (g_dir *)mg_alloc(sizeof(*d));
        d->fd = -1;
        dir_add(".", true, d);
        dir_add("..", true, d);
        map_files_list(map_files_dir_add, d);
        return d;
    }
    /*
     * /proc/self/task: a folder for each of the process's threads, by the id gettid() gives it (process_tasks), with its
     * comm, stat and status (synthetic()); /proc/self/fd: a link for each descriptor open now (fd_link). AppGuard (Ark
     * ReCode's protection) lists both, and found neither folder.
     */
    if (!strcmp(g, "/proc/self/task") || !strncmp(g, "/proc/self/task/", 16) || !strcmp(g, "/proc/self/fd")) {
        char name[16];
        d = NULL;
        if (!strcmp(g, "/proc/self/fd")) {
            io_init();
            d = (g_dir *)mg_alloc(sizeof(*d));
            d->fd = -1;
            dir_add(".", true, d);
            dir_add("..", true, d);
            for (k = 0; k < MAX_FDS; k++) {
                bool open_now;
                mg_lock_acquire(&g_io_lock);
                open_now = g_fds[k] != NULL;
                mg_lock_release(&g_io_lock);
                if (!open_now) continue;
                snprintf(name, sizeof(name), "%d", k);
                dir_add(name, false, d);
            }
        } else {
            task_list *l = process_tasks();
            const char *rest = NULL;
            int t = g[15] ? task_of(l, g, &rest) : -1;
            if (!g[15] || (t >= 0 && (!*rest || !strcmp(rest, "/")))) {
                d = (g_dir *)mg_alloc(sizeof(*d));
                d->fd = -1;
                dir_add(".", true, d);
                dir_add("..", true, d);
                if (!g[15]) {
                    for (k = 0; k < l->n; k++) {
                        snprintf(name, sizeof(name), "%d", (int)l->tids[k]);
                        dir_add(name, true, d);
                    }
                } else {
                    dir_add("comm", false, d);
                    dir_add("stat", false, d);
                    dir_add("status", false, d);
                }
            }
            free(l);
        }
        free(g);
        if (!d) mg_set_errno(GE_NOENT);
        return d;
    }
    /*
     * /proc itself: the process's own folder by its pid (getpid's, the app's other process's where its code asks), self and
     * thread-self, and the files made up for it. It was no folder at all: GTA Vice City's code said "can't open /proc"
     * (compatibility report #164). Other processes' folders are not there, as an app on Android 7 and later sees none.
     */
    if (!strcmp(g, "/proc")) {
        static const char *const files[] = { "cpuinfo", "meminfo", "stat", "version" };
        char name[16];
        int scope = mg_ld_scope(), pid = scope ? mg_bionic_process_pid(scope) : 0;
        d = (g_dir *)mg_alloc(sizeof(*d));
        d->fd = -1;
        dir_add(".", true, d);
        dir_add("..", true, d);
        snprintf(name, sizeof(name), "%d", pid ? pid : 4242);
        dir_add(name, true, d);
        dir_add("self", false, d);
        d->types[d->count - 1] = 10;            /* DT_LNK, as Linux lists its links */
        dir_add("thread-self", false, d);
        d->types[d->count - 1] = 10;
        dir_add("sys", true, d);
        for (k = 0; k < (int)MG_COUNT(files); k++) dir_add(files[k], false, d);
        free(g);
        return d;
    }
    h = host_of_normal(g);
    has_host = h != NULL;
    d = (g_dir *)mg_alloc(sizeof(*d));
    d->fd = -1;
    dir_add(".", true, d);
    dir_add("..", true, d);
    if (!strncmp(g, "/sys/devices/system/cpu", 23) && (!g[23] || g[23] == '/')) {
        /*
         * The CPUs' folders, as the files in them are made up (sys_file): a game that counts its cores by the cpu<N> names
         * in /sys/devices/system/cpu found none (no folder of the host's is there), and Asphalt 9 took the first of none.
         */
        const int cpus = mg_cpu_count();
        const char *rest = g + 23;
        int c;
        char name[16];
        if (!*rest || !strcmp(rest, "/")) {
            for (c = 0; c < cpus; c++) {
                snprintf(name, sizeof(name), "cpu%d", c);
                dir_add(name, true, d);
            }
            dir_add("online", false, d);
            dir_add("possible", false, d);
            dir_add("present", false, d);
            free(h);
            free(g);
            return d;
        }
        if (!strncmp(rest, "/cpu", 4) && rest[4] >= '0' && rest[4] <= '9' && atoi(rest + 4) < cpus) {
            const char *after = rest + 4;
            while (*after >= '0' && *after <= '9') after++;
            if (!*after || !strcmp(after, "/")) {
                dir_add("cpufreq", true, d);
                /* (And the files of a core's place among the others, made up as well: sys_file's topology.) */
                dir_add("topology", true, d);
                dir_add("cpu_capacity", false, d);
                free(h);
                free(g);
                return d;
            }
            if (!strcmp(after, "/topology") || !strcmp(after, "/topology/")) {
                static const char *const leaves[] = { "core_id", "core_siblings", "core_siblings_list", "package_cpus", "package_cpus_list",
                                                      "physical_package_id", "thread_siblings", "thread_siblings_list", "core_cpus",
                                                      "core_cpus_list" };
                for (c = 0; c < (int)MG_COUNT(leaves); c++) dir_add(leaves[c], false, d);
                free(h);
                free(g);
                return d;
            }
            if (!strcmp(after, "/cpufreq") || !strcmp(after, "/cpufreq/")) {
                static const char *const leaves[] = { "cpuinfo_max_freq", "cpuinfo_min_freq", "scaling_cur_freq", "scaling_max_freq",
                                                      "scaling_min_freq", "scaling_governor" };
                for (c = 0; c < (int)MG_COUNT(leaves); c++) dir_add(leaves[c], false, d);
                free(h);
                free(g);
                return d;
            }
        }
    }
    /* (A folder of the phone's own holds no named pipe, and asking its owner for sizes costs more: names alone.) */
    if (h && !mg_path_is_foreign(h)) {
        dir_listing l;
        l.d = d;
        l.g = g;
        listed = mg_path_list_stat(h, dir_add_stat, &l, &err);
    } else {
        listed = h && mg_path_list(h, dir_add, d, &err);
    }
    free(h);
    /* A directory that is only the way to a mount has no folder of the host's to list, and is one all the same. */
    if (!listed && !leads_to_mount(g)) {
        u32 n;
        for (n = 0; n < d->count; n++) free(d->names[n]);
        free(d->names);
        free(d->types);
        free(d);
        free(g);
        mg_set_errno(has_host ? mg_errno_of(err) : GE_NOENT);
        return NULL;
    }
    /* What is mounted below it is in it, whether or not the host's folder has an entry of that name. */
    glen = strlen(g);
    any_case = !strncmp(g, EXTERNAL, EXTERNAL_LEN) && (!g[EXTERNAL_LEN] || g[EXTERNAL_LEN] == '/');
    if (apps_part_of(g)) others_mount();
    for (k = 0; k < g_nmounts; k++) {
        const mount *m = MOUNT_AT(k);
        if (m->glen <= glen || (glen > 1 && m->guest[glen] != '/') || !mount_same(m, g, glen)) continue;
        /* (A link is a folder, and asking whether it is costs a call to whoever owns it.) */
        dir_add_mounted(d, g, m->guest, m->link ? NULL : m->host, any_case);
    }
    for (i = 0; i < MG_COUNT(k_aliases); i++) {
        const char *a = k_aliases[i].path;
        if (!k_aliases[i].listed || strlen(a) <= glen || (glen > 1 && a[glen] != '/') || strncmp(a, g, glen)) continue;
        dir_add_mounted(d, g, a, NULL, false);
    }
    free(g);
    return d;
}

/* A directory listed, with the whole path it was opened by kept for dirfd (g_dirfd). */
static g_dir *g_opendir(const char *path)
{
    g_dir *d = g_opendir_listed(path);
    if (d) d->path = normalize(path);
    return d;
}

static g_dir *g_fdopendir(int fd)
{
    gobj *o = fd_get(fd);
    g_dir *d = NULL;
    if (o && o->path) d = g_opendir(o->path);
    else mg_set_errno(GE_BADF);
    if (o) fd_put(o);
    if (d) d->fd = fd;
    return d;
}

static g_dirent *g_readdir(g_dir *d)
{
    if (!d || d->at >= d->count) return NULL;
    memset(&d->ent, 0, sizeof(d->ent));
    d->ent.d_ino = path_hash(d->names[d->at]);
    d->ent.d_off = d->at + 1;
    d->ent.d_reclen = sizeof(g_dirent);
    d->ent.d_type = d->types[d->at];
    mg_strlcpy(d->ent.d_name, d->names[d->at], sizeof(d->ent.d_name));
    d->at++;
    return &d->ent;
}

static int g_readdir_r(g_dir *d, g_dirent *entry, g_dirent **result)
{
    g_dirent *e = g_readdir(d);
    if (!e) {
        *result = NULL;
        return 0;
    }
    *entry = *e;
    *result = entry;
    return 0;
}

static int g_closedir(g_dir *d)
{
    u32 i;
    if (!d) return -1;
    if (d->fd >= 0) g_close(d->fd);
    free(d->path);
    for (i = 0; i < d->count; i++) free(d->names[i]);
    free(d->names);
    free(d->types);
    free(d);
    return 0;
}

/*
 * getdents64: a directory's entries from a descriptor of it, in the kernel's records (struct linux_dirent64: d_ino, d_off,
 * d_reclen, d_type, then the name and its NUL, each record 8-byte aligned), from where the last call left off, as many as
 * fit; 0 at the end. Go's os package reads a directory so, by number (os.ReadDir: Psiphon's, in WhatsApp's libgojni.so).
 * The listing is made again for each call, as opendir makes it.
 */
static gssize g_getdents64(int fd, void *buf, size_t size)
{
    gobj *o = fd_get(fd);
    g_dir *d;
    u32 used = 0, count = mg_rw_count(size);
    bool more;
    if (!o) {
        mg_set_errno(GE_BADF);
        return -1;
    }
    if (o->type != OBJ_DIRFD || !o->path) {
        fd_put(o);
        mg_set_errno(GE_NOTDIR);
        return -1;
    }
    d = g_opendir(o->path);
    if (!d) {
        fd_put(o);
        return -1;
    }
    d->at = o->pos < d->count ? (u32)o->pos : d->count;
    while (d->at < d->count) {
        const char *name = d->names[d->at];
        size_t len = strlen(name);
        u32 reclen = (u32)MG_ALIGN_UP(19 + len + 1, 8);
        u8 *rec = (u8 *)buf + used;
        u64 ino = path_hash(name);
        i64 off = (i64)d->at + 1;
        u16 rl = (u16)reclen;
        if (used + reclen > count) break;
        memset(rec, 0, reclen);
        memcpy(rec, &ino, 8);
        memcpy(rec + 8, &off, 8);
        memcpy(rec + 16, &rl, 2);
        rec[18] = d->types[d->at];
        memcpy(rec + 19, name, len + 1);
        used += reclen;
        d->at++;
    }
    more = d->at < d->count;
    o->pos = d->at;
    g_closedir(d);
    fd_put(o);
    if (!used && more) {
        mg_set_errno(GE_INVAL);          /* not even one fits */
        return -1;
    }
    return (gssize)used;
}

static void g_rewinddir(g_dir *d) { if (d) d->at = 0; }
static long g_telldir(g_dir *d) { return d ? (long)d->at : -1; }
static void g_seekdir(g_dir *d, long at) { if (d && at >= 0 && (u32)at <= d->count) d->at = (u32)at; }
/*
 * dirfd: the directory's descriptor, as bionic's DIR holds one from its opendir -- here opened at the first call (read-only,
 * O_DIRECTORY, close-on-exec), by the whole path the listing was made from, and closed by closedir; fdopendir's own. Rust's
 * std reads an entry's metadata by fstatat(dirfd(dir), name) (fs::read_dir's DirEntry::metadata), and this said EOPNOTSUPP:
 * AnkiDroid's media sync (its Rust backend) failed at once with "Operation not supported on transport endpoint (os error
 * 95)" (compatibility report #128, 0.1.0.880).
 */
static int g_dirfd(g_dir *d)
{
    if (!d) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    if (d->fd < 0) {
        if (!d->path) {
            mg_set_errno(GE_NOENT);
            return -1;
        }
        d->fd = g_open(d->path, G_O_DIRECTORY | G_O_CLOEXEC, 0);
    }
    return d->fd;
}

static int g_scandir(const char *path, g_dirent ***out, mg_addr filter, mg_addr compare)
{
    g_dir *d = g_opendir(path);
    g_dirent **list = NULL, *e;
    int n = 0, cap = 0, i, j;
    if (!d) return -1;
    while ((e = g_readdir(d)) != NULL) {
        g_dirent *copy;
        if (filter && !MG_GFN(int (*)(const g_dirent *), filter)(e)) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            list = (g_dirent **)mg_g_realloc(list, sizeof(g_dirent *) * (size_t)cap);
        }
        copy = (g_dirent *)mg_g_malloc(sizeof(g_dirent));
        *copy = *e;
        list[n++] = copy;
    }
    g_closedir(d);
    if (compare) {
        for (i = 1; i < n; i++) {
            g_dirent *key = list[i];
            for (j = i - 1; j >= 0 && MG_GFN(int (*)(const g_dirent **, const g_dirent **), compare)((const g_dirent **)&list[j], (const g_dirent **)&key) > 0; j--)
                list[j + 1] = list[j];
            list[j + 1] = key;
        }
    }
    *out = list;
    return n;
}

/* scandirat: scandir of the directory relative to `dirfd`, as openat takes it (bionic has it, Android 9 exports it). */
static int g_scandirat(int dirfd, const char *path, g_dirent ***out, mg_addr filter, mg_addr compare)
{
    char *full = path_at(dirfd, path);
    int r = full ? g_scandir(full, out, filter, compare) : -1;
    free(full);
    return r;
}

static int g_alphasort(const g_dirent **a, const g_dirent **b) { return strcmp((*a)->d_name, (*b)->d_name); }

/*
 * ftw and nftw: every file below a path told to the caller's function, with its stat and what it is, until the function
 * answers something other than 0, which is then the walk's result (bionic's ftw.cpp over its fts). What a file is, as
 * bionic's <ftw.h> numbers it: 0 a file (FTW_F), 1 a directory, told before what is in it (FTW_D), 2 a directory that
 * cannot be read, told once (FTW_DNR), 3 a directory told after what is in it (FTW_DP: nftw with FTW_DEPTH, 4), 4 a
 * name stat failed on (FTW_NS). nftw's function is also given where the name starts in the path and how deep it lies
 * below the path walked (struct FTW: base, level). The path is the one given with the names appended, "." and ".."
 * left out, a directory's entries all read before the first is told: a function may remove what it is told (which is
 * what the walk is mostly for: libkv_storage.so, Discord's key-value store, imports nftw). There are no links here to
 * follow or not (FTW_PHYS, 1) and one file system (FTW_MOUNT, 2); with FTW_CHDIR (8) the working directory is each
 * directory's while its entries are told, and what it was again once they are. As bionic: no descriptors allowed is
 * EINVAL, a path that is not there fails with stat's error and nothing is told.
 */
typedef struct g_ftw {
    int base, level;
} g_ftw;
enum { G_FTW_F = 0, G_FTW_D = 1, G_FTW_DNR = 2, G_FTW_DP = 3, G_FTW_NS = 4, G_FTW_DEPTH = 4, G_FTW_CHDIR = 8 };

typedef struct ftw_walk {
    mg_addr fn;
    bool nftw;
    int flags;
    char *path;         /* the path being told, grown as the walk goes down */
    size_t cap;
} ftw_walk;

static int ftw_tell(ftw_walk *w, const g_stat *st, int what, int base, int level)
{
    if (w->nftw) {
        g_ftw f;
        f.base = base;
        f.level = level;
        return MG_GFN(int (*)(const char *, const g_stat *, int, g_ftw *), w->fn)(w->path, st, what, &f);
    }
    return MG_GFN(int (*)(const char *, const g_stat *, int), w->fn)(w->path, st, what);
}

/* The file at w->path (its first `len` characters; the name from `base`), and for a directory what is below it. */
static int ftw_visit(ftw_walk *w, size_t len, int base, int level)
{
    g_stat st;
    g_dir *d;
    char *from = NULL;
    size_t at;
    u32 i;
    int r = 0;
    bool depth = w->nftw && (w->flags & G_FTW_DEPTH), chdir_ = w->nftw && (w->flags & G_FTW_CHDIR);
    memset(&st, 0, sizeof(st));
    if (g_stat_path(w->path, &st) != 0) return ftw_tell(w, &st, G_FTW_NS, base, level);
    if (!(st.st_mode & G_S_IFDIR)) return ftw_tell(w, &st, G_FTW_F, base, level);
    d = g_opendir(w->path);
    if (!d) return ftw_tell(w, &st, G_FTW_DNR, base, level);
    if (!depth) r = ftw_tell(w, &st, G_FTW_D, base, level);
    if (!r && chdir_) {
        from = mg_strdup(g_cwd);
        g_chdir(w->path);
    }
    /* (A path that ends in a slash, the root's, takes the names as they are.) */
    at = len && w->path[len - 1] == '/' ? len : len + 1;
    for (i = 0; !r && i < d->count; i++) {
        const char *name = d->names[i];
        size_t n = strlen(name);
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (at + n + 1 > w->cap) {
            w->cap = (at + n + 1) * 2;
            w->path = (char *)mg_realloc(w->path, w->cap);
        }
        w->path[at - 1] = '/';
        memcpy(w->path + at, name, n + 1);
        r = ftw_visit(w, at + n, (int)at, level + 1);
    }
    g_closedir(d);
    w->path[len] = 0;
    /* (Back where the directory was entered from, which is where fts is when it tells a directory left.) */
    if (from) {
        mg_strlcpy(g_cwd, from, sizeof(g_cwd));
        free(from);
    }
    if (!r && depth) r = ftw_tell(w, &st, G_FTW_DP, base, level);
    return r;
}

static int ftw_walk_path(const char *path, mg_addr fn, int nfds, int flags, bool nftw)
{
    ftw_walk w;
    g_stat st;
    const char *slash;
    size_t len;
    int r;
    if (nfds < 1) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    if (g_stat_path(path, &st) != 0) return -1;
    len = strlen(path);
    w.fn = fn;
    w.nftw = nftw;
    w.flags = flags;
    w.cap = len + 256;
    w.path = (char *)mg_alloc(w.cap);
    memcpy(w.path, path, len + 1);
    /* The path's own name starts after its last slash, as fts has it; "/" is its whole name. */
    slash = strrchr(path, '/');
    r = ftw_visit(&w, len, slash && (slash != path || slash[1]) ? (int)(slash + 1 - path) : 0, 0);
    free(w.path);
    return r;
}

static int g_ftw_fn(const char *path, mg_addr fn, int nfds) { return ftw_walk_path(path, fn, nfds, 0, false); }
static int g_nftw(const char *path, mg_addr fn, int nfds, int flags) { return ftw_walk_path(path, fn, nfds, flags, true); }

/* ----------------------------------------------------- pipes and eventfds */

static int g_pipe2(int fds[2], int flags)
{
    pipe_buf *p = (pipe_buf *)mg_alloc(sizeof(*p));
    gobj *r = (gobj *)mg_alloc(sizeof(*r)), *w = (gobj *)mg_alloc(sizeof(*w));
    p->readers = p->writers = 1;
    r->type = OBJ_PIPE_R;
    w->type = OBJ_PIPE_W;
    r->refs = w->refs = 1;
    r->pipe = w->pipe = p;
    r->flags = flags & G_O_NONBLOCK;
    w->flags = (flags & G_O_NONBLOCK) | 1;
    fds[0] = fd_new(r);
    fds[1] = fd_new(w);
    if (fds[0] < 0 || fds[1] < 0) {
        if (fds[0] >= 0) g_close(fds[0]);
        else free(r);
        if (fds[1] >= 0) g_close(fds[1]);
        else free(w);
        return -1;
    }
    return 0;
}

static int g_pipe(int fds[2]) { return g_pipe2(fds, 0); }

/* ------------------------------------------------------------ named pipes */

/*
 * Named pipes, as mkfifo makes them on Linux. Realm makes one beside each database for each of its interprocess condition
 * variables (<file>.<name>.cv, or realm_<hash>.cv in the folder the app names for them, files/.realm.temp) and one more for
 * its notifier (<file>.note), opens each O_RDWR, writes a byte to wake a waiter and reads it back, polls them and has its
 * notifier's in an epoll set, edge-triggered. mkfifo was EPERM here: Realm tried its own folder and then the fallback, and
 * threw "Failed to create fifo at '.../files/.realm.temp/realm_945648905.cv': Operation not permitted" from
 * Realm.getDefaultInstance -- Friendly For Twitter (and every app on Realm) ended at its first screen (825, the HP Elite x3).
 *
 * The node is a file on the host that says it is one (FIFO_MARK, its whole content): it is there after the process ends, as
 * a node is, goes with unlink and rename as any file does, and stat, lstat and readdir say S_IFIFO and DT_FIFO of it, with
 * no size. Nothing reads or writes its bytes. Opened, it is an end of a pipe of the process's (OBJ_FIFO), one per node for as
 * long as an end of it is open (g_fifos), its bytes gone with its last end: every descriptor of the name shares it. An app
 * is one process here, so another process never meets it; Android's are other apps', which have other folders.
 *
 * An open as Linux's fifo_open: O_RDWR never waits; O_RDONLY waits for a writer, and O_WRONLY for a reader, unless
 * O_NONBLOCK, with which a write-only open finds ENXIO where nobody reads. A handler that did not ask for SA_RESTART ends the
 * wait with EINTR. Then read, write, poll, select, epoll, FIONREAD and fcntl as on any pipe: EOF where nobody writes, EAGAIN
 * where it is empty and the end does not block, EPIPE where nobody reads.
 *
 * Not on the shared storage, which takes no special file on Android either (sdcardfs and FUSE: EPERM), nor in a folder of
 * the phone's own: Realm then puts them in its fallback folder, as it does there.
 */
/* Whether the host's file `h`, of `size` bytes, is a named pipe's node: read only when the size is the mark's. */
static bool fifo_marked(const char *h, u64 size)
{
    size_t n = 0;
    u8 *bytes;
    bool yes;
    if (size != FIFO_MARK_LEN || !h || mg_path_is_foreign(h)) return false;
    bytes = mg_file_read_all(h, &n);
    yes = bytes && n == FIFO_MARK_LEN && !memcmp(bytes, FIFO_MARK, n);
    free(bytes);
    return yes;
}

/* With the lock held: until the count `opens` changes (another end opened), or a handler that did not ask for SA_RESTART runs (EINTR). */
static int fifo_wait(gobj *o, const volatile u32 *opens)
{
    u32 was = *opens;
    while (*opens == was) {
        if (io_wait_for(o, 0) == MG_FD_INTERRUPTED) return GE_INTR;
    }
    return 0;
}

/*
 * `o` (g_open's, its flags the open's) made an end of the pipe of the node whose file is `h`: 0, or the error, with `o` left
 * as no end of anything. May wait, as Linux's open of a FIFO does.
 */
static int fifo_open(gobj *o, const char *h)
{
    int acc = o->flags & G_O_ACCMODE, why = 0;
    bool nonblock = (o->flags & G_O_NONBLOCK) != 0, reads = acc != 1, writes = acc != 0;
    u32 ino = file_ino(h);
    fifo_node *n;
    pipe_buf *p, *gone = NULL;
    io_init();
    mg_lock_acquire(&g_io_lock);
    for (n = g_fifos; n && strcmp(n->host, h); n = n->next) {}
    /* (Nobody has it open, so nobody reads it.) */
    if (!n && acc == 1 && nonblock) {
        mg_lock_release(&g_io_lock);
        return GE_NXIO;
    }
    if (!n) {
        n = (fifo_node *)mg_alloc(sizeof(*n));
        n->host = mg_strdup(h);
        n->pipe = (pipe_buf *)mg_alloc(sizeof(*n->pipe));
        n->pipe->node = n;
        n->next = g_fifos;
        g_fifos = n;
    }
    p = n->pipe;
    if (acc == 1 && nonblock && !p->readers) {
        mg_lock_release(&g_io_lock);
        return GE_NXIO;
    }
    o->type = OBJ_FIFO;
    o->pipe = p;
    o->ino = ino;
    if (reads) {
        p->readers++;
        p->r_opens++;
    }
    if (writes) {
        p->writers++;
        p->w_opens++;
    }
    /* Those that wait for this end -- an open of the other, a poll of either -- look again. */
    wake_for(o);
    if (!writes && !p->writers) {
        if (nonblock) o->fifo_seen = p->w_opens;
        else why = fifo_wait(o, &p->w_opens);
    } else if (!reads && !p->readers) {
        why = fifo_wait(o, &p->r_opens);
    }
    if (why) {
        if (reads) p->readers--;
        if (writes) p->writers--;
        if (!p->readers && !p->writers) {
            if (p->node) fifo_node_drop(p->node);
            gone = p;
        }
        wake_for(o);
        o->type = 0;
        o->pipe = NULL;
    }
    mg_lock_release(&g_io_lock);
    free(gone);
    return why;
}

/* The node at the host path `h` gone (unlink): an end open now keeps its pipe; an open of a node made there anew gets another. */
static void fifo_unlinked(const char *h)
{
    fifo_node *n;
    if (!g_fifos) return;
    mg_lock_acquire(&g_io_lock);
    for (n = g_fifos; n && strcmp(n->host, h); n = n->next) {}
    if (n) fifo_node_drop(n);
    mg_lock_release(&g_io_lock);
}

/* The host path `a` renamed to `b`: a node at `b` is gone, and the nodes at `a` and below it are under `b` now. */
static void fifo_renamed(const char *a, const char *b)
{
    size_t len = strlen(a);
    fifo_node *n, *next;
    if (!g_fifos || !strcmp(a, b)) return;
    mg_lock_acquire(&g_io_lock);
    for (n = g_fifos; n; n = next) {
        next = n->next;
        if (!strcmp(n->host, b)) fifo_node_drop(n);
    }
    for (n = g_fifos; n; n = n->next) {
        if (!strncmp(n->host, a, len) && (n->host[len] == 0 || n->host[len] == '/' || n->host[len] == '\\')) {
            char *moved = mg_sprintf("%s%s", b, n->host + len);
            free(n->host);
            n->host = moved;
        }
    }
    mg_lock_release(&g_io_lock);
}

/* An *at call's path: `path` itself where it is absolute or `dirfd` is AT_FDCWD, else joined to that directory's (malloc'd); NULL with EBADF. */
static char *path_at(int dirfd, const char *path)
{
    gobj *d;
    char *full;
    if (dirfd == -100 || !path || path[0] == '/') return mg_strdup(path ? path : "");
    d = fd_get(dirfd);
    if (!d || !d->path) {
        if (d) fd_put(d);
        mg_set_errno(GE_BADF);
        return NULL;
    }
    full = mg_sprintf("%s/%s", d->path, path);
    fd_put(d);
    return full;
}

/*
 * mknod: a named pipe (S_IFIFO, as mkfifo asks: 32-bit ARM's bionic before Android 5 had mkfifo inline, as mknod, and Realm's
 * librealm-jni.so calls mknod so), or an empty file (S_IFREG, or no type). A device, a directory or a socket is not an app's to
 * make (EPERM, as Linux says without CAP_MKNOD). The permissions are the app's umask's, as every file's here. EEXIST where
 * anything is at the path.
 */
static int make_node(const char *path, unsigned mode)
{
    unsigned type = mode & 0170000u;
    char *g, *h = NULL;
    int why = 0, err = 0;
    if (!path || !*path) {
        mg_set_errno(GE_NOENT);
        return -1;
    }
    if (type && type != G_S_IFREG && type != G_S_IFIFO) {
        mg_set_errno(GE_PERM);
        return -1;
    }
    g = normalize(path);
    why = fixed_name(g, GE_EXIST);
    if (!why && type == G_S_IFIFO && !strncmp(g, "/storage/", 9)) why = GE_PERM;
    if (!why) {
        h = host_of_normal(g);
        if (!h) {
            g_stat st;
            why = g_stat_path(g, &st) == 0 ? GE_EXIST : GE_ACCES;
        } else if (type == G_S_IFIFO && mg_path_is_foreign(h)) {
            why = GE_PERM;
        }
    }
    if (!why) {
        mg_file *f = mg_file_open(h, MG_O_WRITE | MG_O_CREATE | MG_O_EXCL, &err);
        if (!f) {
            why = mg_errno_of(err);
        } else {
            if (type == G_S_IFIFO) {
                i64 put = mg_file_write(f, FIFO_MARK, FIFO_MARK_LEN, &err);
                if (put != (i64)FIFO_MARK_LEN) why = put < 0 ? mg_errno_of(err) : GE_NOSPC;
            }
            mg_file_close(f);
            if (why) mg_path_remove(h, NULL);
            else exec_set(h, false);
        }
    }
    if (!why && g_ino_watches) ino_path(g, G_IN_CREATE, 0, false);
    free(h);
    free(g);
    if (why) {
        mg_set_errno(why);
        return -1;
    }
    return 0;
}

/* (mode_t is 16 bits in 32-bit ARM's bionic, 32 elsewhere; dev_t means nothing for what may be made.) */
static int g_mknod(const char *path, unsigned mode, gulong dev) { (void)dev; return make_node(path, mode & 0177777u); }
static int g_mkfifo(const char *path, unsigned mode) { return make_node(path, (mode & 07777u) | G_S_IFIFO); }
static int g_mknodat(int dirfd, const char *path, unsigned mode, gulong dev)
{
    char *full = path_at(dirfd, path);
    int r;
    (void)dev;
    if (!full) return -1;
    r = make_node(full, mode & 0177777u);
    free(full);
    return r;
}
static int g_mkfifoat(int dirfd, const char *path, unsigned mode) { return g_mknodat(dirfd, path, (mode & 07777u) | G_S_IFIFO, 0); }

int mg_fd_shm_create(const char *name, u64 size)
{
    gobj *o;
    int fd;
    if (size > 0x40000000u) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    o = (gobj *)mg_alloc(sizeof(*o));
    o->type = OBJ_MEM;
    o->refs = 1;
    o->shm = true;
    o->shm_prot = 7;                                 /* PROT_READ | PROT_WRITE | PROT_EXEC */
    /* (Its pages are a section's, made for its size once they are needed: shm_resize, shm_section.) */
    if (!shm_resize(o, (size_t)size)) {
        free(o);
        return -1;
    }
    o->path = mg_sprintf("/dev/ashmem/%s", name ? name : "");
    o->flags = 2;                                    /* O_RDWR */
    fd = fd_new(o);
    if (fd < 0) obj_destroy(o);
    return fd;
}

int mg_fd_shm_set_prot(int fd, int prot)
{
    gobj *o = fd_get(fd);
    int r = -1;
    if (!o) mg_set_errno(GE_BADF);
    else if (o->type != OBJ_MEM || !o->shm) mg_set_errno(GE_INVAL);
    else if (prot & ~o->shm_prot & 7) mg_set_errno(GE_INVAL);          /* protection is only ever taken away, as ashmem's */
    else {
        o->shm_prot = prot & 7;
        r = 0;
    }
    if (o) fd_put(o);
    return r;
}

int mg_fd_shm_prot(int fd)
{
    gobj *o = fd_get(fd);
    int r = o && o->type == OBJ_MEM && o->shm ? o->shm_prot : -1;
    if (o) fd_put(o);
    return r;
}

bool mg_fd_shm_zero(int fd)
{
    gobj *o = fd_get(fd);
    bool r = o && o->type == OBJ_MEM && o->shm && !o->shm_written;
    if (o) fd_put(o);
    return r;
}

bool mg_fd_shm_named(int fd, const char *name)
{
    gobj *o = fd_get(fd);
    bool r = o && o->type == OBJ_MEM && o->shm && o->path && !strncmp(o->path, "/dev/ashmem/", 12) && !strcmp(o->path + 12, name);
    if (o) fd_put(o);
    return r;
}

char *mg_fd_shm_name(int fd)
{
    gobj *o = fd_get(fd);
    char *name = o && o->type == OBJ_MEM && o->shm && o->path && !strncmp(o->path, "/dev/ashmem/", 12) && o->path[12] ? mg_strdup(o->path + 12) : NULL;
    if (o) fd_put(o);
    return name;
}

i64 mg_fd_shm_size(int fd)
{
    gobj *o = fd_get(fd);
    i64 r = o && o->type == OBJ_MEM && o->shm ? (i64)o->mem_size : -1;
    if (o) fd_put(o);
    return r;
}

/*
 * memfd_create (API 30, and the system call before it): shared memory with a name. Flags other than MFD_CLOEXEC,
 * MFD_ALLOW_SEALING, MFD_NOEXEC_SEAL and MFD_EXEC are refused with EINVAL, as Linux refuses unknown ones (huge pages,
 * MFD_HUGETLB, are not had here), and so is a name longer than Linux's 249 bytes. Chrome's Mojo asks memfd_create("", ~0)
 * whether the kernel has it and CHECKs that the answer is EINVAL (or ENOSYS): the descriptor made there ended Chrome 158 as
 * its first channel started, "[FATAL:mojo/core/channel_linux.cc:947] Check failed: . : Success (0)" (packages 757, 759).
 */
static int g_memfd_create(const char *name, unsigned flags)
{
    int fd;
    if (!name) {
        mg_set_errno(GE_FAULT);
        return -1;
    }
    if ((flags & ~(0x1u | 0x2u | 0x8u | 0x10u)) || strlen(name) > 249) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    fd = mg_fd_shm_create(name, 0);
    if (fd >= 0 && (flags & 1)) g_cloexec[fd] = 1;   /* MFD_CLOEXEC */
    return fd;
}

/*
 * timerfd (Chromium's message pump keeps its delayed work in one; Linux 2.6.25, every Android): a descriptor that becomes
 * readable when its time comes, and reads as the count of expirations since the last read. The clocks it takes are
 * CLOCK_REALTIME, CLOCK_MONOTONIC and CLOCK_BOOTTIME (and their _ALARM kinds, which wake nothing here); every time is kept
 * on the monotonic clock, an absolute realtime one turned into it when set (a change of the wall clock afterwards does not
 * move it: TFD_TIMER_CANCEL_ON_SET is not done). Poll, select, epoll and the looper look again when an armed timer they
 * watch expires.
 */
typedef struct g_itimerspec {
    gtime interval_sec;
    glong interval_nsec;
    gtime value_sec;
    glong value_nsec;
} g_itimerspec;

static int g_timerfd_create(int clock, int flags)
{
    gobj *o;
    int fd;
    if ((clock != 0 && clock != 1 && clock != 7 && clock != 8 && clock != 9) || (flags & ~(G_O_NONBLOCK | 0x80000))) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    o = (gobj *)mg_alloc(sizeof(*o));
    o->type = OBJ_TIMER;
    o->refs = 1;
    o->timer_clock = clock;
    o->flags = 2 | (flags & G_O_NONBLOCK);
    fd = fd_new(o);
    if (fd < 0) free(o);
    else if (flags & 0x80000) g_cloexec[fd] = 1;     /* TFD_CLOEXEC */
    return fd;
}

/* What is left of an armed timer and its interval, as timerfd_gettime gives them. Called with the lock held. */
static void timer_left(gobj *o, g_itimerspec *out)
{
    u64 now = mg_time_monotonic_ns(), left = o->timer_next ? (o->timer_next > now ? o->timer_next - now : 1) : 0;
    out->interval_sec = (gtime)(o->timer_interval / 1000000000ull);
    out->interval_nsec = (glong)(o->timer_interval % 1000000000ull);
    out->value_sec = (gtime)(left / 1000000000ull);
    out->value_nsec = (glong)(left % 1000000000ull);
}

/* The timer a descriptor is, held; NULL with EBADF or EINVAL. */
static gobj *timer_of(int fd)
{
    gobj *o = fd_get(fd);
    if (!o) {
        mg_set_errno(GE_BADF);
        return NULL;
    }
    if (o->type != OBJ_TIMER) {
        fd_put(o);
        mg_set_errno(GE_INVAL);
        return NULL;
    }
    return o;
}

static int g_timerfd_settime(int fd, int flags, const g_itimerspec *set, g_itimerspec *old)
{
    gobj *o;
    u64 value, now;
    if (!set || set->value_sec < 0 || set->value_nsec < 0 || set->value_nsec >= 1000000000 || set->interval_sec < 0 || set->interval_nsec < 0 ||
        set->interval_nsec >= 1000000000) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    o = timer_of(fd);
    if (!o) return -1;
    mg_lock_acquire(&g_io_lock);
    timer_catch_up(o);
    if (old) timer_left(o, old);
    value = (u64)set->value_sec * 1000000000ull + (u64)set->value_nsec;
    o->timer_interval = (u64)set->interval_sec * 1000000000ull + (u64)set->interval_nsec;
    o->timer_ticks = 0;
    now = mg_time_monotonic_ns();
    if (!value) {
        o->timer_next = 0;                           /* disarmed */
    } else if (flags & 1) {
        /* TFD_TIMER_ABSTIME: a time on the timer's own clock; one already past expires at once. */
        u64 clock_now = o->timer_clock == 0 || o->timer_clock == 8 ? mg_time_realtime_ns() : now;
        o->timer_next = value > clock_now ? now + (value - clock_now) : now;
    } else {
        o->timer_next = now + value;
    }
    /* Whoever waits on it works out again when to look. */
    wake_for(o);
    mg_lock_release(&g_io_lock);
    fd_put(o);
    return 0;
}

static int g_timerfd_gettime(int fd, g_itimerspec *cur)
{
    gobj *o = timer_of(fd);
    if (!o) return -1;
    mg_lock_acquire(&g_io_lock);
    timer_catch_up(o);
    if (cur) timer_left(o, cur);
    mg_lock_release(&g_io_lock);
    fd_put(o);
    return 0;
}

int mg_fd_timer(void) { return g_timerfd_create(1, G_O_NONBLOCK | 0x80000); }

int mg_fd_timer_at(int fd, u64 when_ns)
{
    g_itimerspec t;
    memset(&t, 0, sizeof(t));
    t.value_sec = (gtime)(when_ns / 1000000000ull);
    t.value_nsec = (glong)(when_ns % 1000000000ull);
    return g_timerfd_settime(fd, 1, &t, NULL);       /* TFD_TIMER_ABSTIME; 0 disarms */
}

int mg_fd_eventfd(unsigned initial, int flags)
{
    gobj *o = (gobj *)mg_alloc(sizeof(*o));
    int fd;
    o->type = OBJ_EVENT;
    o->refs = 1;
    o->counter = initial;
    o->semaphore = (flags & 1) != 0;                 /* EFD_SEMAPHORE */
    o->flags = 2 | (flags & G_O_NONBLOCK);
    fd = fd_new(o);
    if (fd < 0) free(o);
    return fd;
}

/* --------------------------------------------------------------- signalfd */

/*
 * signalfd (Linux 2.6.22, every Android): a descriptor that reads the signals of its mask that wait -- the reading thread's
 * and the process's, as Linux's dequeue_signal takes them -- as struct signalfd_siginfo records of 128 bytes, each taken off
 * as a handler's run would take it: as many whole records as fit, EINVAL when not one fits, EAGAIN with SFD_NONBLOCK when
 * none waits, else a wait until one comes. Poll, select and epoll find it readable while one of its signals waits for the
 * thread that looks or for the process. A signal waits so only where it is blocked: a thread that blocks it, and an app that
 * sends it to itself with kill while it blocks it (bionic/mg_libc_misc.c, "signals"); nothing comes from the system.
 * signalfd(-1, ...) makes one (SFD_NONBLOCK, SFD_CLOEXEC; any other flag EINVAL); signalfd(fd, ...) of one changes its mask
 * (EINVAL for a descriptor that is no signalfd). SIGKILL and SIGSTOP in a mask are left out, as Linux leaves them.
 * Apple's libdispatch imports it (Apple Music's libdispatch.so: "1 imports are not provided: signalfd", 0.1.0.826) for its
 * signal sources, whose signals it blocks and reads through one.
 */
#define G_SFD_NONBLOCK G_O_NONBLOCK
#define G_SFD_CLOEXEC G_O_CLOEXEC

/* Whoever waits on a signalfd looks again: a signal it may read has come (mg_libc_misc.c). */
void mg_fd_signals_changed(void)
{
    io_init();
    mg_lock_acquire(&g_io_lock);
    {
        io_waiter *w;
        int i;
        for (w = g_waiters; w; w = w->next) {
            bool hit = w->all;
            for (i = 0; !hit && i < w->nwatch; i++) hit = w->watch[i] == (const void *)&g_signalfd_key;
            if (hit) mg_cond_signal(w->cond);
        }
    }
    mg_lock_release(&g_io_lock);
}

static int signalfd_set(int fd, u64 mask, int flags)
{
    gobj *o;
    int nfd;
    mask &= ~((1ull << 8) | (1ull << 18));           /* SIGKILL, SIGSTOP */
    if (flags & ~(G_SFD_NONBLOCK | G_SFD_CLOEXEC)) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    if (fd != -1) {
        o = fd_get(fd);
        if (!o) {
            mg_set_errno(GE_BADF);
            return -1;
        }
        if (o->type != OBJ_SIGNAL) {
            fd_put(o);
            mg_set_errno(GE_INVAL);
            return -1;
        }
        mg_lock_acquire(&g_io_lock);
        mg_signalfd_watch(o->sig_mask, mask);
        o->sig_mask = mask;
        wake_for(o);
        mg_lock_release(&g_io_lock);
        fd_put(o);
        return fd;
    }
    o = (gobj *)mg_alloc(sizeof(*o));
    o->type = OBJ_SIGNAL;
    o->refs = 1;
    o->sig_mask = mask;
    o->flags = 2 | (flags & G_SFD_NONBLOCK);
    mg_signalfd_watch(0, mask);
    nfd = fd_new(o);
    if (nfd < 0) {
        mg_signalfd_watch(mask, 0);
        free(o);
    } else if (flags & G_SFD_CLOEXEC) {
        g_cloexec[nfd] = 1;
    }
    return nfd;
}

/* bionic's signalfd: its sigset_t is an unsigned long, signals 1 to 32 on the 32-bit ABIs and 1 to 64 on the 64-bit ones. */
static int g_signalfd(int fd, const gulong *mask, int flags)
{
    if (!mask) {
        mg_set_errno(GE_FAULT);
        return -1;
    }
    return signalfd_set(fd, (u64)*mask, flags);
}

/* The system call, signalfd4 (and signalfd, with no flags): the kernel's set of 64 signals, its size given (8). */
int mg_fd_signalfd4(int fd, const void *mask, size_t size, int flags)
{
    u64 set;
    if (size != 8) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    if (!mask) {
        mg_set_errno(GE_FAULT);
        return -1;
    }
    memcpy(&set, mask, 8);
    return signalfd_set(fd, set, flags);
}

static i32 signalfd_read(gobj *o, void *buf, u32 n)
{
    u32 got = 0;
    if (n < 128) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    mg_lock_acquire(&g_io_lock);
    for (;;) {
        while (got + 128 <= n) {
            /* struct signalfd_siginfo: ssi_signo, ssi_errno, ssi_code, ssi_pid, ssi_uid first, the rest 0 here. */
            i32 info[4];
            u8 *r = (u8 *)buf + got;
            if (!mg_signal_take(o->sig_mask, info)) break;
            memset(r, 0, 128);
            memcpy(r, &info[0], 4);
            memcpy(r + 8, &info[1], 12);
            got += 128;
        }
        if (got) break;
        if (o->flags & G_O_NONBLOCK) {
            mg_lock_release(&g_io_lock);
            mg_set_errno(GE_AGAIN);
            return -1;
        }
        /* (A handler that did not ask for SA_RESTART ends the wait with EINTR; one that did, the read goes on.) */
        if (io_wait_for(o, 0) == MG_FD_INTERRUPTED) {
            mg_lock_release(&g_io_lock);
            mg_set_errno(GE_INTR);
            return -1;
        }
    }
    mg_lock_release(&g_io_lock);
    return (i32)got;
}

/* ---------------------------------------------------------------- inotify */

/*
 * inotify: watches on files and directories, and the events of what the app's own calls do to them. Every file call of its
 * code comes through here, its Java's (libcore's natives) as much as its native libraries', so what one thread of the app
 * writes and closes another is told of, as on Linux; what another process changes (another app, in the shared storage) is
 * not seen. A watch is of a path, not of an inode: a file moved takes its watches with it (IN_MOVE_SELF), one removed ends
 * them (IN_DELETE_SELF, then IN_IGNORED, at the unlink and not at the last close). Events are queued as Linux queues them:
 * one the same as the last one unread is not queued again, and past 16384 one IN_Q_OVERFLOW stands for the rest. A read
 * gives as many whole records as fit (struct inotify_event, the name padded to 16 bytes), EINVAL when not even the first
 * does, and waits for one unless the descriptor does not block; poll, select, epoll and FIONREAD see them.
 *
 * Firebase Cloud Messaging's C++ library (Jetpack Joyride's libmortargame.so, Firebase C++ SDK) reads the messages its Java
 * side writes into a file of the app's on a thread of its own, which waits in inotify for that file's IN_CLOSE_WRITE, and
 * asserts that inotify_init gave it a descriptor: with ENOSYS here every start ended in abort() ten seconds in, as its
 * messaging started ("F/firebase: file_descriptor >= 0", 0.1.0.681).
 */
typedef struct ino_event {
    struct ino_event *next;
    i32 wd;
    u32 mask, cookie, len;             /* len: the name's bytes in the record, its NUL and padding with it (0: none) */
    char name[1];
} ino_event;

typedef struct ino_watch {
    struct ino_watch *next;
    i32 wd;
    u32 mask;
    bool dir;
    char *path;                        /* normalized, as the file calls name what they do */
} ino_watch;

#define INO_QUEUE_MAX 16384u            /* Linux's /proc/sys/fs/inotify/max_queued_events */

static gobj *g_inotify;                /* every inotify there is, under the descriptors' lock */
static volatile i32 g_ino_cookie;      /* what ties a move's two events together */

/* An event queued for an inotify, with the lock held, its readers woken. */
static void ino_queue(gobj *o, i32 wd, u32 mask, u32 cookie, const char *name)
{
    ino_event *e, *last = o->ino_last;
    size_t n = name && *name ? strlen(name) : 0;
    if (last && last->wd == wd && last->mask == mask && last->cookie == cookie && !strcmp(last->name, n ? name : "")) return;
    if (o->ino_count >= INO_QUEUE_MAX) {
        if (last && last->mask == G_IN_Q_OVERFLOW) return;
        wd = -1;
        mask = G_IN_Q_OVERFLOW;
        cookie = 0;
        n = 0;
    }
    e = (ino_event *)mg_alloc(sizeof(*e) + n);
    e->wd = wd;
    e->mask = mask;
    e->cookie = cookie;
    e->len = n ? (u32)((n + 1 + 15) & ~(size_t)15) : 0;
    if (n) memcpy(e->name, name, n);
    if (last) last->next = e;
    else o->ino_first = e;
    o->ino_last = e;
    o->ino_count++;
    o->ino_bytes += 16 + e->len;
    wake_for(o);
}

/* A watch ended, with the lock held: taken off its inotify, which reads IN_IGNORED for it. */
static void ino_drop(gobj *o, ino_watch **at)
{
    ino_watch *w = *at;
    *at = w->next;
    ino_queue(o, w->wd, G_IN_IGNORED, 0, NULL);
    free(w->path);
    free(w);
    mg_atomic_add(&g_ino_watches, -1);
}

/*
 * What happened to `g`, told to the watches on its directory (the events of an entry, with its name) unless `self_only`,
 * and then to those on it (the events of its own in `mask`), in that order, as Linux queues the two: each told what of it
 * its mask takes. IN_DELETE_SELF ends the watches on it whatever their masks; IN_ONESHOT one once it has told something.
 */
static void ino_tell(const char *g, u32 mask, u32 cookie, bool is_dir, bool self_only)
{
    const u32 self_events = G_IN_ACCESS | G_IN_MODIFY | G_IN_ATTRIB | G_IN_CLOSE_WRITE | G_IN_CLOSE_NOWRITE | G_IN_OPEN | G_IN_DELETE_SELF |
                            G_IN_MOVE_SELF;
    const u32 entry_events = G_IN_ACCESS | G_IN_MODIFY | G_IN_ATTRIB | G_IN_CLOSE_WRITE | G_IN_CLOSE_NOWRITE | G_IN_OPEN | G_IN_MOVED_FROM |
                             G_IN_MOVED_TO | G_IN_CREATE | G_IN_DELETE;
    const char *slash, *name;
    size_t dir_len;
    gobj *o;
    int pass;
    if (!g || !g_ino_watches || !(slash = strrchr(g, '/'))) return;
    name = slash + 1;
    dir_len = (size_t)(slash - g);
    mg_lock_acquire(&g_io_lock);
    for (o = g_inotify; o; o = o->ino_next) {
        for (pass = self_only ? 1 : 0; pass < 2; pass++) {
            ino_watch **at = &o->ino_watches;
            while (*at) {
                ino_watch *w = *at;
                bool self = pass == 1 && !strcmp(w->path, g);
                bool entry = pass == 0 && w->dir && *name &&
                             (dir_len ? strlen(w->path) == dir_len && !strncmp(w->path, g, dir_len) : !strcmp(w->path, "/"));
                u32 hit = self ? (mask & self_events) : entry ? (mask & entry_events) : 0, told = hit & w->mask;
                if (told) {
                    /* (IN_ISDIR says a directory is what the event is of; Linux leaves it off a watched object's going.) */
                    u32 isdir = is_dir && !(told & (G_IN_DELETE_SELF | G_IN_MOVE_SELF)) ? G_IN_ISDIR : 0;
                    ino_queue(o, w->wd, told | isdir, entry ? cookie : 0, entry ? name : NULL);
                }
                if ((self && (hit & G_IN_DELETE_SELF)) || (told && (w->mask & G_IN_ONESHOT))) {
                    ino_drop(o, at);
                    continue;
                }
                at = &w->next;
            }
        }
    }
    mg_lock_release(&g_io_lock);
}

static void ino_path(const char *g, u32 mask, u32 cookie, bool is_dir) { ino_tell(g, mask, cookie, is_dir, false); }
static void ino_self(const char *g, u32 mask, bool is_dir) { ino_tell(g, mask, 0, is_dir, true); }

/*
 * A name moved from `from` to `to`: the watches on what `to` named before, if it was replaced, told it is gone; the old
 * directory's IN_MOVED_FROM and the new one's IN_MOVED_TO, one cookie for the two; the moved object's own IN_MOVE_SELF; and
 * every watch on it, or on anything below it for a directory, on the new path from now on.
 */
static void ino_renamed(const char *from, const char *to, bool dir, bool replaced)
{
    u32 cookie = (u32)mg_atomic_add(&g_ino_cookie, 1);
    size_t n = strlen(from);
    gobj *o;
    if (replaced) ino_self(to, G_IN_DELETE_SELF, dir);
    ino_path(from, G_IN_MOVED_FROM, cookie, dir);
    ino_path(to, G_IN_MOVED_TO, cookie, dir);
    ino_self(from, G_IN_MOVE_SELF, dir);
    mg_lock_acquire(&g_io_lock);
    for (o = g_inotify; o; o = o->ino_next) {
        ino_watch *w;
        for (w = o->ino_watches; w; w = w->next) {
            if (strncmp(w->path, from, n) || (w->path[n] && (!dir || w->path[n] != '/'))) continue;
            {
                char *moved = mg_sprintf("%s%s", to, w->path + n);
                free(w->path);
                w->path = moved;
            }
        }
    }
    mg_lock_release(&g_io_lock);
}

/* An inotify's last descriptor closed: its watches and events go with it. Never called with the lock held. */
static void ino_destroy(gobj *o)
{
    gobj **p;
    mg_lock_acquire(&g_io_lock);
    for (p = &g_inotify; *p; p = &(*p)->ino_next) {
        if (*p == o) {
            *p = o->ino_next;
            break;
        }
    }
    while (o->ino_watches) {
        ino_watch *w = o->ino_watches;
        o->ino_watches = w->next;
        free(w->path);
        free(w);
        mg_atomic_add(&g_ino_watches, -1);
    }
    while (o->ino_first) {
        ino_event *e = o->ino_first;
        o->ino_first = e->next;
        free(e);
    }
    o->ino_last = NULL;
    mg_lock_release(&g_io_lock);
}

/* inotify_init1: IN_NONBLOCK and IN_CLOEXEC, which are O_NONBLOCK's and O_CLOEXEC's bits; any other flag is EINVAL. */
static int g_inotify_init1(int flags)
{
    gobj *o;
    int fd;
    if (flags & ~(G_O_NONBLOCK | G_O_CLOEXEC)) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    io_init();
    o = (gobj *)mg_alloc(sizeof(*o));
    o->type = OBJ_INOTIFY;
    o->refs = 1;
    o->flags = flags & G_O_NONBLOCK;                 /* O_RDONLY */
    o->ino_next_wd = 1;
    /* (Among them all before its descriptor is: another thread closing that number at once finds it to take off again.) */
    mg_lock_acquire(&g_io_lock);
    fd = fd_alloc_locked(o, 3);
    if (fd >= 0) {
        o->ino_next = g_inotify;
        g_inotify = o;
        g_cloexec[fd] = (flags & G_O_CLOEXEC) != 0;
    }
    mg_lock_release(&g_io_lock);
    if (fd < 0) {
        free(o);
        mg_set_errno(GE_MFILE);
    }
    return fd;
}

static int g_inotify_init(void) { return g_inotify_init1(0); }

/* The inotify a descriptor is, held; NULL with EBADF, or EINVAL for another kind of descriptor. */
static gobj *inotify_of(int fd)
{
    gobj *o = fd_get(fd);
    if (!o) {
        mg_set_errno(GE_BADF);
        return NULL;
    }
    if (o->type != OBJ_INOTIFY) {
        fd_put(o);
        mg_set_errno(GE_INVAL);
        return NULL;
    }
    return o;
}

/*
 * A watch on a path that is there (ENOENT), a directory where IN_ONLYDIR asks for one (ENOTDIR): its number, the same one
 * again for a path this inotify watches already, whose mask is then replaced, or added to with IN_MASK_ADD, or which
 * IN_MASK_CREATE refuses (EEXIST). A mask with no event in it is EINVAL, as are IN_MASK_ADD and IN_MASK_CREATE together.
 */
static int g_inotify_add_watch(int fd, const char *path, u32 mask)
{
    gobj *o;
    char *g, *h;
    bool there, dir = false;
    ino_watch *w;
    int wd = -1;
    mg_stat st;
    if (!(mask & G_IN_ALL_EVENTS) || ((mask & G_IN_MASK_ADD) && (mask & G_IN_MASK_CREATE))) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    if (!(o = inotify_of(fd))) return -1;
    if (!path || !*path) {
        fd_put(o);
        mg_set_errno(GE_NOENT);
        return -1;
    }
    g = normalize(path);
    h = host_of_normal(g);
    if (h) {
        there = mg_path_stat(h, &st, NULL);
        dir = there && st.is_dir;
    } else if (is_synthetic(g)) {
        size_t n = 0;
        char *text = synthetic(g, &n);
        there = text != NULL;
        free(text);
    } else {
        there = dir = leads_to_mount(g);
    }
    free(h);
    if (!there || ((mask & G_IN_ONLYDIR) && !dir)) {
        free(g);
        fd_put(o);
        mg_set_errno(!there ? GE_NOENT : GE_NOTDIR);
        return -1;
    }
    mg_lock_acquire(&g_io_lock);
    for (w = o->ino_watches; w && strcmp(w->path, g); w = w->next) {}
    if (w && (mask & G_IN_MASK_CREATE)) {
        mg_set_errno(GE_EXIST);
    } else if (w) {
        w->mask = (mask & G_IN_MASK_ADD) ? (w->mask | (mask & ~G_IN_MASK_ADD)) : mask;
        wd = w->wd;
    } else {
        w = (ino_watch *)mg_alloc(sizeof(*w));
        w->wd = wd = o->ino_next_wd++;
        w->mask = mask & ~(G_IN_MASK_ADD | G_IN_MASK_CREATE);
        w->dir = dir;
        w->path = g;
        g = NULL;
        w->next = o->ino_watches;
        o->ino_watches = w;
        mg_atomic_add(&g_ino_watches, 1);
    }
    mg_lock_release(&g_io_lock);
    free(g);
    fd_put(o);
    return wd;
}

static int g_inotify_rm_watch(int fd, int wd)
{
    gobj *o = inotify_of(fd);
    ino_watch **at;
    int r = -1;
    if (!o) return -1;
    mg_lock_acquire(&g_io_lock);
    for (at = &o->ino_watches; *at && (*at)->wd != wd; at = &(*at)->next) {}
    if (*at) {
        ino_drop(o, at);
        r = 0;
    } else {
        mg_set_errno(GE_INVAL);
    }
    mg_lock_release(&g_io_lock);
    fd_put(o);
    return r;
}

/* read() of an inotify: whole records, oldest first, as many as fit; with none queued, a wait unless it does not block. */
static i32 ino_read(gobj *o, void *buf, u32 n)
{
    u32 got = 0;
    mg_lock_acquire(&g_io_lock);
    while (!o->ino_first) {
        if (o->flags & G_O_NONBLOCK) {
            mg_lock_release(&g_io_lock);
            mg_set_errno(GE_AGAIN);
            return -1;
        }
        io_wait_for(o, 0);
    }
    while (o->ino_first && 16 + o->ino_first->len <= n - got) {
        ino_event *e = o->ino_first;
        u8 *p = (u8 *)buf + got;
        memcpy(p, &e->wd, 4);
        memcpy(p + 4, &e->mask, 4);
        memcpy(p + 8, &e->cookie, 4);
        memcpy(p + 12, &e->len, 4);
        if (e->len) {
            memset(p + 16, 0, e->len);
            memcpy(p + 16, e->name, strlen(e->name));
        }
        got += 16 + e->len;
        o->ino_first = e->next;
        if (!o->ino_first) o->ino_last = NULL;
        o->ino_count--;
        o->ino_bytes -= 16 + e->len;
        free(e);
    }
    mg_lock_release(&g_io_lock);
    if (!got) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    return (i32)got;
}

static int g_dup_at(int fd, int at_least, bool cloexec)
{
    gobj *o = fd_get(fd);
    int nfd;
    if (!o) {
        mg_set_errno(GE_BADF);
        return -1;
    }
    mg_lock_acquire(&g_io_lock);
    nfd = fd_alloc_locked(o, at_least);
    if (nfd >= 0) g_cloexec[nfd] = cloexec;
    mg_lock_release(&g_io_lock);
    if (nfd < 0) {
        fd_put(o);
        mg_set_errno(GE_MFILE);
    }
    /* The reference fd_get took is the new descriptor's. */
    return nfd;
}

static int g_dup(int fd) { return g_dup_at(fd, 0, false); }

static int g_dup3(int fd, int nfd, int flags)
{
    gobj *o, *old;
    if (nfd < 0 || nfd >= MAX_FDS) {
        mg_set_errno(GE_BADF);
        return -1;
    }
    o = fd_get(fd);
    if (!o) {
        mg_set_errno(GE_BADF);
        return -1;
    }
    if (fd == nfd) {
        fd_put(o);
        return nfd;
    }
    mg_lock_acquire(&g_io_lock);
    old = g_fds[nfd];
    g_fds[nfd] = o;
    g_fork_fd_unavailable[nfd] = 0;
    g_cloexec[nfd] = (flags & G_O_CLOEXEC) != 0;
    {
        int scope = mg_ld_scope();
        g_fd_process[nfd] = scope > 0 && scope < 256 && mg_bionic_process_pid(scope) ? (u8)scope : 0;
    }
    fd_made(nfd);
    mg_lock_release(&g_io_lock);
    if (old) fd_put(old);
    return nfd;
}
static int g_dup2(int fd, int nfd) { return g_dup3(fd, nfd, 0); }

/*
 * A lock set with fcntl on a database's file, by the code that `ret` is an address of. Every lock is granted here: all of
 * an app's code is one process, and a process's own locks never stop it. One SQLite keeps its connections apart by
 * itself and loses nothing by that. Two of them have only these locks between them, and each writes over what the other
 * wrote: an app's library loaded once more, in a linker scope of its own, for a process of the app's (android:process)
 * or for hosted Google Play services, as Telegram's libtmessages.49.so is for its :widgets process, or two libraries
 * with a SQLite each. Said once for a database, of its own file (the index of its write-ahead log has locks too, which
 * would say the same again), when a library sets its first lock on a descriptor of it that another library has locked
 * through a descriptor still open.
 */
static void db_locked(gobj *o, const void *ret, const void *flock)
{
    static u32 said[8];
    static u32 nsaid;
    const mg_lib *lib, *other = NULL;
    u32 i;
    if (o->type == OBJ_FILE && !o->sqlite && sqlite_lock_at(flock)) o->sqlite = true;
    if (o->type != OBJ_FILE || o->locker || !o->ino || !ret || db_obj(o) != 1) return;
    lib = mg_ld_lib_of(ret);
    if (!lib) return;
    mg_lock_acquire(&g_io_lock);
    o->locker = lib;
    for (i = 0; i < MAX_FDS && !other; i++) {
        const gobj *x = g_fds[i];
        if (x && x != o && x->type == OBJ_FILE && x->ino == o->ino && x->locker && x->locker != lib) other = x->locker;
    }
    for (i = 0; other && i < MG_COUNT(said); i++) {
        if (said[i] == o->ino) other = NULL;
    }
    if (other) said[nsaid++ % MG_COUNT(said)] = o->ino;
    mg_lock_release(&g_io_lock);
    if (other && db_line())
        mg_warn("files: %s is locked by two libraries at once, %s (linker scope %d) and %s (scope %d): fcntl's locks are granted to both, "
                "and neither SQLite knows what the other writes", o->path, mg_ld_lib_name(other), mg_ld_lib_scope(other), mg_ld_lib_name(lib),
                mg_ld_lib_scope(lib));
}

/*
 * fcntl's third argument is an int or a pointer, as the command has it, and is taken here as wide as a pointer: an int
 * is its low half (on the 64-bit ABIs a caller leaves the rest of the register as it was).
 */
static int g_fcntl(int fd, int cmd, uintptr_t parg)
{
    int r = 0, arg = (int)parg;
    WITH_FD(fd, o, -1)
    switch (cmd) {
    case 0: /* F_DUPFD */
    case 1030: /* F_DUPFD_CLOEXEC */
        fd_put(o);
        return g_dup_at(fd, arg, cmd == 1030);
    case 1: r = g_cloexec[fd]; break;              /* F_GETFD */
    case 2: g_cloexec[fd] = (u8)(arg & 1); break;  /* F_SETFD */
    case 3: r = o->flags; break;                   /* F_GETFL */
    case 1033: /* F_ADD_SEALS: shared memory; a seal against writing takes PROT_WRITE away from later mappings */
    case 1034: /* F_GET_SEALS */
        if (o->type != OBJ_MEM || !o->shm) {
            mg_set_errno(GE_INVAL);
            r = -1;
        } else if (cmd == 1033) {
            o->shm_seals |= arg & 0x1F;
            if (arg & (0x08 | 0x10)) o->shm_prot &= ~2;  /* F_SEAL_WRITE, F_SEAL_FUTURE_WRITE */
        } else {
            r = o->shm_seals;
        }
        break;
    case 4: /* F_SETFL: only these two can change */
        o->flags = (o->flags & ~(G_O_NONBLOCK | G_O_APPEND)) | (arg & (G_O_NONBLOCK | G_O_APPEND));
        if (o->type == OBJ_EXT && o->ops->set_nonblock) o->ops->set_nonblock(o->ext, (arg & G_O_NONBLOCK) != 0);
        break;
    case 5:  /* F_GETLK */
    case 12: /* F_GETLK64 */
        /*
         * The lock that would stop the one described: none. Every lock here is this process's, and a process's own locks
         * never stop it (POSIX), so the answer is l_type F_UNLCK, the struct's first field in both forms. SQLite in WAL
         * mode asks this of its -shm file before it uses it; the struct came back as it was asked, F_WRLCK, which says
         * another process holds the lock: SQLITE_BUSY at every try, then SQLITE_PROTOCOL ("locking protocol").
         */
        if (!parg) {
            mg_set_errno(GE_FAULT);
            r = -1;
        } else {
            mg_wr16((u8 *)parg, 2);
        }
        break;
    case 6:  /* F_SETLK */
    case 7:  /* F_SETLKW */
    case 13: /* F_SETLK64 */
    case 14: /* F_SETLKW64 */
    case 37: /* F_OFD_SETLK */
    case 38: /* F_OFD_SETLKW */
        /* Granted, as every lock is (see F_GETLK). One that is not an unlocking (l_type F_UNLCK, 2), of a database: db_locked. */
        if (parg && mg_rd16((const u8 *)parg) != 2) db_locked(o, FILE_CALLER(), (const void *)parg);
        break;
    default: break;                                /* the rest: granted */
    }
    fd_put(o);
    return r;
}

/*
 * ashmem's ioctls on shared memory (linux/ashmem.h), for code that drives the region itself, as libcutils does: its name,
 * its size (set while nothing maps it), its protection (only ever narrowed), and pinning, which is always granted with
 * nothing purged, since nothing is ever taken back here.
 */
/* (Two of them say a long's size in their number: _IOW(0x77, 3, size_t), _IOW(0x77, 5, unsigned long).) */
#define G_ASHMEM_SET_SIZE (0x40007703u | (u32)sizeof(size_t) << 16)
#define G_ASHMEM_SET_PROT_MASK (0x40007705u | (u32)sizeof(gulong) << 16)

static int shm_ioctl(gobj *o, unsigned request, void *arg)
{
    switch (request) {
    case 0x41007701: {                             /* ASHMEM_SET_NAME */
        char name[256];
        snprintf(name, sizeof(name), "%.*s", 255, arg ? (const char *)arg : "");
        free(o->path);
        o->path = mg_sprintf("/dev/ashmem/%s", name);
        return 0;
    }
    case 0x81007702:                               /* ASHMEM_GET_NAME */
        snprintf((char *)arg, 256, "%s", o->path && !strncmp(o->path, "/dev/ashmem/", 12) ? o->path + 12 : "");
        return 0;
    case G_ASHMEM_SET_SIZE: {
        size_t size = (size_t)(mg_addr)arg;
        if (size > 0x40000000u) break;
        return shm_resize(o, size) ? 0 : -1;
    }
    case 0x7704: return (int)o->mem_size;          /* ASHMEM_GET_SIZE */
    case G_ASHMEM_SET_PROT_MASK:
        if ((u32)(mg_addr)arg & ~(u32)o->shm_prot & 7u) break;
        o->shm_prot = (int)((u32)(mg_addr)arg & 7u);
        return 0;
    case 0x7706: return o->shm_prot;               /* ASHMEM_GET_PROT_MASK */
    case 0x40087707: return 0;                     /* ASHMEM_PIN: ASHMEM_NOT_PURGED */
    case 0x40087708: return 0;                     /* ASHMEM_UNPIN */
    case 0x7709: return 1;                         /* ASHMEM_GET_PIN_STATUS: ASHMEM_IS_PINNED */
    case 0x770A: return 0;                         /* ASHMEM_PURGE_ALL_CACHES */
    default:
        mg_set_errno(GE_NOTTY);
        return -1;
    }
    mg_set_errno(GE_INVAL);
    return -1;
}

static int g_ioctl(int fd, unsigned request, void *arg)
{
    int r = -1;
    WITH_FD(fd, o, -1)
    if (request == 0x541B) {                       /* FIONREAD */
        int n = 0;
        mg_lock_acquire(&g_io_lock);
        if (pipe_reads(o)) n = (int)o->pipe->count;
        else if (o->type == OBJ_MEM) n = (int)(o->mem_size > o->pos ? o->mem_size - o->pos : 0);
        else if (o->type == OBJ_INOTIFY) n = (int)o->ino_bytes;   /* the records queued, as read() would give them */
        mg_lock_release(&g_io_lock);
        if (o->type == OBJ_EXT && o->ops->readable) n = o->ops->readable(o->ext);
        if (o->type == OBJ_FILE) {
            /* A file's: what is left of it after the position, as Linux answers it for a regular file (do_vfs_ioctl). Android's
               FileInputStream.available() is this ioctl (IoBridge.available), and Geekbench 5 reads a result into an array of
               available()'s size: it read 0 bytes of its 47 KB result, and showed an empty result page and an empty history
               (the HP Elite x3, 689). */
            mg_stat st;
            int err = 0;
            i64 at = mg_file_seek(o->file, 0, 1, &err);
            if (at >= 0 && mg_file_stat(o->file, &st) && st.size > (u64)at)
                n = st.size - (u64)at > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)(st.size - (u64)at);
        }
        *(int *)arg = n;
        r = 0;
    } else if (request == 0x5421) {                /* FIONBIO */
        if (*(int *)arg) o->flags |= G_O_NONBLOCK;
        else o->flags &= ~G_O_NONBLOCK;
        if (o->type == OBJ_EXT && o->ops->set_nonblock) o->ops->set_nonblock(o->ext, *(int *)arg != 0);
        r = 0;
    } else if (o->type == OBJ_MEM && o->shm && (request & 0xFF00) == 0x7700) {
        r = shm_ioctl(o, request, arg);
    } else if (o->type == OBJ_EXT && o->ops->ioctl) {
        r = o->ops->ioctl(o->ext, request, arg);
    } else {
        mg_set_errno(GE_NOTTY);
    }
    fd_put(o);
    return r;
}

static int g_isatty(int fd) { (void)fd; mg_set_errno(GE_NOTTY); return 0; }

/* ------------------------------------------------------------------- poll */

#define G_POLLIN 1
#define G_POLLPRI 2
#define G_POLLOUT 4
#define G_POLLERR 8
#define G_POLLHUP 0x10
#define G_POLLNVAL 0x20

/* What of `events` is true of the object now. Called with the lock held. */
static int ready_locked(gobj *o, int events)
{
    static int epoll_depth;            /* (an epoll set in an epoll set: looked into, not for ever) */
    int r = 0, i;
    if (g_looking) watch_note(g_looking, o);
    switch (o->type) {
    case OBJ_PIPE_R:
        if (o->pipe->count) r |= G_POLLIN;
        if (!o->pipe->writers) r |= G_POLLHUP;
        break;
    case OBJ_PIPE_W:
        if (o->pipe->count < PIPE_CAP) r |= G_POLLOUT;
        if (!o->pipe->readers) r |= G_POLLERR;
        break;
    case OBJ_FIFO:
        /* A named pipe's end, as it was opened: a reader's hang-up only once a writer has come since it opened (fifo_open). */
        if (pipe_reads(o)) {
            if (o->pipe->count) r |= G_POLLIN;
            if (!o->pipe->writers && o->pipe->w_opens != o->fifo_seen) r |= G_POLLHUP;
        }
        if (pipe_writes(o)) {
            if (o->pipe->count < PIPE_CAP) r |= G_POLLOUT;
            if (!o->pipe->readers) r |= G_POLLERR;
        }
        break;
    case OBJ_EVENT:
        if (o->counter) r |= G_POLLIN;
        r |= G_POLLOUT;
        break;
    case OBJ_TIMER:
        timer_catch_up(o);
        if (o->timer_ticks) r |= G_POLLIN;
        break;
    case OBJ_INOTIFY:
        if (o->ino_first) r |= G_POLLIN;
        break;
    case OBJ_SIGNAL:
        /* (The looking thread's signals and the process's, as Linux's signalfd_poll looks at current's.) */
        if (mg_signal_waiting(o->sig_mask)) r |= G_POLLIN;
        break;
    case OBJ_EXT:
        if (o->ops->poll) r = o->ops->poll(o->ext, events);
        break;
    case OBJ_EPOLL:
        /* Readable when something in its set is ready, as Linux has it. */
        if (epoll_depth < 4) {
            epoll_depth++;
            for (i = 0; i < o->nitems && !r; i++) {
                int fd = o->items[i].fd;
                gobj *x = fd >= 0 && fd < MAX_FDS ? g_fds[fd] : NULL;
                if (x && x != o && !o->items[i].disarmed && ready_locked(x, (int)(o->items[i].events & 0x23FFu))) r = G_POLLIN;
            }
            epoll_depth--;
        }
        break;
    default:
        r = G_POLLIN | G_POLLOUT;
        break;
    }
    return r & (events | G_POLLERR | G_POLLHUP);
}

/*
 * The one loop every wait for descriptors goes round: `check` says, with the
 * lock held, how many of the descriptors it watches are ready (and fills in
 * what it reports of them); between looks the thread waits on the condition
 * every change is announced on -- by this file's pipes and eventfds, and by
 * the objects of other modules that announce theirs (mg_fd_ops.announces):
 * sockets, whose host tells of every change on a thread of its own
 * (bionic/mg_net.c). An object that does not announce is looked at again
 * every 5 ms. So one wait covers sockets, pipes, eventfds and files together,
 * whatever the host's own sockets can be waited on with.
 *
 * `interruptible`: a signal handled meanwhile ends the wait with EINTR, as
 * poll, select and epoll_wait do on Linux whatever the handler asked for.
 * The layer's own callers (the looper) go on waiting instead. `mask`: the
 * signal mask while waiting (ppoll, pselect, epoll_pwait), a sigset_t: an
 * unsigned long, whose signals 1 to 32 are what is kept of it here.
 */
typedef int (*ready_check)(void *ctx, bool *looks_itself);

static int wait_ready(ready_check check, void *ctx, int timeout_ms, bool interruptible, const gulong *mask)
{
    u64 deadline = timeout_ms > 0 ? mg_time_monotonic_ns() + (u64)timeout_ms * 1000000ull : 0;
    mg_gthread *t = mask ? mg_gthread_self() : NULL;
    u32 saved = 0;
    int result;
    io_init();
    if (t) {
        saved = t->sig_blocked;
        t->sig_blocked = (u32)*mask;
    }
    mg_lock_acquire(&g_io_lock);
    for (;;) {
        bool looks_itself = false;
        int hits, w;
        u64 left = 0, wake;
        io_waiter me;
        g_timer_wake = 0;
        /* What the look looks at is what the wait is for (who waits for what, above). */
        me.nwatch = 0;
        me.all = me.announced = false;
        g_looking = &me;
        hits = check(ctx, &looks_itself);
        g_looking = NULL;
        wake = g_timer_wake;
        if (hits || timeout_ms == 0) {
            result = hits;
            break;
        }
        if (timeout_ms > 0) {
            u64 now = mg_time_monotonic_ns();
            if (now >= deadline) {
                result = 0;
                break;
            }
            left = deadline - now;
        }
        if (wake) {
            /* An armed timer among them: looked at again when it expires, which nothing announces. */
            u64 now = mg_time_monotonic_ns(), until = wake > now ? wake - now : 1;
            if (!left || until < left) left = until;
        }
        if (looks_itself && (!left || left > 5000000ull)) left = 5000000ull;
        if (me.announced) {
            const u64 look = io_announced_look_ns();
            if (!left || left > look) left = look;
        }
        w = io_wait_as(&me, left);
        if (interruptible && w >= MG_FD_HANDLER_RAN) {
            result = -1;
            break;
        }
    }
    mg_lock_release(&g_io_lock);
    if (t) {
        t->sig_blocked = saved;
        if (mg_signals_ready(t)) mg_signals_check();
    }
    if (result < 0) mg_set_errno(GE_INTR);
    return result;
}

typedef struct poll_ctx {
    mg_pollfd *fds;
    int count;
} poll_ctx;

static int poll_check(void *ctx, bool *looks_itself)
{
    poll_ctx *c = (poll_ctx *)ctx;
    int i, hits = 0;
    for (i = 0; i < c->count; i++) {
        mg_pollfd *p = &c->fds[i];
        gobj *o = p->fd >= 0 && p->fd < MAX_FDS ? g_fds[p->fd] : NULL;
        p->revents = 0;
        if (p->fd < 0) continue;
        if (!o) {
            p->revents = G_POLLNVAL;
        } else {
            p->revents = (i16)ready_locked(o, (u16)p->events);
            if (o->type == OBJ_EXT && !o->ops->announces) *looks_itself = true;
        }
        if (p->revents) hits++;
    }
    return hits;
}

/* poll for the layer's own callers: a signal's handler runs, and the wait goes on. */
int mg_fd_poll(mg_pollfd *fds, int count, int timeout_ms)
{
    poll_ctx c;
    c.fds = fds;
    c.count = count;
    return wait_ready(poll_check, &c, timeout_ms, false, NULL);
}

static int g_poll(mg_pollfd *fds, unsigned count, int timeout_ms)
{
    poll_ctx c;
    c.fds = fds;
    c.count = (int)count;
    return wait_ready(poll_check, &c, timeout_ms, true, NULL);
}

/* A struct timespec's or timeval's seconds and fraction as milliseconds, rounded up; -2 when they are not a time. */
static int timeout_of(gtime sec, glong frac, i64 per_ms)
{
    i64 ms;
    if (sec < 0 || frac < 0 || frac >= per_ms * 1000) return -2;
    if (sec > 0x7FFFFFFF / 1000) return 0x7FFFFFFF;
    ms = (i64)sec * 1000 + ((i64)frac + per_ms - 1) / per_ms;
    return ms > 0x7FFFFFFF ? 0x7FFFFFFF : (int)ms;
}

static int g_ppoll(mg_pollfd *fds, unsigned count, const g_timespec *ts, const gulong *mask)
{
    poll_ctx c;
    int ms = ts ? timeout_of(ts->tv_sec, ts->tv_nsec, 1000000) : -1;
    if (ms == -2) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    c.fds = fds;
    c.count = (int)count;
    return wait_ready(poll_check, &c, ms, true, mask);
}

/*
 * select: bionic's fd_set is 1024 bits in longs, and on a little-endian processor descriptor n is bit n % 32 of the
 * 32-bit word n / 32 whatever a long's width, which is how they are read here; what is cleared of them is whole longs,
 * as Linux clears them. Readable, writable and exceptional are what Linux makes of poll's bits.
 */
static int select_wait(int nfds, u32 *rd, u32 *wr, u32 *ex, int timeout_ms, const gulong *mask)
{
    mg_pollfd local[16], *p = local;
    poll_ctx c;
    int n = 0, i, hits, total = 0;
    size_t bytes = (size_t)((nfds + 8 * sizeof(gulong) - 1) / (8 * sizeof(gulong))) * sizeof(gulong);
    if (nfds < 0 || nfds > MAX_FDS || timeout_ms == -2) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    /* Only the set bits need a poll entry. Prepare the list outside the
       shared descriptor lock, including the uncommon large-set allocation. */
    for (i = 0; i < nfds; i += 32) {
        u32 read_bits = rd ? rd[i / 32] : 0, write_bits = wr ? wr[i / 32] : 0, except_bits = ex ? ex[i / 32] : 0;
        u32 bits = read_bits | write_bits | except_bits;
        if (nfds - i < 32) bits &= (1u << (nfds - i)) - 1;
        while (bits) {
            u32 bit = bits & (0u - bits);
#if defined(__clang__) || defined(__GNUC__)
            int offset = __builtin_ctz(bits);
#else
            int offset = 0;
            while (!(bit >> offset & 1u)) offset++;
#endif
            if (n == (int)MG_COUNT(local)) {
                p = (mg_pollfd *)mg_alloc(sizeof(*p) * (size_t)nfds);
                memcpy(p, local, sizeof(local));
            }
            p[n].fd = i + offset;
            p[n].events = (i16)(((read_bits & bit) ? G_POLLIN : 0) | ((write_bits & bit) ? G_POLLOUT : 0) |
                                ((except_bits & bit) ? G_POLLPRI : 0));
            n++;
            bits &= bits - 1;
        }
    }
    io_init();
    mg_lock_acquire(&g_io_lock);
    for (i = 0; i < n; i++) {
        if (!g_fds[p[i].fd]) {
            /* Linux refuses a set with a descriptor that is not open in it, before waiting. */
            mg_lock_release(&g_io_lock);
            if (p != local) free(p);
            mg_set_errno(GE_BADF);
            return -1;
        }
    }
    mg_lock_release(&g_io_lock);
    c.fds = p;
    c.count = n;
    hits = wait_ready(poll_check, &c, timeout_ms, true, mask);
    if (hits < 0) {
        if (p != local) free(p);
        return -1;
    }
    if (rd) memset(rd, 0, bytes);
    if (wr) memset(wr, 0, bytes);
    if (ex) memset(ex, 0, bytes);
    for (i = 0; i < n && hits > 0; i++) {
        int fd = p[i].fd;
        if (rd && (p[i].revents & (G_POLLIN | G_POLLHUP | G_POLLERR)) && (p[i].events & G_POLLIN)) { rd[fd / 32] |= 1u << (fd % 32); total++; }
        if (wr && (p[i].revents & (G_POLLOUT | G_POLLERR)) && (p[i].events & G_POLLOUT)) { wr[fd / 32] |= 1u << (fd % 32); total++; }
        if (ex && (p[i].revents & G_POLLPRI) && (p[i].events & G_POLLPRI)) { ex[fd / 32] |= 1u << (fd % 32); total++; }
    }
    if (p != local) free(p);
    return total;
}

static int g_select(int nfds, u32 *rd, u32 *wr, u32 *ex, g_timeval *tv)
{
    u64 began = mg_time_monotonic_ns();
    int ms = tv ? timeout_of(tv->tv_sec, tv->tv_usec, 1000) : -1, r = select_wait(nfds, rd, wr, ex, ms, NULL);
    if (tv && ms >= 0 && r >= 0) {
        /* As Linux does: the time that was left. */
        u64 spent = (mg_time_monotonic_ns() - began) / 1000ull, all = (u64)ms * 1000ull, left = spent < all ? all - spent : 0;
        tv->tv_sec = (gtime)(left / 1000000ull);
        tv->tv_usec = (glong)(left % 1000000ull);
    }
    return r;
}

static int g_pselect(int nfds, u32 *rd, u32 *wr, u32 *ex, const g_timespec *ts, const gulong *mask)
{
    return select_wait(nfds, rd, wr, ex, ts ? timeout_of(ts->tv_sec, ts->tv_nsec, 1000000) : -1, mask);
}

/*
 * epoll, as a list that the wait above goes through. Level-triggered as
 * Linux's is by default. EPOLLET is taken to mean what an app that asks for
 * it relies on: a descriptor is not reported again while what was reported
 * still holds, and is once something new holds or a condition went and came
 * back. (Linux also reports it again when more data arrives on a descriptor
 * not yet emptied, which this cannot tell.) EPOLLONESHOT disarms an item once
 * it is reported, until EPOLL_CTL_MOD.
 */
/* bionic's struct epoll_event: packed on x86_64 alone, as the kernel's is there (12 bytes; 16 on ARM, 12 on x86). */
#if MG_ARCH_X86_64
#pragma pack(push, 1)
#endif
typedef struct g_epoll_event {
    u32 events;
    u64 data;
} g_epoll_event;
#if MG_ARCH_X86_64
#pragma pack(pop)
#endif

#define G_EPOLLRDHUP 0x2000u
#define G_EPOLLONESHOT 0x40000000u
#define G_EPOLLET 0x80000000u
/* The events an item can be waiting for, which are poll's bits. */
#define G_EPOLL_EVENTS (0x3FFu | G_EPOLLRDHUP)

static int g_epoll_create(int size)
{
    gobj *o = (gobj *)mg_alloc(sizeof(*o));
    int fd;
    (void)size;
    o->type = OBJ_EPOLL;
    o->refs = 1;
    fd = fd_new(o);
    if (fd < 0) free(o);
    return fd;
}

static int g_epoll_create1(int flags)
{
    int fd = g_epoll_create(1);
    if (fd >= 0 && (flags & G_O_CLOEXEC)) g_cloexec[fd] = 1;
    return fd;
}

static int g_epoll_ctl(int epfd, int op, int fd, const g_epoll_event *ev)
{
    int i, r = 0;
    WITH_FD(epfd, o, -1)
    if (o->type != OBJ_EPOLL || fd == epfd) {
        fd_put(o);
        mg_set_errno(GE_INVAL);
        return -1;
    }
    mg_lock_acquire(&g_io_lock);
    for (i = 0; i < o->nitems && o->items[i].fd != fd; i++) { }
    if ((op == 1 || op == 3) && !ev) {
        r = GE_FAULT;
    } else if (op == 1) {                          /* EPOLL_CTL_ADD */
        if (i < o->nitems) r = GE_EXIST;
        else if (fd < 0 || fd >= MAX_FDS || !g_fds[fd]) r = GE_BADF;
        else {
            o->items = (epoll_item *)mg_realloc(o->items, sizeof(epoll_item) * (size_t)(o->nitems + 1));
            memset(&o->items[o->nitems], 0, sizeof(epoll_item));
            o->items[o->nitems].fd = fd;
            o->items[o->nitems].events = ev->events;
            o->items[o->nitems].data = ev->data;
            o->nitems++;
        }
    } else if (op == 2) {                          /* EPOLL_CTL_DEL */
        if (i == o->nitems) r = GE_NOENT;
        else o->items[i] = o->items[--o->nitems];
    } else if (op == 3) {                          /* EPOLL_CTL_MOD: armed again */
        if (i == o->nitems) r = GE_NOENT;
        else {
            o->items[i].events = ev->events;
            o->items[i].data = ev->data;
            o->items[i].last = 0;
            o->items[i].disarmed = false;
        }
    } else {
        r = GE_INVAL;
    }
    wake_for(o);
    mg_lock_release(&g_io_lock);
    fd_put(o);
    if (r) {
        mg_set_errno(r);
        return -1;
    }
    return 0;
}

typedef struct epoll_ctx {
    gobj *ep;
    g_epoll_event *out;
    int max;
} epoll_ctx;

/*
 * What tells an edge-triggered item that something new came, with g_io_lock held: a socket's the app's calls on it that
 * have ended (see epoll_check); an eventfd's and a pipe's reading end's the writes into them. Linux wakes an EPOLLET
 * waiter at every write into an eventfd or a pipe, whether or not it could be read already, and a program may count on it:
 * mio, the event loop of Rust's tokio, wakes its loop by writing to an eventfd it never reads, registered edge-triggered.
 * Here only the first write was reported, the counter being readable from then on: the loop slept in epoll_wait until a
 * socket or a timer woke it, and Pebrel's SSH sessions took keys late and timed out every 10 to 30 seconds (issue #31).
 */
static i32 edge_seq(const gobj *o)
{
    if (pipe_reads(o)) return o->pipe->writes;
    return o->io_seq;
}

static int epoll_check(void *ctx, bool *looks_itself)
{
    epoll_ctx *c = (epoll_ctx *)ctx;
    gobj *ep = c->ep;
    int i, n, got = 0;
    if (g_looking) watch_note(g_looking, ep);      /* epoll_ctl changes it */
    /* A file that has gone is gone from every epoll set too, as on Linux when its last descriptor is closed. */
    for (i = 0; i < ep->nitems;) {
        int fd = ep->items[i].fd;
        if (fd < 0 || fd >= MAX_FDS || !g_fds[fd]) ep->items[i] = ep->items[--ep->nitems];
        else i++;
    }
    n = ep->nitems;
    /* Round from where the last report stopped, so that a full `out` does not leave the same items out every time. */
    for (i = 0; i < n && got < c->max; i++) {
        epoll_item *it = &ep->items[(ep->epoll_next + i) % n];
        gobj *o = g_fds[it->fd];
        int now, fresh;
        if (it->disarmed) continue;
        if (o->type == OBJ_EXT && !o->ops->announces) *looks_itself = true;
        now = ready_locked(o, (int)(it->events & G_EPOLL_EVENTS));
        /* Read or written since its report: it may have been emptied and filled again between two looks, a new edge on
           Linux. Reported again -- an edge-triggered app takes one report too many, never one too few. */
        if (it->seq != edge_seq(o)) it->last = 0;
        fresh = (it->events & G_EPOLLET) ? now & ~it->last : now;
        it->last &= now;
        if (!fresh) continue;
        it->last = now;
        it->seq = edge_seq(o);
        c->out[got].events = (u32)now;
        c->out[got].data = it->data;
        got++;
        if (it->events & G_EPOLLONESHOT) it->disarmed = true;
    }
    if (n) ep->epoll_next = (ep->epoll_next + i) % n;
    return got;
}

static int g_epoll_pwait(int epfd, g_epoll_event *out, int max, int timeout_ms, const gulong *mask)
{
    epoll_ctx c;
    int got;
    WITH_FD(epfd, o, -1)
    if (o->type != OBJ_EPOLL || max <= 0) {
        fd_put(o);
        mg_set_errno(GE_INVAL);
        return -1;
    }
    c.ep = o;
    c.out = out;
    c.max = max;
    got = wait_ready(epoll_check, &c, timeout_ms, true, mask);
    fd_put(o);
    return got;
}

static int g_epoll_wait(int epfd, g_epoll_event *out, int max, int timeout_ms) { return g_epoll_pwait(epfd, out, max, timeout_ms, NULL); }

/*
 * eventfd and eventfd2: flags other than EFD_SEMAPHORE, EFD_NONBLOCK and EFD_CLOEXEC are refused with EINVAL, as Linux
 * refuses them. Chrome's Mojo asks eventfd2(0, ~0) whether the kernel has eventfd, and CHECKs that the answer is EINVAL (or
 * ENOSYS): an eventfd made there ended Chrome 158 as its first channel started (mojo/core/channel_linux.cc).
 */
static int g_eventfd(unsigned initial, int flags)
{
    if ((unsigned)flags & ~(1u | G_O_NONBLOCK | G_O_CLOEXEC)) {
        mg_set_errno(GE_INVAL);
        return -1;
    }
    return mg_fd_eventfd(initial, flags);
}
/* The counter's eight bytes read or written, 0 or -1, as bionic's eventfd_read and eventfd_write (Zalo's libz3rdparty.so). */
static int g_eventfd_read(int fd, u64 *value) { return g_read(fd, value, 8) == 8 ? 0 : -1; }
static int g_eventfd_write(int fd, u64 value) { return g_write(fd, &value, 8) == 8 ? 0 : -1; }
/*
 * chmod, fchmodat and fchmod: of a file's mode its owner's write bit is kept (mg_path_set_writable: Windows' read-only
 * attribute, the owner's write bit on a POSIX host), which stat, access and open then go by, and its owner's execute bit
 * (exec_bit: for the process's life), which stat and access go by; the rest of the mode is not kept, and a directory's not at
 * all. File.setReadOnly, setWritable and setExecutable come here: Facebook makes each module it downloads read-only and
 * loads only one that is ("Downloaded module file must be read only"), and Android 14 loads code only from a file so. A file
 * that is not there is ENOENT; one of the system's (made up here) and a link the shell marked read-only are left as they
 * are. libc++'s std::filesystem::permissions calls fchmodat (Zalo's libc++_shared.so and libzinstant.so).
 */
static int chmod_normal(const char *g, unsigned mode)
{
    char *h;
    int err = 0;
    bool ok;
    if (!strncmp(g, "/dev/", 5) || is_synthetic(g)) return 0;
    h = host_of_normal(g);
    if (!h) {
        if (leads_to_mount(g)) return 0;
        mg_set_errno(GE_NOENT);
        return -1;
    }
    /* The system image and the installed APK are not the app's to chmod: it does not own them (fs_write_denied). */
    {
        int denied = fs_write_denied(g);
        if (denied) {
            free(h);
            mg_set_errno(denied);
            return -1;
        }
    }
    /* (The owner's write bit: the app owns its files, and Linux gives an owner without it no writing, whatever the group's.) */
    ok = in_read_only(g) || mg_path_set_writable(h, (mode & 0200u) != 0, &err);
    /* And its execute bit, the owner's too (exec_bit): a directory's is its own. */
    if (ok && !in_read_only(g)) {
        mg_stat st;
        if (!(mode & 0100u)) exec_set(h, false);
        else if (mg_path_stat(h, &st, NULL) && !st.is_dir) exec_set(h, true);
    }
    if (ok && g_ino_watches) {
        mg_stat st;
        ino_path(g, G_IN_ATTRIB, 0, mg_path_stat(h, &st, NULL) && st.is_dir);
    }
    free(h);
    if (!ok) {
        mg_set_errno(mg_errno_of(err));
        return -1;
    }
    return 0;
}

static int g_chmod(const char *path, unsigned mode)
{
    char *g;
    int r;
    if (!path || !*path) {
        mg_set_errno(GE_NOENT);
        return -1;
    }
    g = normalize(path);
    r = chmod_normal(g, mode);
    free(g);
    return r;
}

static int g_fchmodat(int dirfd, const char *path, unsigned mode, int flags)
{
    (void)flags;
    /* AT_FDCWD is -100. Relative to another directory: join the two paths, as openat does. */
    if (dirfd != -100 && path && path[0] != '/') {
        gobj *d = fd_get(dirfd);
        char *full;
        int r;
        if (!d || !d->path) {
            if (d) fd_put(d);
            mg_set_errno(GE_BADF);
            return -1;
        }
        full = mg_sprintf("%s/%s", d->path, path);
        fd_put(d);
        r = g_chmod(full, mode);
        free(full);
        return r;
    }
    return g_chmod(path, mode);
}

/*
 * The times of a file set, as utimensat, utimes, utime and the rest of their kind set them (mg_path_set_times): they were
 * answered and nothing done, and an app was told they were -- java.io.File.setLastModified said true and lastModified()
 * gave the old time, and a file copied with its time kept (a backup restored, a gallery's photo) had the time of the copy.
 * The guest's times are its own longs (its time_t and long: 32 bits on 32-bit ARM and x86, 64 on 64-bit), each pair
 * the last access first, then the last change; utimensat's UTIME_NOW and UTIME_OMIT, and none at all for both now. A
 * folder of the phone's own is left as it is, and a file in a link to read only refused (EACCES), as its writing is.
 */
#define G_UTIME_NOW ((1l << 30) - 1l)
#define G_UTIME_OMIT ((1l << 30) - 2l)

static i64 guest_long(const void *p)
{
    i64 wide;
    i32 narrow;
    if (MG_GUEST_LP64) {
        memcpy(&wide, p, 8);
        return wide;
    }
    memcpy(&narrow, p, 4);
    return narrow;
}

static int times_normal(const char *g, i64 a, i64 m)
{
    char *h;
    int err = 0;
    bool ok;
    if (!strncmp(g, "/dev/", 5) || is_synthetic(g)) return 0;
    h = host_of_normal(g);
    if (!h) {
        if (leads_to_mount(g)) return 0;
        mg_set_errno(GE_NOENT);
        return -1;
    }
    /* The system image and the installed APK are not the app's to touch: it owns neither (fs_write_denied). */
    {
        int denied = fs_write_denied(g);
        if (denied) {
            free(h);
            mg_set_errno(denied);
            return -1;
        }
    }
    if (in_read_only(g)) {
        ok = false;
        err = MG_E_ACCESS;
    } else {
        ok = mg_path_set_times(h, a, m, &err);
    }
    if (ok && g_ino_watches) {
        mg_stat st;
        ino_path(g, G_IN_ATTRIB, 0, mg_path_stat(h, &st, NULL) && st.is_dir);
    }
    free(h);
    if (!ok) {
        mg_set_errno(mg_errno_of(err));
        return -1;
    }
    return 0;
}

/* The times set of `path`, relative to the directory `dirfd` as openat takes it, or of `dirfd`'s own file where `path` is NULL. */
static int set_times(int dirfd, const char *path, i64 a, i64 m)
{
    char *g;
    int r;
    if (!path) {
        gobj *o = fd_get(dirfd);
        r = -1;
        if (!o) mg_set_errno(GE_BADF);
        else if (!o->path) mg_set_errno(GE_INVAL);
        else r = times_normal(o->path, a, m);
        if (o) fd_put(o);
        return r;
    }
    if (!*path) {
        mg_set_errno(GE_NOENT);
        return -1;
    }
    if (dirfd != -100 && path[0] != '/') {
        gobj *d = fd_get(dirfd);
        char *full;
        if (!d || !d->path) {
            if (d) fd_put(d);
            mg_set_errno(GE_BADF);
            return -1;
        }
        full = mg_sprintf("%s/%s", d->path, path);
        fd_put(d);
        g = normalize(full);
        free(full);
    } else {
        g = normalize(path);
    }
    r = times_normal(g, a, m);
    free(g);
    return r;
}

/* A pair of timespecs (or of timevals, `micro`), the guest's, as nanoseconds: now for none, and UTIME_NOW and UTIME_OMIT. */
static void guest_times(const void *times, bool micro, i64 *a, i64 *m)
{
    const u8 *p = (const u8 *)times;
    size_t word = MG_GUEST_LP64 ? 8 : 4;
    int i;
    i64 *out[2] = { a, m };
    for (i = 0; i < 2; i++) {
        i64 sec, frac;
        if (!p) {
            *out[i] = (i64)mg_time_realtime_ns();
            continue;
        }
        sec = guest_long(p + 2 * word * (size_t)i);
        frac = guest_long(p + 2 * word * (size_t)i + word);
        if (!micro && frac == G_UTIME_NOW) *out[i] = (i64)mg_time_realtime_ns();
        else if (!micro && frac == G_UTIME_OMIT) *out[i] = MG_TIME_KEEP;
        else *out[i] = sec * 1000000000ll + (micro ? frac * 1000ll : frac);
    }
}

static int g_utimensat(int dirfd, const char *path, const void *times, int flags)
{
    i64 a, m;
    (void)flags;
    guest_times(times, false, &a, &m);
    return set_times(dirfd, path, a, m);
}
static int g_futimens(int fd, const void *times) { return g_utimensat(fd, NULL, times, 0); }
static int g_utimes(const char *path, const void *times)
{
    i64 a, m;
    guest_times(times, true, &a, &m);
    return set_times(-100, path, a, m);
}
static int g_futimes(int fd, const void *times)
{
    i64 a, m;
    guest_times(times, true, &a, &m);
    return set_times(fd, NULL, a, m);
}
/*
 * (And futimesat, which libcore's natives look up by name: Yandex Maps' log said it was not there.) A path of NULL is the
 * file of `dirfd` itself, as Linux's futimesat has it: libcore's UnixNativeDispatcher.futimes is futimesat(fd, NULL, times),
 * which java.nio.file.Files.setLastModifiedTime goes through, and that was taken for the current folder's descriptor
 * (AT_FDCWD), which is no file's: every such call failed with EBADF, "Bad file descriptor" (issue #78).
 */
static int g_futimesat(int dirfd, const char *path, const void *times)
{
    i64 a, m;
    guest_times(times, true, &a, &m);
    return set_times(dirfd, path, a, m);
}
/* utime: a struct utimbuf, two time_t of whole seconds. */
static int g_utime(const char *path, const void *times)
{
    i64 a, m;
    if (!times) {
        a = m = (i64)mg_time_realtime_ns();
    } else {
        size_t word = MG_GUEST_LP64 ? 8 : 4;
        a = guest_long(times) * 1000000000ll;
        m = guest_long((const u8 *)times + word) * 1000000000ll;
    }
    return set_times(-100, path, a, m);
}

static int g_fchmod(int fd, int mode)
{
    int r = 0;
    WITH_FD(fd, o, -1)
    if (o->type == OBJ_FILE && o->path) r = chmod_normal(o->path, (unsigned)mode);
    fd_put(o);
    return r;
}
static int g_flock(int fd, int op) { (void)fd; (void)op; return 0; }
static void g_sync(void) { }

/* The calls that name a file, as guest code makes them: each said under the flags trace-files-<library> (file_said). */
static int g_open_said(const char *path, int flags, int mode) { int r = g_open(path, flags, mode); FILE_SAID("open", path, r); return r; }
static int g_open_2_said(const char *path, int flags) { int r = g_open_2(path, flags); FILE_SAID("open", path, r); return r; }
static int g_openat_said(int dirfd, const char *path, int flags, int mode) { int r = g_openat(dirfd, path, flags, mode); FILE_SAID("openat", path, r); return r; }
static int g_openat_2_said(int dirfd, const char *path, int flags) { int r = g_openat_2(dirfd, path, flags); FILE_SAID("openat", path, r); return r; }
static int g_stat_said(const char *path, g_stat *out) { int r = g_stat_path(path, out); FILE_SAID("stat", path, r); return r; }
static int g_lstat_said(const char *path, g_stat *out) { int r = g_lstat_path(path, out); FILE_SAID("lstat", path, r); return r; }
static int g_fstatat_said(int dirfd, const char *path, g_stat *out, int flags) { int r = g_fstatat(dirfd, path, out, flags); FILE_SAID("fstatat", path, r); return r; }
static int g_access_said(const char *path, int mode) { int r = g_access(path, mode); FILE_SAID("access", path, r); return r; }
static int g_faccessat_said(int dirfd, const char *path, int mode, int flags) { int r = g_faccessat(dirfd, path, mode, flags); FILE_SAID("faccessat", path, r); return r; }
static gssize g_readlink_said(const char *path, char *buf, size_t n) { gssize r = g_readlink(path, buf, n); FILE_SAID("readlink", path, r); return r; }
static gssize g_readlinkat_said(int dirfd, const char *path, char *buf, size_t n) { gssize r = g_readlinkat(dirfd, path, buf, n); FILE_SAID("readlinkat", path, r); return r; }
static g_dir *g_opendir_said(const char *path) { g_dir *d = g_opendir(path); FILE_SAID("opendir", path, d ? 0 : -1); return d; }

#define IO(n, f) MG_WRAP(n, f)

const mg_sym mg_tab_io[] = {
    IO("open", g_open_said), IO("open64", g_open_said), IO("__open_2", g_open_2_said), IO("openat", g_openat_said), IO("openat64", g_openat_said),
    IO("__openat_2", g_openat_2_said), IO("creat", g_creat), IO("creat64", g_creat), IO("close", g_close),
    IO("android_fdsan_create_owner_tag", g_fdsan_create_owner_tag), IO("android_fdsan_exchange_owner_tag", g_fdsan_exchange_owner_tag),
    IO("android_fdsan_close_with_tag", g_fdsan_close_with_tag), IO("android_fdsan_get_owner_tag", g_fdsan_get_owner_tag),
    IO("android_fdsan_get_tag_type", g_fdsan_get_tag_type), IO("android_fdsan_get_tag_value", g_fdsan_get_tag_value),
    IO("android_fdsan_get_error_level", g_fdsan_get_error_level), IO("android_fdsan_set_error_level", g_fdsan_set_error_level),
    IO("android_fdsan_set_error_level_from_property", g_fdsan_set_error_level_from_property),
#if !MG_GUEST_LP64
    /* bionic's own system call behind open() and openat(), which the 32-bit ABIs' libc.so exports and dlsym finds there (the
       64-bit ABIs' has it local, in its .symtab only, and so does Megler's: tools/libc-so.py, INTERNAL). Its sibling ___close,
       local on every ABI, is no name of the core's: dlsym finds nothing of that name on Android. */
    IO("__openat", g_openat_said),
#endif
    IO("read", g_read), IO("write", g_write), IO("__read_chk", g_read), IO("__write_chk", g_write),
    IO("pread", g_pread), IO("pread64", g_pread64), IO("pwrite", g_pwrite), IO("pwrite64", g_pwrite64),
    IO("__pread_chk", g_pread_chk), IO("__pread64_chk", g_pread64_chk), IO("__umask_chk", g_umask_chk),
    IO("__pwrite64_chk", g_pwrite64_chk), IO("__pwrite_chk", g_pwrite_chk), IO("__readlink_chk", g_readlink_chk),
    IO("sendfile", g_sendfile), IO("sendfile64", g_sendfile64), IO("posix_fallocate64", g_posix_fallocate64), IO("splice", g_io_nosys),
    IO("mkfifo", g_mkfifo), IO("mkfifoat", g_mkfifoat), IO("mknod", g_mknod), IO("mknodat", g_mknodat),
    IO("pathconf", g_pathconf), IO("fpathconf", g_fpathconf),
    IO("getxattr", g_io_notsup), IO("setxattr", g_io_notsup), IO("listxattr", g_io_notsup), IO("removexattr", g_io_notsup),
    /* (By descriptor and of a link itself, the same answer: Google Play services' libAppDataSearch.so imports the first.) */
    IO("fgetxattr", g_io_notsup), IO("fsetxattr", g_io_notsup), IO("flistxattr", g_io_notsup), IO("fremovexattr", g_io_notsup),
    IO("lgetxattr", g_io_notsup), IO("lsetxattr", g_io_notsup), IO("llistxattr", g_io_notsup), IO("lremovexattr", g_io_notsup),
    IO("inotify_init", g_inotify_init), IO("inotify_init1", g_inotify_init1), IO("inotify_add_watch", g_inotify_add_watch),
    IO("inotify_rm_watch", g_inotify_rm_watch),
    /* (close_range is for a child about to exec, and no child is started here.) */
    IO("close_range", g_io_nosys),
    IO("tcgetattr", g_io_notty), IO("tcsetattr", g_io_notty), IO("tcdrain", g_io_notty), IO("tcsendbreak", g_io_notty),
    IO("posix_openpt", g_posix_openpt), IO("getpt", g_getpt), IO("grantpt", g_grantpt), IO("unlockpt", g_unlockpt),
    IO("ptsname_r", g_ptsname_r), IO("ptsname", g_ptsname), IO("openpty", g_openpty), IO("forkpty", g_forkpty),
    IO("readv", g_readv), IO("writev", g_writev), IO("preadv", g_preadv), IO("pwritev", g_pwritev), IO("preadv64", g_preadv64),
    IO("pwritev64", g_pwritev64), IO("vmsplice", g_vmsplice), IO("lseek", g_lseek), IO("lseek64", g_lseek64),
    IO("ftruncate", g_ftruncate), IO("ftruncate64", g_ftruncate64), IO("truncate", g_truncate),
    IO("posix_fadvise", g_posix_fadvise), IO("posix_fadvise64", g_posix_fadvise64), IO("posix_fallocate", g_posix_fallocate), IO("fallocate", g_fallocate), IO("fallocate64", g_fallocate64),
    IO("fsync", g_fsync), IO("fdatasync", g_fsync), IO("sync", g_sync),
    IO("stat", g_stat_said), IO("stat64", g_stat_said), IO("lstat", g_lstat_said), IO("lstat64", g_lstat_said),
    IO("fstat", g_fstat), IO("fstat64", g_fstat), IO("fstatat", g_fstatat_said), IO("fstatat64", g_fstatat_said),
    IO("access", g_access_said), IO("faccessat", g_faccessat_said),
    IO("statfs", g_statfs_fn), IO("statfs64", g_statfs_fn), IO("fstatfs", g_fstatfs_fn), IO("fstatfs64", g_fstatfs_fn),
    IO("statvfs", g_statvfs_fn), IO("fstatvfs", g_fstatvfs_fn),
    /* (With 32-bit counts on a 32-bit Android, as the plain ones: the two structures are the same there.) */
    IO("statvfs64", g_statvfs_fn), IO("fstatvfs64", g_fstatvfs_fn),
    IO("unlink", g_unlink), IO("unlinkat", g_unlinkat), IO("rmdir", g_rmdir), IO("mkdir", g_mkdir), IO("mkdirat", g_mkdirat),
    IO("remove", g_remove), IO("rename", g_rename), IO("renameat", g_renameat),
    IO("chdir", g_chdir), IO("getcwd", g_getcwd), IO("realpath", g_realpath), IO("readlink", g_readlink_said),
    IO("chmod", g_chmod), IO("fchmod", g_fchmod), IO("chown", g_chown), IO("lchown", g_chown), IO("utime", g_utime),
    IO("utimes", g_utimes), IO("lutimes", g_utimes), IO("futimes", g_futimes), IO("link", g_fail_link), IO("symlink", g_fail_link),
    IO("readlinkat", g_readlinkat_said), IO("symlinkat", g_symlinkat), IO("linkat", g_linkat), IO("chroot", g_chroot), IO("utimensat", g_utimensat), IO("futimens", g_futimens), IO("futimesat", g_futimesat),
    IO("umask", g_umask), IO("flock", g_flock),
    IO("fchown", g_ok_fd), IO("fchownat", g_fchownat),
    IO("opendir", g_opendir_said), IO("fdopendir", g_fdopendir), IO("readdir", g_readdir), IO("readdir64", g_readdir),
    IO("readdir_r", g_readdir_r), IO("readdir64_r", g_readdir_r), IO("closedir", g_closedir), IO("rewinddir", g_rewinddir),
    IO("telldir", g_telldir), IO("seekdir", g_seekdir), IO("dirfd", g_dirfd), IO("scandir", g_scandir), IO("scandir64", g_scandir), IO("scandirat", g_scandirat), IO("scandirat64", g_scandirat),
    IO("ftw", g_ftw_fn), IO("ftw64", g_ftw_fn), IO("nftw", g_nftw), IO("nftw64", g_nftw),
    IO("alphasort", g_alphasort), IO("alphasort64", g_alphasort), IO("getdents64", g_getdents64),
    IO("pipe", g_pipe), IO("pipe2", g_pipe2), IO("eventfd", g_eventfd), IO("signalfd", g_signalfd), IO("memfd_create", g_memfd_create),
    IO("eventfd_read", g_eventfd_read), IO("eventfd_write", g_eventfd_write), IO("fchmodat", g_fchmodat),
    IO("timerfd_create", g_timerfd_create), IO("timerfd_settime", g_timerfd_settime), IO("timerfd_gettime", g_timerfd_gettime), IO("dup", g_dup), IO("dup2", g_dup2), IO("dup3", g_dup3),
    IO("fcntl", g_fcntl), IO("__fcntl64", g_fcntl), IO("ioctl", g_ioctl), IO("isatty", g_isatty),
    IO("poll", g_poll), IO("__poll_chk", g_poll), IO("ppoll", g_ppoll), IO("__ppoll_chk", g_ppoll), IO("select", g_select),
    IO("pselect", g_pselect), IO("epoll_create", g_epoll_create), IO("epoll_create1", g_epoll_create1), IO("epoll_ctl", g_epoll_ctl),
    IO("epoll_wait", g_epoll_wait), IO("epoll_pwait", g_epoll_pwait),
    MG_END
};
