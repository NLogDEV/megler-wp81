/*
 * What the host layer does the same on every host: foreign paths taken apart and handed to whoever answers for them, the
 * names Windows refuses, and the whole-file helpers. Part of the host layer (mg_host.h declares it), and so, on desktop
 * Windows, of Megler.exe beside mg_host_win32.c rather than of the core's ELF (docs/DESKTOP.md): those two call it, and
 * the core reaches it as it reaches the rest of mg_host.h.
 */
#include "../mg_base.h"
#include "mg_host.h"
#include "mg_host_names.h"

/* ------------------------------------------------------------------ files */

/*
 * Foreign paths (host/mg_host.h): who answers for them, a path taken apart,
 * and what is the same on every host -- everything but what is done with a
 * handle once there is one.
 */
static mg_foreign g_foreign;
static volatile i32 g_foreign_set;

void mg_foreign_set(const mg_foreign *f)
{
    mg_atomic_xchg(&g_foreign_set, 0);
    if (!f) return;
    g_foreign = *f;
    mg_atomic_xchg(&g_foreign_set, 1);
}

bool mg_path_is_foreign(const char *path) { return path && !strncmp(path, MG_FOREIGN_PREFIX, sizeof(MG_FOREIGN_PREFIX) - 1); }

/* ------------------------------------------------ names Windows refuses (mg_host.h) */

char *mg_name_to_host(const char *path, int how)
{
    char *mapped = (char *)mg_alloc(3 * strlen(path) + 1);
    mg_encode_host_name(mapped, path, how == MG_NAME_HOST);
    return mapped;
}

void mg_name_from_host(char *name) { mg_decode_host_name(name); }

/* The root's number and what follows it ("" for the root itself); false for a path that is not a well-formed foreign one. */
static bool foreign_split(const char *path, int *root, const char **rel)
{
    const char *p = path + sizeof(MG_FOREIGN_PREFIX) - 1, *part;
    int n = 0, digits = 0;
    for (; *p >= '0' && *p <= '9' && digits < 6; p++, digits++) n = n * 10 + (*p - '0');
    if (!digits || (*p && *p != '/')) return false;
    *root = n;
    if (!*p) {
        *rel = p;
        return true;
    }
    *rel = ++p;
    /* Every part has something in it and is not "." or "..". (A backslash or a colon is a name's, and mapped before anyone is asked: mg_name_to_host.) */
    for (part = p;; p++) {
        if (*p && *p != '/') continue;
        if (p == part || (p - part == 1 && part[0] == '.') || (p - part == 2 && part[0] == '.' && part[1] == '.')) return false;
        if (!*p) return true;
        part = p + 1;
    }
}

/* Who answers for `path` and what to ask for; NULL with *err set when nobody does or it is not a path to ask about. */
static const mg_foreign *foreign_of(const char *path, int *root, const char **rel, int *err)
{
    if (!g_foreign_set) {
        if (err) *err = MG_E_NOENT;
        return NULL;
    }
    if (!foreign_split(path, root, rel)) {
        if (err) *err = MG_E_INVAL;
        return NULL;
    }
    return &g_foreign;
}

static bool foreign_fail(int *err, int e)
{
    if (err) *err = e ? e : MG_E_IO;
    return false;
}

#ifdef MG_WP81
static mg_gallery_query gallery_query;
void mg_wp81_gallery_set(mg_gallery_query query) { gallery_query = query; }

bool mg_wp81_gallery_query(const char *path, mg_stat *out, mg_dir_cb names, mg_dir_stat_cb entries, void *user, int *err, bool *result)
{
    int root, e;
    const char *rel;
    if (!gallery_query || !foreign_of(path, &root, &rel, &e) || root != 0) return false;
    char *mapped = mg_name_to_host(rel, MG_NAME_FOREIGN);
    e = gallery_query(mapped, out, names, entries, user);
    free(mapped);
    if (err) *err = e;
    *result = e == MG_E_OK;
    return true;
}
#endif

void *mg_foreign_open(const char *path, int flags, int kind, int *err)
{
    int root = 0, e = MG_E_IO;
    const char *rel = "";
    const mg_foreign *f = foreign_of(path, &root, &rel, &e);
    void *h = NULL;
    if (!f) {
        /* (foreign_of has said why.) */
    } else if (!rel[0] && kind == MG_FOREIGN_FILE) {
        e = MG_E_ISDIR;
    } else if (!f->open) {
        e = MG_E_ACCESS;
    } else {
        char *mapped = mg_name_to_host(rel, MG_NAME_FOREIGN);
        e = MG_E_IO;
        h = f->open(f->user, root, mapped, flags, kind, &e);
        free(mapped);
    }
    if (!h) {
        foreign_fail(err, e);
        return NULL;
    }
    if (err) *err = MG_E_OK;
    return h;
}

