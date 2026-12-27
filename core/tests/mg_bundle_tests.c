/*
 * Bundles of split APKs, unpacked as the shell unpacks them (megler_bundle_unpack), and the APK report of what comes out
 * (megler_apk_report_splits), on both hosts:
 *
 *   mg_tests --bundles <test apps folder> <scratch folder> [folder of real bundles]
 *
 * The test app `splits` (core/tests/app/splits, tools/build-split-app.py) comes as splits.apks in bundletool's layout and
 * splits.xapk in APKPure's, each with splits for three processors, three densities, three languages, a feature split and
 * an asset pack, the .xapk with an icon and an expansion file. Checked: which splits are kept and which are left out and
 * why, the files and the record they leave, the expansion file in the app's own storage, the icon found in a density
 * split, the report of the app as one; a second unpacking over the first, which leaves nothing of the first behind; a
 * damaged bundle and one with no base, which leave nothing at all. Bundles made here from the app's APKs (a stored ZIP
 * written by this file) stand for a bundle whose native code is for 64-bit ARM alone.
 *
 * The real bundles are the three the phone's owner has (copied from their Downloads; none is in the repository):
 * BiP 4.2.42 (.apks: its base, splits for four processors and seven densities), MangaDex 1.0.0.0 (.xapk: eighteen
 * languages, one density, an icon) and Magnit 8.107.1 (.apks with APKPure's manifest.json: native code for arm64-v8a
 * alone). Each is left out with a line when it is not in the folder. Everything unpacked is removed again.
 */
#include <stdio.h>
#include <stdlib.h>

#include "../include/megler.h"
#include "../src/apk/mg_apk.h"
#include "../src/apk/mg_json.h"
#include "../src/mg_base.h"
#include "../src/host/mg_host.h"
#include "../src/zip/mg_zip.h"
#include "mg_tests.h"
#include "zlib.h"

const char *megler_data_dir(void);

static int g_checks, g_failed;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