bool mg_foreign_mkdir(const char *path, int *err)
{
    int root = 0, e = MG_E_IO;
    const char *rel = "";
    const mg_foreign *f = foreign_of(path, &root, &rel, &e);
    if (!f) return foreign_fail(err, e);
    if (!rel[0]) return foreign_fail(err, MG_E_EXIST);
    if (!f->mkdir) return foreign_fail(err, MG_E_ACCESS);
    e = MG_E_IO;
    {
        char *mapped = mg_name_to_host(rel, MG_NAME_FOREIGN);
        bool ok = f->mkdir(f->user, root, mapped, &e);
        free(mapped);
        return ok || foreign_fail(err, e);
    }
}

bool mg_foreign_remove(const char *path, bool dir, int *err)
{
    int root = 0, e = MG_E_IO;
    const char *rel = "";
    const mg_foreign *f = foreign_of(path, &root, &rel, &e);
    if (!f) return foreign_fail(err, e);
    if (!rel[0]) return foreign_fail(err, dir ? MG_E_BUSY : MG_E_ISDIR);
    if (!f->remove) return foreign_fail(err, MG_E_ACCESS);
    e = MG_E_IO;
    {
        char *mapped = mg_name_to_host(rel, MG_NAME_FOREIGN);
        bool ok = f->remove(f->user, root, mapped, dir, &e);
        free(mapped);
        return ok || foreign_fail(err, e);
    }
}

bool mg_foreign_rename(const char *from, const char *to, int *err)
{
    int from_root = 0, to_root = 0, e = MG_E_IO;
    const char *from_rel = "", *to_rel = "";
    const mg_foreign *f;
    /* One of them is an ordinary path: another file system, as far as a rename goes. */
    if (!mg_path_is_foreign(from) || !mg_path_is_foreign(to)) return foreign_fail(err, MG_E_XDEV);
    f = foreign_of(from, &from_root, &from_rel, &e);
    if (f) f = foreign_of(to, &to_root, &to_rel, &e);
    if (!f) return foreign_fail(err, e);
    if (!from_rel[0] || !to_rel[0]) return foreign_fail(err, MG_E_BUSY);
    if (!f->rename) return foreign_fail(err, MG_E_ACCESS);
    e = MG_E_IO;
    {
        char *from_mapped = mg_name_to_host(from_rel, MG_NAME_FOREIGN), *to_mapped = mg_name_to_host(to_rel, MG_NAME_FOREIGN);
        bool ok = f->rename(f->user, from_root, from_mapped, to_root, to_mapped, &e);
        free(from_mapped);
        free(to_mapped);
        return ok || foreign_fail(err, e);
    }
}

bool mg_path_mkdirs(const char *path)
{
    char *t = mg_strdup(path);
    char *p;
    mg_stat st;
    bool ok;
    for (p = t + 1; *p; p++) {
        if (*p != '/' && *p != '\\') continue;
        /* "C:/" is not something to create. */
        if (p > t && p[-1] == ':') continue;
        *p = 0;
        mg_path_mkdir(t, NULL);
        *p = '/';
    }
    mg_path_mkdir(t, NULL);
    ok = mg_path_stat(t, &st, NULL) && st.is_dir;
    free(t);
    return ok;
}

u8 *mg_file_read_all(const char *path, size_t *size)
{
    mg_file *f = mg_file_open(path, MG_O_READ, NULL);
    mg_stat st;
    u8 *buf;
    size_t got = 0;
    if (!f) return NULL;
    if (!mg_file_stat(f, &st) || st.size > 0x7FFFFFFFu) {
        mg_file_close(f);
        return NULL;
    }
    buf = (u8 *)mg_alloc((size_t)st.size + 1);
    while (got < (size_t)st.size) {
        i64 r = mg_file_read(f, buf + got, (size_t)st.size - got, NULL);
        if (r <= 0) break;
        got += (size_t)r;
    }
    mg_file_close(f);
    buf[got] = 0;
    if (size) *size = got;
    return buf;
}

bool mg_file_write_all(const char *path, const void *data, size_t size)
{
    mg_file *f = mg_file_open(path, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, NULL);
    size_t put = 0;
    if (!f) return false;
    while (put < size) {
        i64 r = mg_file_write(f, (const u8 *)data + put, size - put, NULL);
        if (r <= 0) break;
        put += (size_t)r;
    }
    mg_file_close(f);
    return put == size;
}