#define CHECK(cond)                                                    \
    do {                                                               \
        g_checks++;                                                    \
        if (!(cond)) {                                                 \
            g_failed++;                                                \
            say("  FAIL %s:%d: %s", __FILE__, __LINE__, #cond);        \
        }                                                              \
    } while (0)

/* --------------------------------------------------------------- helpers */

static bool exists(const char *path)
{
    mg_stat st;
    return mg_path_stat(path, &st, NULL);
}

static u64 size_of(const char *path)
{
    mg_stat st;
    return mg_path_stat(path, &st, NULL) ? st.size : 0;
}

/* The "name"s of the objects in the array `key` of a JSON object, into names; how many. */
static int names_in(const char *json, const char *key, char names[][96], int max)
{
    const char *end = json + strlen(json), *list = mg_json_member(json, end, key), *at = NULL;
    int n = 0;
    while (list && n < max && mg_json_next(list, end, &at)) {
        const char *v = mg_json_member(at, end, "name");
        if (v && mg_json_string(v, end, names[n], sizeof(names[0]))) n++;
        else if (mg_json_string(at, end, names[n], sizeof(names[0]))) n++;
    }
    return n;
}

static bool has_name(char names[][96], int n, const char *name)
{
    int i;
    for (i = 0; i < n; i++)
        if (!strcmp(names[i], name)) return true;
    return false;
}

/* The names of the array as one text, "a,b,c", for the log and to compare whole. */
static void joined(char names[][96], int n, char *out, size_t cap)
{
    int i;
    out[0] = 0;
    for (i = 0; i < n; i++) snprintf(out + strlen(out), cap - strlen(out), "%s%s", i ? "," : "", names[i]);
}

/* The "why" a left-out split was given in the answer: the text after its name. */
static bool left_out_because(const char *json, const char *name, const char *why_part)
{
    const char *end = json + strlen(json), *list = mg_json_member(json, end, "leftOut"), *at = NULL;
    while (list && mg_json_next(list, end, &at)) {
        char text[200];
        const char *v = mg_json_member(at, end, "name"), *w = mg_json_member(at, end, "why");
        if (!v || !mg_json_string(v, end, text, sizeof(text)) || strcmp(text, name)) continue;
        return w && mg_json_string(w, end, text, sizeof(text)) && strstr(text, why_part) != NULL;
    }
    return false;
}

typedef struct seen_progress {
    int calls;
    u64 last_done, last_total;
    bool backwards;
} seen_progress;

static MEGLER_CB void progress(void *user, uint64_t done, uint64_t total)
{
    seen_progress *p = (seen_progress *)user;
    if (p->calls && done < p->last_done) p->backwards = true;
    p->calls++;
    p->last_done = done;
    p->last_total = total;
}

/* Every file of a folder and its subfolders, and the folder: what the tests unpacked, taken away again. */
static void remove_tree(const char *dir);

static MG_HOSTCB void remove_one(const char *name, bool is_dir, void *user)
{
    char *path = mg_sprintf("%s/%s", (const char *)user, name);
    if (is_dir) remove_tree(path);
    else mg_path_remove(path, NULL);
    free(path);
}

static void remove_tree(const char *dir)
{
    mg_path_list(dir, remove_one, (void *)dir, NULL);
    mg_path_rmdir(dir, NULL);
}

/* ------------------------------------------------- a ZIP archive, stored */

typedef struct zip_out {
    mg_file *f;
    u64 at;
    struct {
        char name[120];
        u32 crc, size, csize;
        u16 method;                    /* 0 stored; 8 deflated (zip_add_big) */
        u64 offset;
    } e[64];
    int n;
} zip_out;

static void put16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put32(u8 *p, u32 v) { put16(p, v & 0xFFFF); put16(p + 2, v >> 16); }

static void zip_write(zip_out *z, const void *data, size_t n)
{
    int err = 0;
    mg_file_write(z->f, data, n, &err);
    z->at += n;
}

static void zip_add(zip_out *z, const char *name, const u8 *data, u32 size)
{
    u8 h[30];
    u32 crc = (u32)crc32(crc32(0L, Z_NULL, 0), data, size);
    size_t nlen = strlen(name);
    if (z->n >= (int)MG_COUNT(z->e)) return;
    memset(h, 0, sizeof(h));
    put32(h, 0x04034b50u);
    put16(h + 4, 20);
    put16(h + 12, 0x21);
    put32(h + 14, crc);
    put32(h + 18, size);
    put32(h + 22, size);
    put16(h + 26, (u32)nlen);
    mg_strlcpy(z->e[z->n].name, name, sizeof(z->e[0].name));
    z->e[z->n].crc = crc;
    z->e[z->n].size = z->e[z->n].csize = size;
    z->e[z->n].method = 0;
    z->e[z->n].offset = z->at;
    z->n++;
    zip_write(z, h, sizeof(h));
    zip_write(z, name, nlen);
    zip_write(z, data, size);
}

/*
 * A large entry that is mostly nothing: `head` at its start, `tail` at `tail_at`, zeros between and to `total`. Stored, the
 * zeros are not written but skipped (a hole, where the filesystem keeps one); deflated, they are a few kilobytes. False when
 * it could not be written.
 */
static bool zip_add_big(zip_out *z, const char *name, bool deflated, const u8 *head, u32 head_n, const u8 *tail, u32 tail_n, u32 tail_at, u32 total)
{
    enum { PIECE = 1 << 20 };
    u8 h[30], *zeros = (u8 *)calloc(1, PIECE), *packed = NULL;
    size_t nlen = strlen(name), packed_n = 0, packed_cap = 0;
    u32 crc = (u32)crc32(0L, Z_NULL, 0), at;
    z_stream s;
    int err = 0;
    bool ok = zeros && z->n < 32 && head_n <= tail_at && tail_at + tail_n <= total;
    memset(&s, 0, sizeof(s));
    if (ok && deflated) ok = deflateInit2(&s, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK;
    /* The bytes in order: the CRC over all of them, and deflated as they come. */
    for (at = 0; ok && at <= total;) {
        const u8 *p;
        u32 n;
        if (at < head_n) {
            p = head + at;
            n = head_n - at;
        } else if (at >= tail_at && at < tail_at + tail_n) {
            p = tail + (at - tail_at);
            n = tail_at + tail_n - at;
        } else {
            u32 next = at < tail_at ? tail_at : total;
            p = zeros;
            n = next - at > PIECE ? PIECE : next - at;
        }
        crc = (u32)crc32(crc, p, n);
        if (deflated) {
            int flush = at + n == total ? Z_FINISH : Z_NO_FLUSH, r;
            s.next_in = (Bytef *)p;
            s.avail_in = n;
            do {
                if (packed_cap - packed_n < 65536) {
                    u8 *grown = (u8 *)realloc(packed, packed_cap + (1 << 20));
                    if (!grown) {
                        ok = false;
                        break;
                    }
                    packed = grown;
                    packed_cap += 1 << 20;
                }
                s.next_out = packed + packed_n;
                s.avail_out = (uInt)(packed_cap - packed_n);
                r = deflate(&s, flush);
                packed_n = packed_cap - s.avail_out;
            } while (ok && (s.avail_in || (flush == Z_FINISH && r != Z_STREAM_END)));
        }
        at += n;
        if (at == total) break;
    }
    if (deflated) deflateEnd(&s);
    if (ok) {
        memset(h, 0, sizeof(h));
        put32(h, 0x04034b50u);
        put16(h + 4, 20);
        put16(h + 8, deflated ? 8 : 0);
        put16(h + 12, 0x21);
        put32(h + 14, crc);
        put32(h + 18, deflated ? (u32)packed_n : total);
        put32(h + 22, total);
        put16(h + 26, (u32)nlen);
        mg_strlcpy(z->e[z->n].name, name, sizeof(z->e[0].name));
        z->e[z->n].crc = crc;
        z->e[z->n].size = total;
        z->e[z->n].csize = deflated ? (u32)packed_n : total;
        z->e[z->n].method = deflated ? 8 : 0;
        z->e[z->n].offset = z->at;
        z->n++;
        zip_write(z, h, sizeof(h));
        zip_write(z, name, nlen);
        if (deflated) {
            zip_write(z, packed, packed_n);
        } else {
            /* The head, the tail where it goes, and the file's position past the end: nothing written between. */
            ok = mg_file_pwrite(z->f, head, head_n, z->at, &err) == (i64)head_n && mg_file_pwrite(z->f, tail, tail_n, z->at + tail_at, &err) == (i64)tail_n;
            if (tail_at + tail_n < total) ok = ok && mg_file_pwrite(z->f, zeros, 1, z->at + total - 1, &err) == 1;
            z->at += total;
            ok = ok && mg_file_seek(z->f, (i64)z->at, 0, &err) == (i64)z->at;
        }
    }
    free(zeros);
    free(packed);
    return ok;
}

static void zip_end(zip_out *z)
{
    u64 start = z->at;
    u8 h[46], end[22];
    int i;
    for (i = 0; i < z->n; i++) {
        size_t nlen = strlen(z->e[i].name);
        memset(h, 0, sizeof(h));
        put32(h, 0x02014b50u);
        put16(h + 4, 20);
        put16(h + 6, 20);
        put16(h + 10, z->e[i].method);
        put16(h + 14, 0x21);
        put32(h + 16, z->e[i].crc);
        put32(h + 20, z->e[i].csize);
        put32(h + 24, z->e[i].size);
        put16(h + 28, (u32)nlen);
        put32(h + 42, (u32)z->e[i].offset);
        zip_write(z, h, sizeof(h));
        zip_write(z, z->e[i].name, nlen);
    }
    memset(end, 0, sizeof(end));
    put32(end, 0x06054b50u);
    put16(end + 8, (u32)z->n);
    put16(end + 10, (u32)z->n);
    put32(end + 12, (u32)(z->at - start));
    put32(end + 16, (u32)start);
    zip_write(z, end, sizeof(end));
    mg_file_close(z->f);
}

/* A bundle of some of the APKs of another (their names there, and the names they get in this one). */
static bool make_bundle(const char *from, const char *to, const char *const *names, const char *const *as, int n)
{
    mg_zip src;
    zip_out z;
    char err[160];
    int i, ferr = 0;
    if (!mg_zip_open(&src, from, err, sizeof(err))) return false;
    memset(&z, 0, sizeof(z));
    z.f = mg_file_open(to, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &ferr);
    if (!z.f) {
        mg_zip_close(&src);
        return false;
    }
    for (i = 0; i < n; i++) {
        const mg_zip_entry *e = mg_zip_find(&src, names[i]);
        size_t size = 0;
        u8 *data = e ? mg_zip_read(&src, e, 64u << 20, &size) : NULL;
        if (data) zip_add(&z, as[i], data, (u32)size);
        free(data);
    }
    zip_end(&z);
    mg_zip_close(&src);
    return true;
}

/* ------------------------------------------------------- the test app */

/* The splits the test app's bundles keep at 320 dpi with English and Russian, by the names their manifests give. */
static const char *const k_kept[] = { "config.armeabi_v7a", "config.en", "config.mdpi", "config.ru", "config.xxhdpi", "extra", "pack", "pack1", "pack2",
                                      "pack3", "pack4", "pack5" };

static char *unpack(const char *bundle, const char *apk, const char *splits, int dpi, const char *languages, seen_progress *p)
{
    char *json;
    u64 started = mg_time_monotonic_ns();
    json = megler_bundle_unpack(bundle, apk, splits, dpi, languages, p ? progress : NULL, p);
    say("  %s: %s (%.0f ms)", bundle, json ? json : "(nothing)", (double)(mg_time_monotonic_ns() - started) / 1e6);
    return json;
}

static void test_app_bundle(const char *java_dir, const char *scratch, const char *data_dir, bool xapk)
{
    char *bundle = mg_sprintf("%s/splits.%s", java_dir, xapk ? "xapk" : "apks"), *dir = mg_sprintf("%s/%s", scratch, xapk ? "x" : "a");
    char *apk = mg_sprintf("%s/splits.apk", dir), *splits = mg_sprintf("%s/splits.apk.splits", dir), *json, *report, *path;
    char names[32][96], text[600];
    seen_progress p;
    uint8_t *icon = NULL;
    size_t icon_size = 0;
    int n, i;
    say("the test app's %s, unpacked for a screen of 320 dpi, in English and Russian", xapk ? ".xapk (APKPure's layout)" : ".apks (bundletool's layout)");
    if (!exists(bundle)) {
        say("  (no %s: tools/build-test-app.sh makes it; these checks are left out)", bundle);
        free(bundle);
        free(dir);
        free(apk);
        free(splits);
        return;
    }
    mg_path_mkdirs(dir);
    memset(&p, 0, sizeof(p));
    json = unpack(bundle, apk, splits, 320, "en,ru", &p);
    CHECK(json && strstr(json, "\"ok\":true") && strstr(json, "\"package\":\"megler.test.splits\"") && strstr(json, "\"versionCode\":7"));
    n = names_in(json ? json : "{}", "splits", names, 32);
    joined(names, n, text, sizeof(text));
    say("  kept: %s", text);
    CHECK(n == (int)MG_COUNT(k_kept));
    for (i = 0; i < (int)MG_COUNT(k_kept); i++) {
        CHECK(has_name(names, n, k_kept[i]));
        path = mg_sprintf("%s/split_%s.apk", splits, k_kept[i]);
        CHECK(exists(path));
        free(path);
    }
    /* Left out by their names, without being unpacked: the other processors, the third density, the third language. */
    n = names_in(json ? json : "{}", "leftOut", names, 32);
    joined(names, n, text, sizeof(text));
    say("  left out: %s", text);
    CHECK(n == (xapk ? 4 : 5));
    CHECK(left_out_because(json, "config.arm64_v8a", "arm64-v8a") && left_out_because(json, "config.x86", "x86"));
    CHECK(left_out_because(json, "config.ldpi", "density (120 dpi)") && left_out_because(json, "config.de", "language (de)"));
    if (!xapk) CHECK(left_out_because(json, "standalone-armeabi_v7a.apk", "standalone"));
    CHECK(json && strstr(json, "\"abi\":\"arm64-v8a\"") && strstr(json, "\"abi\":\"x86\""));
    path = mg_sprintf("%s/splits.apk.splits/config.arm64_v8a.apk", dir);
    CHECK(!exists(path));
    free(path);
    CHECK(exists(apk) && size_of(apk) > 1000);
    /* Nothing of the work is left: no part files, no work folder. */
    path = mg_sprintf("%s.part", apk);
    CHECK(!exists(path));
    free(path);
    path = mg_sprintf("%s.part", splits);
    CHECK(!exists(path));
    free(path);
    /* The record beside the splits is the answer. */
    path = mg_sprintf("%s/bundle.json", splits);
    {
        size_t size = 0;
        char *record = (char *)mg_file_read_all(path, &size);
        CHECK(record && json && size == strlen(json) && !memcmp(record, json, size));
        free(record);
    }
    free(path);
    CHECK(p.calls > 0 && !p.backwards && p.last_done == p.last_total && p.last_total > 0);
    say("  progress: %d calls, %llu of %llu bytes at the end", p.calls, (unsigned long long)p.last_done, (unsigned long long)p.last_total);

    /* The expansion file of the .xapk, in the app's own Android/obb, where it finds it when it runs. */
    path = mg_sprintf("%s/apps/megler.test.splits/sdcard/Android/obb/megler.test.splits/main.7.megler.test.splits.obb", data_dir);
    if (xapk) {
        size_t size = 0;
        char *obb = (char *)mg_file_read_all(path, &size);
        CHECK(obb && size == 41 && !memcmp(obb, "the expansion file of megler.test.splits\n", 41));
        CHECK(json && strstr(json, "\"to\":\"/storage/emulated/0/Android/obb/megler.test.splits/main.7.megler.test.splits.obb\""));
        free(obb);
    } else {
        CHECK(!exists(path));
    }
    free(path);
    path = mg_sprintf("%s/icon.png", splits);
    CHECK(exists(path) == xapk);
    free(path);

    report = mg_wp81_apk_report(apk, splits, false);
    CHECK(report && strstr(report, "\"package\":\"megler.test.splits\"") && strstr(report, "\"versionCode\":7"));
    CHECK(report && strstr(report, "\"runnable\":true") && !strstr(report, "\"archive\":true"));
    megler_free(report);
    /* The report of the app as one. */
    report = megler_apk_report_splits(apk, splits);
    say("  report: %s", report ? report : "(none)");
    CHECK(report && strstr(report, "\"ok\":true") && strstr(report, "\"package\":\"megler.test.splits\"") && strstr(report, "\"versionName\":\"1.7\""));
    CHECK(report && strstr(report, "\"abi\":\"armeabi-v7a\"") && strstr(report, "\"engine\":\"java\"") && strstr(report, "\"runnable\":true"));
    CHECK(report && strstr(report, "\"abis\":[\"armeabi-v7a\",\"arm64-v8a\",\"x86\"]"));
    CHECK(report && strstr(report, "\"name\":\"libsplitlib.so\"") && strstr(report, "\"hasIcon\":true"));
    n = names_in(report ? report : "{}", "splits", names, 32);
    CHECK(n == (int)MG_COUNT(k_kept));
    n = names_in(report ? report : "{}", "splitsLeftOut", names, 32);
    CHECK(n == (xapk ? 4 : 5) && has_name(names, n, "config.arm64_v8a"));
    megler_free(report);
    /* The icon is in the density split alone (the base has no picture of it). */
    CHECK(megler_apk_icon_splits(apk, splits, &icon, &icon_size) && icon_size > 8 && !memcmp(icon, "\x89PNG", 4));
    megler_free(icon);
    icon = NULL;
    CHECK(!megler_apk_icon(apk, &icon, &icon_size));
    megler_free(icon);
    megler_free(json);

    /* Again over the first: a split the folder had that the bundle has not is gone, the rest as before. */
    path = mg_sprintf("%s/split_config.fr.apk", splits);
    mg_file_write_all(path, "stale", 5);
    json = unpack(bundle, apk, splits, 320, "en", NULL);
    CHECK(json && strstr(json, "\"ok\":true") && !exists(path));
    n = names_in(json ? json : "{}", "splits", names, 32);
    CHECK(n == (int)MG_COUNT(k_kept) - 1 && !has_name(names, n, "config.ru") && has_name(names, n, "config.en"));
    free(path);
    path = mg_sprintf("%s/split_config.ru.apk", splits);
    CHECK(!exists(path));
    free(path);
    megler_free(json);
    remove_tree(dir);
    free(bundle);
    free(dir);
    free(apk);
    free(splits);
}

/* The base alone, which says it needs its splits; a damaged bundle; one with no base; one whose native code is for arm64 alone. */
/* The names of an archive's entries, for copying it whole. */
typedef struct entry_names {
    char names[32][96];
    int n;
} entry_names;

static void name_seen(const mg_zip_entry *e, void *user)
{
    entry_names *w = (entry_names *)user;
    if (w->n < 32) mg_strlcpy(w->names[w->n++], e->name, sizeof(w->names[0]));
}

/*
 * A Flutter app: the natives test app with Flutter's engine and an app's Dart code beside its libraries (libflutter.so,
 * libapp.so; their bytes do not matter to the report). It is a Java app that the Java driver runs, and the report says it
 * is built with Flutter. It was taken for an engine of its own, with no driver: "there is no driver for that engine yet".
 */
/*
 * A Java app (the natives test app) with libraries of an engine's added, each a few bytes of an ELF header: its report
 * says `engine` ("java" but for test_engine_app_as), runnable, and carries the engine's note, and `note2` too when it is
 * not NULL.
 */
static void test_engine_app_as(const char *java_dir, const char *scratch, const char *what, const char *const *libs, int nlibs, const char *engine,
                               const char *note, const char *note2)
{
    char *from = mg_sprintf("%s/natives.apk", java_dir), *dir = mg_sprintf("%s/%s", scratch, what), *apk = mg_sprintf("%s/%s.apk", dir, what), *report;
    static entry_names names;
    static const u8 elf[] = { 0x7F, 'E', 'L', 'F', 1, 1, 1, 0 };
    mg_zip src;
    zip_out z;
    char err[160];
    int i, ferr = 0;
    say("a %s app", what);
    if (!exists(from) || !mg_zip_open(&src, from, err, sizeof(err))) {
        say("  (no %s: tools/build-test-app.sh makes it; these checks are left out)", from);
        goto done;
    }
    mg_path_mkdirs(dir);
    memset(&names, 0, sizeof(names));
    mg_zip_each(&src, "", name_seen, &names);
    memset(&z, 0, sizeof(z));
    z.f = mg_file_open(apk, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &ferr);
    if (!z.f) {
        mg_zip_close(&src);
        CHECK(false);
        goto done;
    }
    for (i = 0; i < names.n; i++) {
        const mg_zip_entry *e = mg_zip_find(&src, names.names[i]);
        size_t size = 0;
        u8 *data = e ? mg_zip_read(&src, e, 64u << 20, &size) : NULL;
        if (data) zip_add(&z, names.names[i], data, (u32)size);
        free(data);
    }
    for (i = 0; i < nlibs; i++) {
        char *entry = mg_sprintf("lib/armeabi-v7a/%s", libs[i]);
        zip_add(&z, entry, elf, sizeof(elf));
        free(entry);
    }
    zip_end(&z);
    mg_zip_close(&src);
    report = megler_apk_report(apk);
    say("  %s", report ? report : "(no report)");
    {
        char want[64];
        snprintf(want, sizeof(want), "\"engine\":\"%s\"", engine);
        CHECK(report && strstr(report, want) && strstr(report, "\"runnable\":true") && strstr(report, note) && (!note2 || strstr(report, note2)));
    }
    megler_free(report);
done:
    free(apk);
    free(dir);
    free(from);
}

static void test_engine_app(const char *java_dir, const char *scratch, const char *what, const char *const *libs, int nlibs, const char *note,
                            const char *note2)
{
    test_engine_app_as(java_dir, scratch, what, libs, nlibs, "java", note, note2);
}

/* ------------------------------------- a large library's NativeActivity entry */

/* The parts of the 32-bit ARM ELF test_big_library makes: its first 4 KB with the headers and the symbol tables, and 4 KB at 40 MB with its dynamic section. */
enum { BIG_HEAD = 0x1000, BIG_TAIL = 0x1000, BIG_DATA = 40u << 20, BIG_DATA_VADDR = BIG_DATA + 0x10000 };

static u32 gnu_hash_of(const char *s)
{
    u32 h = 5381;
    while (*s) h = h * 33 + (u8)*s++;
    return h;
}

static u32 sysv_hash_of(const char *s)
{
    u32 h = 0, g;
    while (*s) {
        h = (h << 4) + (u8)*s++;
        g = h & 0xF0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

/*
 * The head and the tail of a library of 40 MB + 4 KB whose dynamic section is at 40 MB, past the first 32 MB, where its
 * second segment begins (as a large library's data comes after all its code); its symbol tables at its start. Its dynamic
 * symbols: JNI_OnLoad, and ANativeActivity_onCreate -- defined (`entry`) or an import. Found through a GNU hash table, a
 * SysV one, or both.
 */
static void big_library(u8 *head, u8 *tail, bool entry, bool gnu, bool sysv)
{
    static const char strtab[] = "\0JNI_OnLoad\0ANativeActivity_onCreate";
    const u32 symtab_at = 0x100, strtab_at = 0x200, hash_at = 0x300, gnu_at = 0x400, onload = 1, create = 12;
    /* The symbols in the order a linker gives them: the imports first, those GNU's table does not hash. */
    u32 names[3], defined[3], symoff, i, d = 0, nsyms = 3;
    u8 *p;
    memset(head, 0, BIG_HEAD);
    memset(tail, 0, BIG_TAIL);
    names[0] = 0;
    defined[0] = 0;
    if (entry) {
        names[1] = onload, defined[1] = 1, names[2] = create, defined[2] = 1;
        symoff = 1;
    } else {
        names[1] = create, defined[1] = 0, names[2] = onload, defined[2] = 1;
        symoff = 2;
    }
    /* The ELF header: 32-bit, little-endian, a shared object for ARM, three program headers right after it. */
    memcpy(head, "\177ELF\1\1\1", 7);
    put16(head + 16, 3);
    put16(head + 18, 40);
    put32(head + 20, 1);
    put32(head + 28, 52);
    put32(head + 36, 0x05000000u);
    put16(head + 40, 52);
    put16(head + 42, 32);
    put16(head + 44, 3);
    put16(head + 46, 40);
    /* PT_LOAD of the code (the head and the hole), PT_LOAD of the data at 40 MB (at another address), PT_DYNAMIC in it. */
    p = head + 52;
    put32(p, 1), put32(p + 4, 0), put32(p + 8, 0), put32(p + 12, 0), put32(p + 16, BIG_DATA), put32(p + 20, BIG_DATA), put32(p + 24, 5), put32(p + 28, 0x1000);
    p += 32;
    put32(p, 1), put32(p + 4, BIG_DATA), put32(p + 8, BIG_DATA_VADDR), put32(p + 12, BIG_DATA_VADDR), put32(p + 16, BIG_TAIL), put32(p + 20, BIG_TAIL),
        put32(p + 24, 6), put32(p + 28, 0x1000);
    p += 32;
    put32(p, 2), put32(p + 4, BIG_DATA), put32(p + 8, BIG_DATA_VADDR), put32(p + 12, BIG_DATA_VADDR), put32(p + 16, 8 * 8), put32(p + 20, 8 * 8), put32(p + 24, 6),
        put32(p + 28, 4);
    /* .dynsym and .dynstr */
    for (i = 1; i < nsyms; i++) {
        p = head + symtab_at + i * 16;
        put32(p, names[i]);
        put32(p + 4, defined[i] ? 0x2000 + i * 16 : 0);
        p[12] = 0x12;               /* global, a function */
        put16(p + 14, defined[i] ? 7 : 0);
    }
    memcpy(head + strtab_at, strtab, sizeof(strtab));
    /* .hash: two buckets, the chains through all three symbols */
    if (sysv) {
        u32 bucket[2] = { 0, 0 }, chain[3] = { 0, 0, 0 };
        for (i = 1; i < nsyms; i++) {
            u32 b = sysv_hash_of(strtab + names[i]) % 2;
            chain[i] = bucket[b];
            bucket[b] = i;
        }
        put32(head + hash_at, 2);
        put32(head + hash_at + 4, nsyms);
        for (i = 0; i < 2; i++) put32(head + hash_at + 8 + i * 4, bucket[i]);
        for (i = 0; i < nsyms; i++) put32(head + hash_at + 16 + i * 4, chain[i]);
    }
    /* .gnu.hash: one bucket, a bloom word that lets everything through, the defined symbols' chain */
    if (gnu) {
        put32(head + gnu_at, 1);
        put32(head + gnu_at + 4, symoff);
        put32(head + gnu_at + 8, 1);
        put32(head + gnu_at + 12, 5);
        put32(head + gnu_at + 16, 0xFFFFFFFFu);
        put32(head + gnu_at + 20, symoff);
        for (i = symoff; i < nsyms; i++) put32(head + gnu_at + 24 + (i - symoff) * 4, (gnu_hash_of(strtab + names[i]) & ~1u) | (i == nsyms - 1 ? 1u : 0u));
    }
    /* .dynamic */
    p = tail;
    if (sysv) put32(p + d * 8, 4), put32(p + d * 8 + 4, hash_at), d++;
    if (gnu) put32(p + d * 8, 0x6ffffef5u), put32(p + d * 8 + 4, gnu_at), d++;
    put32(p + d * 8, 5), put32(p + d * 8 + 4, strtab_at), d++;
    put32(p + d * 8, 6), put32(p + d * 8 + 4, symtab_at), d++;
    put32(p + d * 8, 10), put32(p + d * 8 + 4, (u32)sizeof(strtab)), d++;
    put32(p + d * 8, 11), put32(p + d * 8 + 4, 16), d++;
}

/*
 * microG's Google Play services known by their manifest. MicroG RE 6.1.4 (app.revanced.android.gms) has no file under
 * org/microg/, which was all that told a microG from Google's own: it was not registered as a microG of another name, and
 * YouTube ReVanced Extended, which asks for it, had Google's own Google Play services, MicroG RE beside them as another
 * app's services; it ended 4 s after its start ("Failed to fetch kids onboarding status"). Here APKs of a binary manifest
 * alone: a package ending in .android.gms with a service org.microg.gms.gcm.McsService is microG's; the same package with
 * a service of another name is not, nor is a package of another name with microG's service.
 */
static void axml_put(u8 *b, u32 *n, const void *data, u32 size)
{
    memcpy(b + *n, data, size);
    *n += size;
}
static void axml_u16(u8 *b, u32 *n, u32 v) { put16(b + *n, v); *n += 2; }
static void axml_u32(u8 *b, u32 *n, u32 v) { put32(b + *n, v); *n += 4; }
/* An element's start: one attribute at most, a string (`name` and `value` are indexes into the pool). */
static void axml_start(u8 *b, u32 *n, u32 tag, int nattrs, u32 name, u32 value)
{
    axml_u16(b, n, 0x0102), axml_u16(b, n, 16), axml_u32(b, n, 36 + 20 * (u32)nattrs), axml_u32(b, n, 1), axml_u32(b, n, 0xFFFFFFFFu);
    axml_u32(b, n, 0xFFFFFFFFu), axml_u32(b, n, tag), axml_u16(b, n, 20), axml_u16(b, n, 20), axml_u16(b, n, (u32)nattrs);
    axml_u16(b, n, 0), axml_u16(b, n, 0), axml_u16(b, n, 0);
    if (nattrs) {
        axml_u32(b, n, 0xFFFFFFFFu), axml_u32(b, n, name), axml_u32(b, n, value);
        axml_u16(b, n, 8), b[(*n)++] = 0, b[(*n)++] = 0x03, axml_u32(b, n, value);
    }
}
static void axml_end(u8 *b, u32 *n, u32 tag)
{
    axml_u16(b, n, 0x0103), axml_u16(b, n, 16), axml_u32(b, n, 24), axml_u32(b, n, 1), axml_u32(b, n, 0xFFFFFFFFu);
    axml_u32(b, n, 0xFFFFFFFFu), axml_u32(b, n, tag);
}
/* An APK whose manifest is <manifest package=`package`><application><service android:name=`service`/>, and its report. */
static char *microg_report(const char *scratch, const char *package, const char *service, bool *components)
{
    const char *strings[7];
    static mg_apk_info info;
    u8 b[2048];
    u32 n = 0, pool_at, i;
    char *apk = mg_sprintf("%s/microg-check.apk", scratch), *report = NULL;
    zip_out z;
    int ferr = 0;
    strings[0] = "name", strings[1] = "package", strings[2] = "manifest", strings[3] = "application", strings[4] = "service";
    strings[5] = package, strings[6] = service;
    axml_u16(b, &n, 0x0003), axml_u16(b, &n, 8), axml_u32(b, &n, 0);
    /* The string pool, UTF-8: each string's length twice (characters, bytes), the bytes and a zero. */
    pool_at = n;
    axml_u16(b, &n, 0x0001), axml_u16(b, &n, 28), axml_u32(b, &n, 0), axml_u32(b, &n, 7), axml_u32(b, &n, 0), axml_u32(b, &n, 0x100);
    axml_u32(b, &n, 28 + 7 * 4), axml_u32(b, &n, 0);
    {
        u32 off = 0;
        for (i = 0; i < 7; i++) axml_u32(b, &n, off), off += (u32)strlen(strings[i]) + 3;
    }
    for (i = 0; i < 7; i++) {
        u32 len = (u32)strlen(strings[i]);
        b[n++] = (u8)len, b[n++] = (u8)len;
        axml_put(b, &n, strings[i], len + 1);
    }
    while (n & 3) b[n++] = 0;
    put32(b + pool_at + 4, n - pool_at);
    /* The resource map: string 0, "name", is android:name. */
    axml_u16(b, &n, 0x0180), axml_u16(b, &n, 8), axml_u32(b, &n, 12), axml_u32(b, &n, 0x01010003u);
    axml_start(b, &n, 2, 1, 1, 5);
    axml_start(b, &n, 3, 0, 0, 0);
    axml_start(b, &n, 4, 1, 0, 6);
    axml_end(b, &n, 4), axml_end(b, &n, 3), axml_end(b, &n, 2);
    put32(b + 4, n);
    memset(&z, 0, sizeof(z));
    z.f = mg_file_open(apk, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &ferr);
    CHECK(z.f != NULL);
    if (z.f) {
        zip_add(&z, "AndroidManifest.xml", b, n);
        zip_end(&z);
        report = megler_apk_report(apk);
        *components = mg_apk_read_info(apk, &info) && info.microg_components;
        CHECK(!mg_apk_is_microg(apk));
        say("  %s, %s: %s", package, service, report ? report : "(no report)");
    }
    mg_path_remove(apk, NULL);
    free(apk);
    return report;
}
static void test_microg_manifest(const char *scratch)
{
    char *report;
    bool components = false;
    say("microG known by its manifest");
    report = microg_report(scratch, "app.revanced.android.gms", "org.microg.gms.gcm.McsService", &components);
    CHECK(report && strstr(report, "\"package\":\"app.revanced.android.gms\"") && strstr(report, "\"microg\":true"));
    CHECK(components);
    megler_free(report);
    report = microg_report(scratch, "app.revanced.android.gms", "com.google.android.gms.chimera.GmsBoundBrokerService", &components);
    CHECK(report && strstr(report, "\"package\":\"app.revanced.android.gms\"") && !strstr(report, "\"microg\""));
    CHECK(!components);
    megler_free(report);
    report = microg_report(scratch, "megler.test.notgms", "org.microg.gms.gcm.McsService", &components);
    CHECK(report && strstr(report, "\"package\":\"megler.test.notgms\"") && !strstr(report, "\"microg\""));
    CHECK(components);
    megler_free(report);
}

/*
 * Whether the library an app's own activity names with android.app.lib_name is a NativeActivity's: it is looked at for
 * ANativeActivity_onCreate (core/src/apk/mg_apk.c, native_entry), for the report's note. (It decided the driver up to issue
 * #23: such an app is a Java one now either way.) 2GIS (Qt: its QtActivity, libv4android.so of 277 MB in the split
 * config.armeabi_v7a) was taken for a NativeActivity, and its start ended in "has no ANativeActivity_onCreate" (package 681):
 * the look read the library's first 32 MB, and its dynamic section was past them. Here the natives test app (lib_name
 * "natives", an activity of its own) with its libnatives.so replaced by a library of 40 MB whose dynamic section is at 40 MB,
 * stored (the file has a hole where the filesystem allows) or deflated (a few kilobytes), its symbols hashed by a GNU table, a
 * SysV one or both: no entry where it is an import, the entry where it is defined. And the cursor a deflated library is read
 * through: inflated once as far as the dynamic section, its tables then read from what it kept of its head, and inflated
 * again from the start for a read past what is kept.
 */
static void test_big_library(const char *java_dir, const char *scratch)
{
    static const struct {
        bool deflated, entry, gnu, sysv;
    } variants[] = {
        { false, false, true, true },
        { true, true, true, false },
        { true, false, false, true },
        { false, true, false, true },
    };
    char *from = mg_sprintf("%s/natives.apk", java_dir), *dir = mg_sprintf("%s/big-library", scratch);
    static entry_names names;
    static mg_apk_info info;
    u8 *head = (u8 *)malloc(BIG_HEAD), *tail = (u8 *)malloc(BIG_TAIL);
    mg_zip src;
    char err[160];
    int v, i;
    say("an app whose library's dynamic section is past its first 32 MB");
#if !MG_APK_ABI_ARM
    say("  (this build looks at its own processor's libraries, not 32-bit ARM's: these checks are left out)");
    goto done;
#endif
    if (!head || !tail || !exists(from) || !mg_zip_open(&src, from, err, sizeof(err))) {
        say("  (no %s: tools/build-test-app.sh makes it; these checks are left out)", from);
        goto done;
    }
    mg_path_mkdirs(dir);
    memset(&names, 0, sizeof(names));
    mg_zip_each(&src, "", name_seen, &names);
    for (v = 0; v < (int)MG_COUNT(variants); v++) {
        char *apk = mg_sprintf("%s/big-%d.apk", dir, v);
        zip_out z;
        int ferr = 0;
        bool made = true, read;
        u64 size;
        memset(&z, 0, sizeof(z));
        z.f = mg_file_open(apk, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &ferr);
        CHECK(z.f != NULL);
        if (!z.f) {
            free(apk);
            continue;
        }
        for (i = 0; i < names.n; i++) {
            const mg_zip_entry *e = mg_zip_find(&src, names.names[i]);
            size_t n = 0;
            u8 *data;
            if (!strcmp(names.names[i], "lib/armeabi-v7a/libnatives.so")) continue;
            data = e ? mg_zip_read(&src, e, 64u << 20, &n) : NULL;
            if (data) zip_add(&z, names.names[i], data, (u32)n);
            free(data);
        }
        big_library(head, tail, variants[v].entry, variants[v].gnu, variants[v].sysv);
        made = zip_add_big(&z, "lib/armeabi-v7a/libnatives.so", variants[v].deflated, head, BIG_HEAD, tail, BIG_TAIL, BIG_DATA, BIG_DATA + BIG_TAIL);
        zip_end(&z);
        CHECK(made);
        size = size_of(apk);
        memset(&info, 0, sizeof(info));
        read = mg_apk_read_info(apk, &info);
        say("  %s, its symbols hashed by %s, ANativeActivity_onCreate %s (the APK %.1f MB): %s, entry %d, %s", variants[v].deflated ? "deflated" : "stored",
            variants[v].gnu && variants[v].sysv ? "GNU's table and SysV's" : variants[v].gnu ? "GNU's table" : "SysV's table",
            variants[v].entry ? "defined" : "an import", (double)size / 1048576.0, read ? info.engine : "not read", read ? info.native_entry : -3,
            read ? (info.runnable ? "runnable" : info.reason) : info.error);
        CHECK(read && !strcmp(info.engine, "java") && info.native_entry == (variants[v].entry ? 1 : 0) && info.runnable);
        if (read) mg_apk_info_free(&info);
        /* The deflated library read through its cursor, as the look reads it. */
        if (v == 1 && made) {
            mg_zip big;
            if (mg_zip_open(&big, apk, err, sizeof(err))) {
                const mg_zip_entry *e = mg_zip_find(&big, "lib/armeabi-v7a/libnatives.so");
                mg_zip_cursor *c = e ? mg_zip_cursor_open(&big, e, 32u << 20) : NULL;
                u8 got[64];
                u64 once = 0, twice = 0;
                bool ok = c != NULL;
                ok = ok && mg_zip_cursor_read(c, 0, got, 52) && !memcmp(got, head, 52);
                ok = ok && mg_zip_cursor_read(c, BIG_DATA, got, 16) && !memcmp(got, tail, 16);
                once = mg_zip_cursor_inflated(c);
                ok = ok && mg_zip_cursor_read(c, 0x100, got, 48) && !memcmp(got, head + 0x100, 48) && mg_zip_cursor_inflated(c) == once;
                ok = ok && mg_zip_cursor_read(c, BIG_DATA - 16, got, 32) && !memcmp(got + 16, tail, 16) && got[0] == 0 && got[15] == 0;
                twice = mg_zip_cursor_inflated(c);
                say("  the deflated one through its cursor: %.1f MB inflated to its dynamic section, its tables then from what it kept, "
                    "%.1f MB more for a read before that past the first 32 MB", (double)once / 1048576.0, (double)(twice - once) / 1048576.0);
                CHECK(ok && e && once >= BIG_DATA + 16 && once < BIG_DATA + (1u << 20) && twice > once + (32u << 20) && twice < 2 * once + (1u << 20));
                CHECK(!mg_zip_cursor_read(c, BIG_DATA + BIG_TAIL - 8, got, 16));
                mg_zip_cursor_close(c);
                mg_zip_close(&big);
            } else {
                CHECK(false);
            }
        }
        mg_path_remove(apk, NULL);
        free(apk);
    }
    mg_zip_close(&src);
    mg_path_rmdir(dir, NULL);
done:
    free(head);
    free(tail);
    free(dir);
    free(from);
}

static void test_odd_bundles(const char *java_dir, const char *scratch)
{
    char *base = mg_sprintf("%s/splits-base.apk", java_dir), *xapk = mg_sprintf("%s/splits.xapk", java_dir), *dir = mg_sprintf("%s/odd", scratch);
    char *apk = mg_sprintf("%s/odd.apk", dir), *splits = mg_sprintf("%s/odd.apk.splits", dir), *bundle, *json, *report;
    say("bundles that are not whole, and a base alone");
    if (!exists(base) || !exists(xapk)) {
        say("  (no %s or %s: tools/build-test-app.sh makes them; these checks are left out)", base, xapk);
        goto done;
    }
    mg_path_mkdirs(dir);
    report = megler_apk_report(base);
    say("  the base alone: %s", report ? report : "(none)");
    CHECK(report && strstr(report, "\"runnable\":true") && strstr(report, "only the base of an app that comes in several APKs") && strstr(report, "\"hasIcon\":false"));
    CHECK(report && !strstr(report, "\"splits\""));
    megler_free(report);

    /* Damaged: the first half of the .xapk, which has no central directory. */
    bundle = mg_sprintf("%s/damaged.xapk", dir);
    {
        size_t size = 0;
        u8 *bytes = mg_file_read_all(xapk, &size);
        if (bytes) mg_file_write_all(bundle, bytes, size / 2);
        free(bytes);
    }
    json = unpack(bundle, apk, splits, 320, "en", NULL);
    CHECK(json && strstr(json, "\"ok\":false") && strstr(json, "cannot be read"));
    CHECK(!exists(apk) && !exists(splits));
    megler_free(json);
    free(bundle);

    /* No base: splits alone. */
    {
        static const char *const names[] = { "config.en.apk", "config.armeabi_v7a.apk" };
        bundle = mg_sprintf("%s/nobase.apks", dir);
        CHECK(make_bundle(xapk, bundle, names, names, 2));
        json = unpack(bundle, apk, splits, 320, "en", NULL);
        CHECK(json && strstr(json, "\"ok\":false") && strstr(json, "no base APK"));
        CHECK(!exists(apk) && !exists(splits));
        megler_free(json);
        free(bundle);
    }

    /* SAI's names, and native code for 64-bit ARM alone: unpacked, and the report says it cannot run, and why. */
    {
        static const char *const names[] = { "megler.test.splits.apk", "config.arm64_v8a.apk", "config.en.apk", "config.xxhdpi.apk" };
        static const char *const as[] = { "base.apk", "split_config.arm64_v8a.apk", "split_config.en.apk", "split_config.xxhdpi.apk" };
        bundle = mg_sprintf("%s/arm64.apks", dir);
        CHECK(make_bundle(xapk, bundle, names, as, 4));
        json = unpack(bundle, apk, splits, 560, "en,ru", NULL);
        CHECK(json && strstr(json, "\"ok\":true") && strstr(json, "\"base\":\"base.apk\""));
        CHECK(json && left_out_because(json, "config.arm64_v8a", "arm64-v8a"));
        megler_free(json);
        report = megler_apk_report_splits(apk, splits);
        say("  native code for arm64 alone: %s", report ? report : "(none)");
        CHECK(report && strstr(report, "\"runnable\":false") && strstr(report, "no 32-bit ARM code") && strstr(report, "arm64-v8a only"));
        CHECK(report && strstr(report, "\"abis\":[\"arm64-v8a\"]") && !strstr(report, "\"abi\":"));
        megler_free(report);
        free(bundle);
    }

    /*
     * Files whose names say nothing, as RuStore's install session has them ("0.apk", "1.apk", ...): the densities are
     * learned from the manifests, and the rule for them is made from those -- at 560 dpi the nearest below, xxhdpi,
     * is kept and mdpi and ldpi are not. Megler 775 left all of them out, and Ozon ended in Resources$NotFoundException
     * for the pictures and layouts its config.xxxhdpi alone had.
     */
    {
        static const char *const names[] = { "megler.test.splits.apk", "config.armeabi_v7a.apk", "config.ldpi.apk", "config.mdpi.apk", "config.xxhdpi.apk", "config.en.apk" };
        static const char *const as[] = { "0.apk", "1.apk", "2.apk", "3.apk", "4.apk", "5.apk" };
        char kept[32][96];
        int n;
        bundle = mg_sprintf("%s/unnamed.apks", dir);
        CHECK(make_bundle(xapk, bundle, names, as, 6));
        json = unpack(bundle, apk, splits, 560, "en,ru", NULL);
        CHECK(json && strstr(json, "\"ok\":true") && strstr(json, "\"base\":\"0.apk\""));
        n = json ? names_in(json, "splits", kept, 32) : 0;
        CHECK(n == 3 && has_name(kept, n, "config.armeabi_v7a") && has_name(kept, n, "config.xxhdpi") && has_name(kept, n, "config.en"));
        CHECK(json && left_out_because(json, "config.mdpi", "density (160 dpi)") && left_out_because(json, "config.ldpi", "density (120 dpi)"));
        {
            char *mdpi = mg_sprintf("%s/split_config.mdpi.apk", splits), *xx = mg_sprintf("%s/split_config.xxhdpi.apk", splits);
            CHECK(exists(xx) && !exists(mdpi));
            free(mdpi);
            free(xx);
        }
        megler_free(json);
        free(bundle);
    }
    remove_tree(dir);
done:
    free(base);
    free(xapk);
    free(dir);
    free(apk);
    free(splits);
}

/*
 * A bundle of more splits than 32: TikTok Lite 48 from Google Play comes with some twenty feature modules and their config
 * splits, and of those past the 32nd the unpacking left the modules df_plugin_01, df_music and df_mini_bytebench out --
 * their config splits kept -- and the app asked the Play Store for them at every start (issue #76). Here the test app's base
 * with forty feature splits made here (an APK each, a manifest with the app's package and the split's name): every one is
 * kept, and the app is read with all of them.
 */
static void many_split(u8 *b, u32 *n, const char *package, const char *split)
{
    const char *strings[5];
    u32 pool_at, i, off = 0;
    strings[0] = "package", strings[1] = "split", strings[2] = "manifest", strings[3] = package, strings[4] = split;
    *n = 0;
    axml_u16(b, n, 0x0003), axml_u16(b, n, 8), axml_u32(b, n, 0);
    pool_at = *n;
    axml_u16(b, n, 0x0001), axml_u16(b, n, 28), axml_u32(b, n, 0), axml_u32(b, n, 5), axml_u32(b, n, 0), axml_u32(b, n, 0x100);
    axml_u32(b, n, 28 + 5 * 4), axml_u32(b, n, 0);
    for (i = 0; i < 5; i++) axml_u32(b, n, off), off += (u32)strlen(strings[i]) + 3;
    for (i = 0; i < 5; i++) {
        u32 len = (u32)strlen(strings[i]);
        b[(*n)++] = (u8)len, b[(*n)++] = (u8)len;
        axml_put(b, n, strings[i], len + 1);
    }
    while (*n & 3) b[(*n)++] = 0;
    put32(b + pool_at + 4, *n - pool_at);
    /* <manifest package=.. split=..>, both attributes of no namespace, and its end */
    axml_u16(b, n, 0x0102), axml_u16(b, n, 16), axml_u32(b, n, 36 + 20 * 2), axml_u32(b, n, 1), axml_u32(b, n, 0xFFFFFFFFu);
    axml_u32(b, n, 0xFFFFFFFFu), axml_u32(b, n, 2), axml_u16(b, n, 20), axml_u16(b, n, 20), axml_u16(b, n, 2);
    axml_u16(b, n, 0), axml_u16(b, n, 0), axml_u16(b, n, 0);
    for (i = 0; i < 2; i++) {
        axml_u32(b, n, 0xFFFFFFFFu), axml_u32(b, n, i), axml_u32(b, n, 3 + i);
        axml_u16(b, n, 8), b[(*n)++] = 0, b[(*n)++] = 0x03, axml_u32(b, n, 3 + i);
    }
    axml_end(b, n, 2);
    put32(b + 4, *n);
}

static void test_many_splits(const char *java_dir, const char *scratch)
{
    enum { FEATURES = 40 };
    char *xapk = mg_sprintf("%s/splits.xapk", java_dir), *dir = mg_sprintf("%s/many", scratch);
    char *bundle = mg_sprintf("%s/many.apks", dir), *apk = mg_sprintf("%s/many.apk", dir), *splits = mg_sprintf("%s/many.apk.splits", dir);
    char *json = NULL, *report = NULL, *last = NULL, (*kept)[96] = (char (*)[96])mg_alloc(sizeof(*kept) * 128), name[96];
    mg_zip src;
    zip_out z;
    u8 b[1024];
    u32 size;
    int i, n, ferr = 0;
    say("a bundle of %d feature splits and more", FEATURES);
    if (!exists(xapk) || !mg_zip_open(&src, xapk, name, sizeof(name))) {
        say("  (no %s: tools/build-test-app.sh makes it; these checks are left out)", xapk);
        goto done;
    }
    mg_path_mkdirs(dir);
    memset(&z, 0, sizeof(z));
    z.f = mg_file_open(bundle, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &ferr);
    CHECK(z.f != NULL);
    if (!z.f) {
        mg_zip_close(&src);
        goto done;
    }
    {
        static const char *const from[] = { "megler.test.splits.apk", "config.armeabi_v7a.apk", "config.en.apk" };
        static const char *const as[] = { "base.apk", "split_config.armeabi_v7a.apk", "split_config.en.apk" };
        for (i = 0; i < (int)MG_COUNT(from); i++) {
            const mg_zip_entry *e = mg_zip_find(&src, from[i]);
            size_t got = 0;
            u8 *data = e ? mg_zip_read(&src, e, 64u << 20, &got) : NULL;
            CHECK(data != NULL);
            if (data) zip_add(&z, as[i], data, (u32)got);
            free(data);
        }
    }
    mg_zip_close(&src);
    for (i = 0; i < FEATURES; i++) {
        /* (each an APK with its manifest alone, stored inside the bundle's entry) */
        zip_out one;
        char *path = mg_sprintf("%s/one.apk", dir);
        size_t got = 0;
        u8 *data;
        snprintf(name, sizeof(name), "df_%02d", i);
        many_split(b, &size, "megler.test.splits", name);
        memset(&one, 0, sizeof(one));
        one.f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &ferr);
        if (one.f) {
            zip_add(&one, "AndroidManifest.xml", b, size);
            zip_end(&one);
        }
        data = (u8 *)mg_file_read_all(path, &got);
        snprintf(name, sizeof(name), "split_df_%02d.apk", i);
        CHECK(data != NULL);
        if (data) zip_add(&z, name, data, (u32)got);
        free(data);
        mg_path_remove(path, NULL);
        free(path);
    }
    zip_end(&z);
    json = unpack(bundle, apk, splits, 320, "en", NULL);
    CHECK(json && strstr(json, "\"ok\":true"));
    n = json ? names_in(json, "splits", kept, 128) : 0;
    say("  kept %d splits", n);
    CHECK(n == FEATURES + 2 && has_name(kept, n, "config.armeabi_v7a") && has_name(kept, n, "df_00") && has_name(kept, n, "df_39"));
    CHECK(json && !strstr(json, "more than"));
    last = mg_sprintf("%s/split_df_39.apk", splits);
    CHECK(exists(last));
    /* The app read with every one of them, as it is run (megler_run reads its splits so). */
    report = megler_apk_report_splits(apk, splits);
    n = report ? names_in(report, "splits", kept, 128) : 0;
    say("  the report names %d splits", n);
    CHECK(n == FEATURES + 2 && has_name(kept, n, "df_39"));
    CHECK(report && !strstr(report, "split APKs are read with an app"));
done:
    megler_free(json);
    megler_free(report);
    if (exists(dir)) remove_tree(dir);
    free(kept);
    free(last);
    free(xapk);
    free(dir);
    free(bundle);
    free(apk);
    free(splits);
}

/* ------------------------------------------------------- the real ones */

typedef struct real_bundle {
    const char *file, *package, *version, *abi;   /* abi NULL: none usable */
    bool runnable;
    const char *const *kept;
    int nkept;
    const char *left_out;                         /* one of those left out; NULL: nothing is */
    const char *reason;                           /* a part of the reason, for one that is not runnable */
    const char *activity;                         /* the activity it is started with (a launcher alias's target), where it matters */
    const char *listed;                           /* an activity of a split among those other apps see (activities.json) */
} real_bundle;

static void test_real(const char *real_dir, const char *scratch, const real_bundle *b)
{
    char *bundle = mg_sprintf("%s/%s", real_dir, b->file), *dir = mg_sprintf("%s/real", scratch);
    char *apk = mg_sprintf("%s/app.apk", dir), *splits = mg_sprintf("%s/app.apk.splits", dir), *json, *report, want[200];
    char names[64][96], text[1200];
    int n, i;
    say("a real bundle: %s, unpacked for this phone (560 dpi, English and Russian)", b->file);
    if (!exists(bundle)) {
        say("  (not in %s: left out)", real_dir);
        goto done;
    }
    mg_path_mkdirs(dir);
    json = unpack(bundle, apk, splits, 560, "en,ru", NULL);
    snprintf(want, sizeof(want), "\"package\":\"%s\"", b->package);
    CHECK(json && strstr(json, "\"ok\":true") && strstr(json, want));
    n = names_in(json ? json : "{}", "splits", names, 64);
    joined(names, n, text, sizeof(text));
    say("  kept: %s", text);
    CHECK(n == b->nkept);
    for (i = 0; i < b->nkept; i++) CHECK(has_name(names, n, b->kept[i]));
    n = names_in(json ? json : "{}", "leftOut", names, 64);
    joined(names, n, text, sizeof(text));
    say("  left out: %s", text);
    CHECK(b->left_out ? has_name(names, n, b->left_out) : n == 0);
    megler_free(json);
    report = megler_apk_report_splits(apk, splits);
    say("  report: %s", report ? report : "(none)");
    CHECK(report && strstr(report, "\"ok\":true") && strstr(report, want));
    snprintf(want, sizeof(want), "\"versionName\":\"%s\"", b->version);
    CHECK(report && strstr(report, want));
    if (b->abi) {
        snprintf(want, sizeof(want), "\"abi\":\"%s\"", b->abi);
        CHECK(report && strstr(report, want));
    } else {
        CHECK(report && !strstr(report, "\"abi\":"));
    }
    CHECK(report && strstr(report, b->runnable ? "\"runnable\":true" : "\"runnable\":false"));
    if (b->reason) CHECK(report && strstr(report, b->reason));
    if (b->activity) {
        snprintf(want, sizeof(want), "\"activity\":\"%s\"", b->activity);
        CHECK(report && strstr(report, want) && strstr(report, "\"engine\":\"java\""));
    }
    megler_free(report);
    if (b->listed) {
        char *out = mg_sprintf("%s/described", dir), *file = mg_sprintf("%s/described/activities.json", dir);
        size_t size = 0;
        char *acts = megler_apk_describe_activities(apk, splits, out) ? (char *)mg_file_read_all(file, &size) : NULL;
        snprintf(want, sizeof(want), "\"name\":\"%s\"", b->listed);
        say("  activities.json: %u bytes, %s %s", (unsigned)size, b->listed, acts && strstr(acts, want) ? "listed" : "NOT listed");
        CHECK(acts && strstr(acts, want) && strstr(acts, "\"name\":\"com.google.android.apps.chrome.Main\""));
        free(acts);
        free(file);
        free(out);
    }
    {
        uint8_t *icon = NULL;
        size_t size = 0;
        bool found = megler_apk_icon_splits(apk, splits, &icon, &size);
        say("  icon: %s, %u bytes", !found ? "none" : size > 4 && !memcmp(icon, "\x89PNG", 4) ? "a PNG" : size > 12 && !memcmp(icon + 8, "WEBP", 4) ? "a WebP" : "something else",
            (unsigned)size);
        CHECK(found);
        megler_free(icon);
    }
    remove_tree(dir);
done:
    free(bundle);
    free(dir);
    free(apk);
    free(splits);
}

/* ------------------------------------------------- an app's data from a ZIP file */

/* A ZIP of small files by these names, each its own name as its bytes; true when it was written. */
static bool data_zip_make(const char *path, const char *const *names, int n)
{
    zip_out z;
    int i, ferr = 0;
    memset(&z, 0, sizeof(z));
    z.f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &ferr);
    if (!z.f) return false;
    for (i = 0; i < n; i++) zip_add(&z, names[i], (const u8 *)names[i], (u32)strlen(names[i]));
    zip_end(&z);
    return true;
}

/* Whether the app's storage under `storage` has the file `rel` (below its sdcard), with `name` as its bytes. */
static bool data_zip_has(const char *storage, const char *rel, const char *name)
{
    char *path = mg_sprintf("%s/apps/com.example.data/sdcard/%s", storage, rel);
    size_t size = 0;
    u8 *bytes = mg_file_read_all(path, &size);
    bool same = bytes && size == strlen(name) && !memcmp(bytes, name, size);
    if (!same) say("  not as written: %s", path);
    free(bytes);
    free(path);
    return same;
}

/*
 * megler_data_zip_install, the app page's Install Data from ZIP: where each file of a ZIP goes in the app's own storage, a
 * ZIP of one folder (a game's files, as GTA: Vice City's come: "Grand Theft Auto Vice City/Audio/sfx.RAW") without that
 * folder, and nothing written outside the app's storage whatever the names say.
 */
static void test_data_zip(const char *scratch)
{
    static const char *const folder[] = { "Game Folder/", "Game Folder/Audio/sfx.raw", "Game Folder/data/maps/a.ipl",
                                           "Game Folder/main.3.com.example.data.obb", "Game Folder/../evil.txt",
                                           "Game Folder/Android/data/com.other/x.txt" };
    static const char *const whole[] = { "Android/obb/com.example.data/patch.3.com.example.data.obb", "com.example.data/files/save.dat",
                                         "sdcard/Android/data/com.example.data/files/x.bin", "files/y.bin", "loose.txt",
                                         "obb/com.example.data/main.1.obb", "/abs.txt", "a\\..\\..\\b.txt", "Android/data/com.other/z.txt",
                                         "c:/d.txt" };
    char *dir = mg_sprintf("%s/datazip", scratch), *storage = mg_sprintf("%s/storage", dir), *zip = mg_sprintf("%s/game.zip", dir), *json, *outside;
    seen_progress p;
    say("an app's data from a ZIP file");
    mg_path_mkdirs(storage);

    CHECK(data_zip_make(zip, folder, (int)MG_COUNT(folder)));
    memset(&p, 0, sizeof(p));
    json = megler_data_zip_install(zip, storage, "com.example.data", progress, &p);
    say("  a ZIP of one folder: %s", json ? json : "(nothing)");
    CHECK(json && strstr(json, "\"ok\":true") && strstr(json, "\"files\":3") && strstr(json, "\"obbs\":1"));
    CHECK(data_zip_has(storage, "Android/data/com.example.data/files/Audio/sfx.raw", folder[1]));
    CHECK(data_zip_has(storage, "Android/data/com.example.data/files/data/maps/a.ipl", folder[2]));
    CHECK(data_zip_has(storage, "Android/obb/com.example.data/main.3.com.example.data.obb", folder[3]));
    CHECK(p.calls > 0 && !p.backwards && p.last_total == (u64)(strlen(folder[1]) + strlen(folder[2]) + strlen(folder[3])));
    outside = mg_sprintf("%s/apps/com.example.data/sdcard/Android/data/com.example.data/evil.txt", storage);
    CHECK(!exists(outside));
    free(outside);
    outside = mg_sprintf("%s/apps/com.other", storage);
    CHECK(!exists(outside));
    free(outside);
    megler_free(json);

    CHECK(data_zip_make(zip, whole, (int)MG_COUNT(whole)));
    json = megler_data_zip_install(zip, storage, "com.example.data", NULL, NULL);
    say("  a ZIP of the storage's own folders: %s", json ? json : "(nothing)");
    CHECK(json && strstr(json, "\"ok\":true") && strstr(json, "\"files\":6") && strstr(json, "\"obbs\":2"));
    CHECK(data_zip_has(storage, "Android/obb/com.example.data/patch.3.com.example.data.obb", whole[0]));
    CHECK(data_zip_has(storage, "Android/data/com.example.data/files/save.dat", whole[1]));
    CHECK(data_zip_has(storage, "Android/data/com.example.data/files/x.bin", whole[2]));
    CHECK(data_zip_has(storage, "Android/data/com.example.data/files/y.bin", whole[3]));
    CHECK(data_zip_has(storage, "Android/data/com.example.data/files/loose.txt", whole[4]));
    CHECK(data_zip_has(storage, "Android/obb/com.example.data/main.1.obb", whole[5]));
    outside = mg_sprintf("%s/abs.txt", storage);
    CHECK(!exists(outside));
    free(outside);
    outside = mg_sprintf("%s/b.txt", dir);
    CHECK(!exists(outside));
    free(outside);
    outside = mg_sprintf("%s/apps/com.other", storage);
    CHECK(!exists(outside));
    free(outside);
    megler_free(json);

    /* Nothing for this app: refused, nothing written. */
    {
        static const char *const others[] = { "Android/obb/com.other/main.1.com.other.obb", "../up.txt" };
        CHECK(data_zip_make(zip, others, (int)MG_COUNT(others)));
        json = megler_data_zip_install(zip, storage, "com.example.data", NULL, NULL);
        say("  a ZIP with nothing for the app: %s", json ? json : "(nothing)");
        CHECK(json && strstr(json, "\"ok\":false"));
        outside = mg_sprintf("%s/up.txt", dir);
        CHECK(!exists(outside));
        free(outside);
        megler_free(json);
    }
    remove_tree(dir);
    free(zip);
    free(storage);
    free(dir);
}

/* Whether the storage's /sdcard has the file `rel` with `name` as its bytes. */
static bool sdcard_has(const char *storage, const char *rel, const char *name)
{
    char *path = mg_sprintf("%s/sdcard/%s", storage, rel);
    size_t size = 0;
    u8 *bytes = mg_file_read_all(path, &size);
    bool same = bytes && size == strlen(name) && !memcmp(bytes, name, size);
    if (!same) say("  not as written: %s", path);
    free(bytes);
    free(path);
    return same;
}

/*
 * megler_sdcard_zip_install and megler_sdcard_installed, the app page's Install ZIP to SD Card and Remove from SD Card: a
 * ZIP below a folder asked for, as it is; one without a folder at the top of /sdcard, the folders every app shares kept
 * out of what is taken away again (another app's files in Android/data and Download stay); paths that leave refused.
 */
static void test_sdcard_zip(const char *scratch)
{
    static const char *const game[] = { "data/a.bin", "data/sub/b.bin", "sdcard/c.bin", "../up.txt" };
    static const char *const top[] = { "Android/obb/com.example.data/main.1.obb", "gameloft/x.bin", "Download/f.txt" };
    static const char *const keep[] = { "Android/data/com.other/keep.txt", "Download/other.txt" };
    char *dir = mg_sprintf("%s/sdzip", scratch), *storage = mg_sprintf("%s/storage", dir), *zip = mg_sprintf("%s/g.zip", dir), *json, *path;
    int i;
    say("a ZIP into the SD card, and taken away again");
    mg_path_mkdirs(storage);
    for (i = 0; i < (int)MG_COUNT(keep); i++) {
        mg_file *f;
        char *slash;
        path = mg_sprintf("%s/sdcard/%s", storage, keep[i]);
        slash = strrchr(path, '/');
        *slash = 0;
        mg_path_mkdirs(path);
        *slash = '/';
        f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, NULL);
        CHECK(f != NULL);
        if (f) {
            mg_file_write(f, keep[i], strlen(keep[i]), NULL);
            mg_file_close(f);
        }
        free(path);
    }

    CHECK(data_zip_make(zip, game, (int)MG_COUNT(game)));
    json = megler_sdcard_zip_install(zip, storage, "com.example.data", "/gameloft/games/A9DM/main/", NULL, NULL);
    say("  below a folder: %s", json ? json : "(nothing)");
    CHECK(json && strstr(json, "\"ok\":true") && strstr(json, "\"files\":3"));
    CHECK(sdcard_has(storage, "gameloft/games/A9DM/main/data/a.bin", game[0]));
    CHECK(sdcard_has(storage, "gameloft/games/A9DM/main/data/sub/b.bin", game[1]));
    CHECK(sdcard_has(storage, "gameloft/games/A9DM/main/c.bin", game[2]));
    path = mg_sprintf("%s/sdcard/gameloft/games/A9DM/up.txt", storage);
    CHECK(!exists(path));
    free(path);
    megler_free(json);

    json = megler_sdcard_zip_install(zip, storage, "com.example.data", "../outside", NULL, NULL);
    say("  a folder that leaves: %s", json ? json : "(nothing)");
    CHECK(json && strstr(json, "\"ok\":false") && strstr(json, "not one there"));
    megler_free(json);

    CHECK(data_zip_make(zip, top, (int)MG_COUNT(top)));
    json = megler_sdcard_zip_install(zip, storage, "com.example.data", "", NULL, NULL);
    say("  at the top: %s", json ? json : "(nothing)");
    CHECK(json && strstr(json, "\"ok\":true") && strstr(json, "\"files\":3"));
    CHECK(sdcard_has(storage, top[0], top[0]));
    CHECK(sdcard_has(storage, top[2], top[2]));
    megler_free(json);

    json = megler_sdcard_installed(storage, "com.example.data", false);
    say("  kept: %s", json ? json : "(nothing)");
    CHECK(json && strstr(json, "\"path\":\"gameloft/games/A9DM/main\"") && strstr(json, "\"path\":\"Android/obb/com.example.data\"") &&
          strstr(json, "\"path\":\"gameloft\"") && strstr(json, "\"path\":\"Download/f.txt\"") && !strstr(json, "\"path\":\"Android\"") &&
          !strstr(json, "\"path\":\"Download\"") && strstr(json, "\"failed\":0"));
    megler_free(json);

    json = megler_sdcard_installed(storage, "com.example.data", true);
    say("  removed: %s", json ? json : "(nothing)");
    CHECK(json && strstr(json, "\"ok\":true") && strstr(json, "\"failed\":0"));
    megler_free(json);
    for (i = 0; i < (int)MG_COUNT(top); i++) {
        path = mg_sprintf("%s/sdcard/%s", storage, top[i]);
        CHECK(!exists(path));
        free(path);
    }
    path = mg_sprintf("%s/sdcard/gameloft", storage);
    CHECK(!exists(path));
    free(path);
    for (i = 0; i < (int)MG_COUNT(keep); i++) CHECK(sdcard_has(storage, keep[i], keep[i]));
    json = megler_sdcard_installed(storage, "com.example.data", false);
    CHECK(json && strstr(json, "\"folders\":[]"));
    megler_free(json);
    remove_tree(dir);
    free(zip);
    free(storage);
    free(dir);
}

/* A PackageInstaller session may use .apk for an archive. The phone
 * must retry a container, but never reinterpret an APK with a broken
 * manifest just because its assets include another APK. */
static void test_phone_reports(const char *java_dir, const char *scratch)
{
    char *dir = mg_sprintf("%s/phone-reports", scratch);
    char *file = mg_sprintf("%s/download.apk", dir);
    char *hello = mg_sprintf("%s/hello.apk", java_dir);
    char *report;
    int i;
    mg_path_mkdirs(dir);
    for (i = 0; i < 3; ++i) {
        zip_out z = {0};
        int err = 0;
        z.f = mg_file_open(file, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
        CHECK(z.f != NULL);
        if (!z.f) break;
        zip_add(&z, i == 0 ? "other.dat" : "nested/base.APK", (const u8 *)"test", 4);
        if (i == 2) zip_add(&z, "AndroidManifest.xml", (const u8 *)"bad", 3);
        zip_end(&z);
        report = mg_wp81_apk_report(file, NULL, false);
        CHECK(report && strstr(report, "\"ok\":false") && strstr(report, "\"error\":"));
        CHECK(report && (strstr(report, "\"archive\":true") != NULL) == (i == 1));
        megler_free(report);
    }
    if (exists(hello)) {
        report = mg_wp81_apk_report(hello, NULL, false);
        CHECK(report && strstr(report, "\"package\":\"megler.test.hello\"") && strstr(report, "\"runnable\":true"));
        megler_free(report);
        report = mg_wp81_apk_report(hello, NULL, true);
        CHECK(report && strstr(report, "\"package\":\"megler.test.hello\"") && !strstr(report, "\"runnable\""));
        megler_free(report);
    }
    remove_tree(dir);
    free(hello);
    free(file);
    free(dir);
}

int mg_bundle_tests_run(const char *java_dir, const char *scratch, const char *real_dir)
{
    static const char *const bip_kept[] = { "config.armeabi_v7a", "config.xxhdpi", "config.xxxhdpi" };
    static const char *const mangadex_kept[] = { "config.en", "config.ru", "config.xxhdpi" };
    static const char *const magnit_kept[] = { "config.en", "config.xhdpi" };
    static const char *const zalo_kept[] = { "config.armeabi_v7a", "config.xxhdpi", "config.xxxhdpi", "mediapipe_faceeffect", "tensorflowLite" };
    static const char *const chrome_kept[] = { "chrome", "config.ru", "on_demand" };
    static const real_bundle real[] = {
        { "BiP_v.4.2.42-HEAD(4450)(7.0-15.0)(arm7a,arm64-8a,x86,x86-64).apks", "com.turkcell.bip", "4.2.42-HEAD", "armeabi-v7a", true, bip_kept, 3, "config.arm64_v8a", NULL },
        { "MangaDex_1.0.0.0_APKPure.xapk", "org.mangadex.mangadex", "1.0.0.0", NULL, true, mangadex_kept, 3, "config.ja", NULL },
        /* APKMirror's .apkm: base.apk and split_*.apk, its info.json and icon.png, its own signature in META-INF. Zalo carries
           libcocos2dcpp.so among its 44 libraries, and is the Java app it is. */
        { "com.zing.zalo_26.10.02-261002903_APKMirror.apkm", "com.zing.zalo", "26.10.02", "armeabi-v7a", true, zalo_kept, 5, "config.arm64_v8a", NULL },
        { "\xd0\x9c\xd0\xb0\xd0\xb3\xd0\xbd\xd0\xb8\xd1\x82_8.107.1.apks", "ru.tander.magnit", "8.107.1", NULL, false, magnit_kept, 2, "config.arm64_v8a",
          "no 32-bit ARM code: the bundle it came in has native code for arm64-v8a only" },
        /* Chrome 158 from Google Play (isolatedSplits): its base has three activities and none to start; the browser and its
           launcher alias are in its feature split "chrome". It was refused as an app whose native code no Java starts. (Made of
           what the HP Elite x3's Play Store installed: base.apk and its three splits, stored.) */
        { "com.android.chrome_158.0.8127.42.apks", "com.android.chrome", "158.0.8127.42", "armeabi-v7a", true, chrome_kept, 3, NULL, NULL,
          "org.chromium.chrome.browser.ChromeTabbedActivity", "org.chromium.chrome.browser.ChromeTabbedActivity" },
    };
    int i;
    g_checks = g_failed = 0;
    mg_path_mkdirs(scratch);
    test_phone_reports(java_dir, scratch);
    test_app_bundle(java_dir, scratch, megler_data_dir(), false);
    test_app_bundle(java_dir, scratch, megler_data_dir(), true);
    test_odd_bundles(java_dir, scratch);
    test_many_splits(java_dir, scratch);
    {
        static const char *const flutter[] = { "libflutter.so", "libapp.so" }, *const gdx[] = { "libgdx.so", "libgdx-freetype.so", "libdexprotector.so" };
        static const char *const cocos[] = { "libcocos2dcpp.so" }, *const sdl[] = { "libSDL2.so", "libmain.so" };
        test_engine_app(java_dir, scratch, "Flutter", flutter, (int)MG_COUNT(flutter), "Built with Flutter", NULL);
        test_engine_app(java_dir, scratch, "libGDX", gdx, (int)MG_COUNT(gdx), "Built with libGDX", "Protected by DexProtector");
        /* (Zalo's, a messenger's, as its mini-games' engine: it was refused as an app built on cocos2d-x.) */
        test_engine_app(java_dir, scratch, "cocos2d-x", cocos, (int)MG_COUNT(cocos), "With cocos2d-x", NULL);
        /* (Minecraft: Story Mode's: it was refused as an app built on sdl.) */
        test_engine_app(java_dir, scratch, "SDL", sdl, (int)MG_COUNT(sdl), "Built with SDL", NULL);
        /*
         * A Unity game with Firebase's C++ SDK (libFirebaseCppApp-<version>.so), bytecode and an activity: the Java driver runs it,
         * Firebase's Java with it, and its page says why (Temple Run 2's Firebase could not start in the Unity driver). One
         * without Firebase whose launcher is an activity of its own (the natives app's is, not com.unity3d.player's): the Java
         * driver too, as Muv-Luv Girls Garden X's activity and SDKs are Java its C# calls; with the flag unity-driver it keeps
         * the Unity driver.
         */
        {
            static const char *const firebase[] = { "libmain.so", "libunity.so", "libil2cpp.so", "libFirebaseCppApp-9_1_0.so" };
            static const char *const unity[] = { "libmain.so", "libunity.so", "libil2cpp.so" };
            char *flags = mg_sprintf("%s/flags", megler_data_dir()), *flag = mg_sprintf("%s/flags/unity-driver", megler_data_dir());
            FILE *f;
            test_engine_app_as(java_dir, scratch, "Unity-Firebase", firebase, (int)MG_COUNT(firebase), "java", "A Unity game with Firebase", NULL);
            test_engine_app_as(java_dir, scratch, "Unity", unity, (int)MG_COUNT(unity), "java", "A Unity game with an activity of its own", NULL);
            mg_path_mkdirs(flags);
            f = fopen(flag, "w");
            if (f) fclose(f);
            test_engine_app_as(java_dir, scratch, "Unity-driver", unity, (int)MG_COUNT(unity), "unity", "The Unity driver", NULL);
            /*
             * A Unity game whose Application makes the rest of its Java -- no DEX file of its names even its launcher activity
             * (Ark ReCode's AppGuard) -- runs in the Java driver: what tells it, on the natives app's DEX, which names its own
             * activity and no Unity player's.
             */
            {
                char *natives = mg_sprintf("%s/natives.apk", java_dir), *shell = mg_sprintf("%s/shell.apk", scratch);
                static const char named[] = "Lmegler/test/Shell;", after[] = "Lcom/unity3d/player/UnityPlayerActivity;";
                u8 dex[512];
                zip_out z;
                int ferr = 0;
                if (exists(natives)) {
                    CHECK(mg_apk_dex_names_class(natives, "megler.test.natives.Main"));
                    CHECK(!mg_apk_dex_names_class(natives, "com.unity3d.player.UnityPlayerActivity"));
                }
                /* A shell's DEX (AppGuard's, as Ark ReCode's): the player named past its data's end, which is no part of it. */
                memset(dex, 0, sizeof(dex));
                memcpy(dex, "dex\n035", 8);
                mg_wr32(dex + 32, (u32)sizeof(dex));
                mg_wr32(dex + 104, 200);
                mg_wr32(dex + 108, 112);
                memcpy(dex + 150, named, sizeof(named) - 1);
                memcpy(dex + 400, after, sizeof(after) - 1);
                memset(&z, 0, sizeof(z));
                z.f = mg_file_open(shell, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &ferr);
                CHECK(z.f != NULL);
                if (z.f) {
                    zip_add(&z, "classes.dex", dex, (u32)sizeof(dex));
                    zip_end(&z);
                    CHECK(mg_apk_dex_names_class(shell, "megler.test.Shell"));
                    CHECK(!mg_apk_dex_names_class(shell, "com.unity3d.player.UnityPlayerActivity"));
                }
                free(natives);
                free(shell);
            }
            /* The flag java-driver goes first: the Java driver whatever the engine's own (Ark ReCode's, to try). */
            {
                char *java = mg_sprintf("%s/flags/java-driver", megler_data_dir());
                f = fopen(java, "w");
                if (f) fclose(f);
                test_engine_app_as(java_dir, scratch, "Unity-java-driver", unity, (int)MG_COUNT(unity), "java", "The flag java-driver is set", NULL);
                mg_path_remove(java, NULL);
                free(java);
            }
            mg_path_remove(flag, NULL);
            free(flags);
            free(flag);
        }
        /* (Google Play's PairIP, said: its checks fork a process that traces the app, as Earn to Die Rogue's do.) */
        {
            static const char *const pairip[] = { "libgdx.so", "libpairipcore.so" };
            test_engine_app(java_dir, scratch, "PairIP", pairip, (int)MG_COUNT(pairip), "Built with libGDX", "Protected by Google Play's PairIP");
        }
    }
    test_big_library(java_dir, scratch);
    test_microg_manifest(scratch);
    test_data_zip(scratch);
    test_sdcard_zip(scratch);
    if (real_dir)
        for (i = 0; i < (int)MG_COUNT(real); i++) test_real(real_dir, scratch, &real[i]);
    else
        say("(no folder of real bundles was named: BiP, MangaDex and Magnit are left out)");
    say("%d checks, %d failed", g_checks, g_failed);
    return g_failed;
}
