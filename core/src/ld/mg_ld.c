#include "../artvm/mg_artvm.h"
#include "mg_ld_internal.h"

#include <stdio.h>

#include "../bionic/mg_bionic.h"
#include "../bionic/mg_fd.h"
#include "../mg_core.h"
#include "../host/mg_host.h"
#include "../ndk/mg_egl.h"
#include "../zip/mg_zip.h"

/* ------------------------------------------------------------------ state */

static mg_lock g_lock = MG_LOCK_NAMED("the linker's list of libraries");      /* the list of libraries; loading itself is serialised by g_load_lock */
static mg_lock g_load_lock = MG_LOCK_NAMED("the linker's loading lock");
static u32 g_load_owner;                   /* dlopen from a constructor re-enters on the same thread */
static int g_load_depth;
static mg_lib *g_libs, *g_libs_tail;
/* What the images the loader mapped hold in committed memory: their segments, read from their files (mg_ld_image_bytes). */
static u64 g_image_bytes;
static mg_zip g_apks[MG_LD_MAX_APKS];
static int g_napks;
static mg_zip g_service_apks[MG_LD_MAX_SCOPES];
static bool g_service_apk_ready[MG_LD_MAX_SCOPES];
/*
 * The calling thread's scope, in a word of its own that outlives the thread: another thread reads it to know whose code
 * this one runs (mg_gthread.scope_now, the end of an isolated process), and may still do so after the thread has ended,
 * when its thread-local variables are gone.
 */
static MG_THREAD_LOCAL volatile int *g_scope_cell;
static volatile int *scope_cell(void)
{
    if (!g_scope_cell) g_scope_cell = (volatile int *)mg_alloc(sizeof(int));
    return g_scope_cell;
}
int mg_ld_scope(void) { return g_scope_cell ? *g_scope_cell : 0; }
int mg_ld_set_scope(int scope)
{
    volatile int *cell = scope_cell();
    int old = *cell;
    *cell = scope;
    return old;
}
volatile int *mg_ld_scope_ptr(void) { return scope_cell(); }
#define g_service_scope (mg_ld_scope())
bool mg_ld_add_service_apk(const char *path, int scope) {
    char why[160];
    if (scope <= 0 || scope >= MG_LD_MAX_SCOPES) return false;
    if (g_service_apk_ready[scope]) return true;
    if (!mg_zip_open(&g_service_apks[scope], path, why, sizeof(why))) return false;
    g_service_apk_ready[scope] = true;
    return true;
}
static char *g_dirs[32];
/* Each folder's path as the app knows it, where it is known (a folder of a library loaded by its path): NULL otherwise. */
static char *g_dir_guests[32];
static int g_ndirs;
/* While mg_ld_load_file_at loads its file (under the load lock): that file's path as the app knows it, or NULL. */
static const char *g_load_guest;
static char *g_runtime_dirs[4];            /* where the runtime's own libraries are: never searched for an app's */
static int g_nruntime_dirs;
static const char *g_abi;
/*
 * Where the next library is to go (mg_ld_load_placed): the app's range [next, end), for the first library loaded and, when
 * recursive, for the ones it needs. Read and written under the load lock. `failed` says why the library did not fit.
 */
static struct {
    bool active, recursive, hint, first;
    u8 *next, *end;
    char failed[160];
} g_place;
static int g_verbosity = 1;
static size_t g_unresolved;
/*
 * While a library's relocations are applied in two passes (mg_ld.c's relocate), this is true during the first: an IFUNC
 * symbol then resolves to its resolver's address without the resolver being run. The resolvers are the library's own code,
 * which runs only in the second pass, after the text is made executable. Read and written under the load lock.
 */
static bool g_defer_ifunc;

typedef struct interposed {
    const char *name;
    void *fn;
} interposed;
static interposed g_interposed[64];
static int g_ninterposed;

/* For the tests (mg_ld_set_linking_hook): called on the loading thread once a library is listed, before it is linked. */
static void (*volatile g_linking_hook)(mg_lib *lib, void *user);
static void *volatile g_linking_user;

void mg_ld_set_linking_hook(void (*fn)(mg_lib *lib, void *user), void *user)
{
    g_linking_user = user;
    g_linking_hook = fn;
}

/* (The loading thread lifted above the app's others while it loads, mg_thread_lift_begin: QNX's turns.) */
static int g_load_lift = -1;

static void load_lock(void)
{
    u32 me = mg_thread_self_id();
    int lift;
    if (g_load_owner == me) {
        g_load_depth++;
        return;
    }
    lift = mg_thread_lift_begin();
    mg_lock_acquire(&g_load_lock);
    g_load_owner = me;
    g_load_depth = 1;
    g_load_lift = lift;
}

static void note_code_range(const u8 *map, size_t size);

static void load_unlock(void)
{
    if (--g_load_depth == 0) {
        int lift = g_load_lift;
        g_load_lift = -1;
        g_load_owner = 0;
        mg_lock_release(&g_load_lock);
        mg_thread_lift_end(lift);
    }
}

void mg_ld_set_verbosity(int v) { g_verbosity = v; }
size_t mg_ld_unresolved_count(void) { return g_unresolved; }

void mg_ld_interpose(const char *name, void *fn)
{
    if (g_ninterposed < (int)MG_COUNT(g_interposed)) {
        g_interposed[g_ninterposed].name = mg_strdup(name);
        g_interposed[g_ninterposed].fn = mg_host_entry(fn);
        g_ninterposed++;
    }
}

/* ---------------------------------------------------------------- sources */

bool mg_ld_add_apk(const char *path)
{
    char err[128];
    if (g_napks >= MG_LD_MAX_APKS) return false;
    if (!mg_zip_open(&g_apks[g_napks], path, err, sizeof(err))) {
        mg_err("ld: %s: %s", path, err);
        return false;
    }
    g_napks++;
    g_abi = NULL;
    return true;
}

const struct mg_zip *mg_ld_apk_at(int index) { return index >= 0 && index < g_napks ? &g_apks[index] : NULL; }

static void add_search_dir(const char *dir, const char *guest)
{
    int i;
    if (!dir || !dir[0]) return;
    load_lock();
    for (i = 0; i < g_ndirs; i++)
        if (!strcmp(g_dirs[i], dir)) {
            if (guest && !g_dir_guests[i]) g_dir_guests[i] = mg_strdup(guest);
            load_unlock();
            return;
        }
    if (g_ndirs < (int)MG_COUNT(g_dirs)) {
        g_dir_guests[g_ndirs] = guest ? mg_strdup(guest) : NULL;
        g_dirs[g_ndirs++] = mg_strdup(dir);
    }
    load_unlock();
}

void mg_ld_add_search_dir(const char *dir) { add_search_dir(dir, NULL); }

void mg_ld_add_runtime_dir(const char *dir)
{
    int i;
    for (i = 0; i < g_nruntime_dirs; i++)
        if (!strcmp(g_runtime_dirs[i], dir)) return;
    if (g_nruntime_dirs < (int)MG_COUNT(g_runtime_dirs)) g_runtime_dirs[g_nruntime_dirs++] = mg_strdup(dir);
}

static void count_one(const mg_zip_entry *e, void *user)
{
    size_t n = strlen(e->name);
    if (n > 3 && !strcmp(e->name + n - 3, ".so")) ++*(int *)user;
}

/*
 * The ABIs whose libraries are loaded, the best first (MG_APK_ABI_ARM): armeabi-v7a when any APK has it, the older armeabi
 * (ARMv5, which every ARMv7 runs) otherwise; elsewhere the processor's own.
 */
#if MG_APK_ABI_ARM
static const char *const g_abis[] = { "armeabi-v7a", "armeabi" };
#else
static const char *const g_abis[] = { MG_GUEST_ABI };
#endif

const char *mg_ld_abi(void)
{
    int a, i;
    if (g_abi) return g_abi;
    for (a = 0; a < (int)MG_COUNT(g_abis); a++) {
        char prefix[40];
        int n = 0;
        snprintf(prefix, sizeof(prefix), "lib/%s/", g_abis[a]);
        for (i = 0; i < g_napks; i++) mg_zip_each(&g_apks[i], prefix, count_one, &n);
        if (n) {
            g_abi = g_abis[a];
            return g_abi;
        }
    }
    return NULL;
}

/* Whether two host paths name one file as Windows compares them: case and either slash alike. */
static bool same_host_path(const char *a, const char *b)
{
    if (!a || !b) return false;
    for (; *a && *b; a++, b++) {
        char x = *a == '\\' ? '/' : *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b == '\\' ? '/' : *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return false;
    }
    return !*a && !*b;
}

/*
 * Whether a service scope is a process of the app's own (megler.Processes: its base APK the scope's), not another package's
 * service: its native libraries are then the app's, in every APK of it and in its libraries' folder, as all of an app's
 * processes share them on Android. Firefox's crash helper process loads libcrashhelper.so, which needs libmozglue.so,
 * in the split config.armeabi_v7a: looked for in the base APK alone, it was not found, and the helper wrote to address 0
 * (0.1.0.850).
 */
static bool scope_is_apps_own(int scope)
{
    const mg_zip *s, *app;
    if (scope <= 0 || scope >= MG_LD_MAX_SCOPES || !g_service_apk_ready[scope] || g_napks <= 0) return false;
    s = &g_service_apks[scope];
    app = &g_apks[0];
    /* (By its path; or, a path that names it otherwise, by its size and its entries' count and first one's CRC.) */
    return same_host_path(s->path, app->path) ||
           (s->size == app->size && s->count == app->count && s->count && s->entries[0].crc == app->entries[0].crc &&
            !strcmp(s->entries[0].name, app->entries[0].name));
}

static const mg_zip_entry *apk_lib(const char *name, const mg_zip **in)
{
    const char *abi = mg_ld_abi();
    char path[300];
    int i;
    if (g_service_scope) {
        const mg_zip_entry *e = NULL;
        int a;
        if (g_service_scope >= MG_LD_MAX_SCOPES || !g_service_apk_ready[g_service_scope]) return NULL;
        *in = &g_service_apks[g_service_scope];
        for (a = 0; a < (int)MG_COUNT(g_abis) && !e; a++) {
            snprintf(path, sizeof(path), "lib/%s/%s", g_abis[a], name);
            e = mg_zip_find(*in, path);
        }
        if (e || !scope_is_apps_own(g_service_scope)) return e;
        /* (An app's own process: its splits too, below.) */
    }
    if (!abi) return NULL;
    snprintf(path, sizeof(path), "lib/%s/%s", abi, name);
    for (i = 0; i < g_napks; i++) {
        const mg_zip_entry *e = mg_zip_find(&g_apks[i], path);
        if (e) {
            *in = &g_apks[i];
            return e;
        }
    }
    return NULL;
}

bool mg_ld_has_lib(const char *name)
{
    const mg_zip *z;
    int i;
    bool found = false;
    load_lock();
    if (apk_lib(name, &z)) { load_unlock(); return true; }
    if (g_service_scope && !scope_is_apps_own(g_service_scope)) { load_unlock(); return false; }
    for (i = 0; i < g_ndirs; i++) {
        char *p = mg_sprintf("%s/%s", g_dirs[i], name);
        mg_stat st;
        bool ok = mg_path_stat(p, &st, NULL) && !st.is_dir;
        free(p);
        if (ok) { found = true; break; }
    }
    load_unlock();
    return found;
}

bool mg_ld_has_runtime_lib(const char *name)
{
    int i;
    bool found = false;
    load_lock();
    for (i = 0; i < g_nruntime_dirs && !found; i++) {
        char *p = mg_sprintf("%s/%s", g_runtime_dirs[i], name);
        mg_stat st;
        found = mg_path_stat(p, &st, NULL) && !st.is_dir;
        free(p);
    }
    load_unlock();
    return found;
}

bool mg_ld_apk_lib_entry(const char *name, u64 *size, u32 *crc, bool *stored)
{
    const mg_zip *z = NULL;
    const mg_zip_entry *e;
    u64 at = 0;
    load_lock();
    e = apk_lib(name, &z);
    if (e) {
        *size = e->usize;
        *crc = e->crc;
        /* As read_lib_file takes it: a stored entry is read where it lies. */
        *stored = e->method == 0 && e->usize < 0x40000000u && mg_zip_stored_at(z, e, &at);
    }
    load_unlock();
    return e != NULL;
}

/*
 * A library's file: `*owned` says whether the bytes are ours to free. The
 * app's are in the APKs and then the folders named for them; the runtime's
 * only in the folders named for the runtime. (lib_source: mg_ld_internal.h.)
 */
bool mg_ld_src_read(const lib_source *s, u64 off, void *dst, size_t n)
{
    if (off > s->size || n > s->size - off) return false;
    if (!n) return true;
    if (s->file) {
        memcpy(dst, s->file + off, n);
        return true;
    }
    if (s->fh) {
        u8 *to = (u8 *)dst;
        int err = 0;
        while (n) {
            i64 got = mg_file_pread(s->fh, to, n, s->at + off, &err);
            if (got <= 0) return false;
            to += got;
            off += (u64)got;
            n -= (size_t)got;
        }
        return true;
    }
    return mg_zip_pread(s->zip, s->at + off, dst, n);
}
#define src_read mg_ld_src_read

/*
 * A library that is a file of its own as its source (lib_source: mg_ld_internal.h): read where it lies, and filled as
 * touched from it again. `path` is the source's to free (owned_path). False where the file cannot be opened.
 */
static bool open_lib_file(lib_source *src, char *path)
{
    int err = 0;
    mg_stat st;
    mg_file *f = mg_file_open(path, MG_O_READ, &err);
    memset(&st, 0, sizeof(st));
    if (!f || !mg_file_stat(f, &st) || st.is_dir || st.size > 0x40000000u) {
        if (f) mg_file_close(f);
        free(path);
        return false;
    }
    src->fh = f;
    src->size = (size_t)st.size;
    src->path = src->owned_path = path;
    src->refill = true;
    return true;
}

/* What a source holds, given back once the library is mapped: the file's handle, the path made for it. */
static void close_lib_source(lib_source *src)
{
    if (src->fh) mg_file_close(src->fh);
    src->fh = NULL;
    free(src->owned_path);
    src->owned_path = NULL;
    src->path = NULL;
}

/* The library's source (lib_source): a stored entry of an APK as it lies, else the file's bytes read (*owned: to be freed). */
static bool read_lib_file(const char *name, bool runtime, lib_source *src, bool *owned)
{
    const mg_zip *z = NULL;
    const mg_zip_entry *e = runtime ? NULL : apk_lib(name, &z);
    char **dirs = runtime ? g_runtime_dirs : g_dirs;
    int ndirs = runtime ? g_nruntime_dirs : g_service_scope && !scope_is_apps_own(g_service_scope) ? 0 : g_ndirs, i;
    u64 at;
    size_t size = 0;
    memset(src, 0, sizeof(*src));
    *owned = false;
    if (e) {
        /* (Known by its APK and its entry's CRC-32: a copy in another scope finds the same bytes; a stored one is read again.) */
        src->path = z->path;
        src->crc = e->crc;
        src->keyed = z->path != NULL;
        if (e->method == 0 && e->usize < 0x40000000u && mg_zip_stored_at(z, e, &at)) {
            src->zip = z;
            src->at = at;
            src->size = (size_t)e->usize;
            src->refill = src->keyed;
            return true;
        }
        src->file = mg_zip_read(z, e, 0x40000000u, &size);
        src->size = size;
        *owned = src->file != NULL;
        return src->file != NULL;
    }
    for (i = 0; i < ndirs; i++) {
        /* (A file of the Android root's or of the app's: read where it is, its pages filled again as they are touched.) */
        if (open_lib_file(src, mg_sprintf("%s/%s", dirs[i], name))) {
            if (!runtime && g_dir_guests[i]) src->guest = mg_sprintf("%s/%s", g_dir_guests[i], name);
            return true;
        }
    }
    return false;
}

/* ---------------------------------------------------------------- islands */

u8 *mg_island_alloc(mg_lib *lib, mg_addr near_addr, size_t size, size_t reach)
{
    int k;
    size = MG_ALIGN_UP(size, 4);
    if (lib->sealed) return NULL;
    /* The upper island first: it is the one every library has. */
    for (k = 1; k >= 0; k--) {
        u8 *at;
        size_t need;
        if (!lib->island[k] || lib->island_used[k] + size > lib->island_size[k]) continue;
        at = lib->island[k] + lib->island_used[k];
        if (reach) {
            mg_addr lo = (mg_addr)at, hi = (mg_addr)at + size;
            mg_addr d1 = lo > near_addr ? lo - near_addr : near_addr - lo;
            mg_addr d2 = hi > near_addr ? hi - near_addr : near_addr - hi;
            if (d1 >= reach || d2 >= reach) continue;
        }
        need = MG_ALIGN_UP(lib->island_used[k] + size, MG_PAGE);
        if (need > lib->island_committed[k]) {
            if (!mg_mem_commit(lib->island[k] + lib->island_committed[k], need - lib->island_committed[k], MG_PROT_RW)) return NULL;
            lib->island_committed[k] = need;
        }
        lib->island_used[k] += size;
        return at;
    }
    return NULL;
}

/* ---------------------------------------------------------------- symbols */

static u32 gnu_hash(const char *s)
{
    u32 h = 5381;
    for (; *s; s++) h = h * 33 + (u8)*s;
    return h;
}

static u32 sysv_hash(const char *s)
{
    u32 h = 0, g;
    for (; *s; s++) {
        h = (h << 4) + (u8)*s;
        g = h & 0xf0000000u;
        h ^= g;
        h ^= g >> 24;
    }
    return h;
}

static bool sym_exported(const ElfW(Sym) *s)
{
    int bind = ELF_ST_BIND(s->st_info);
    if (s->st_shndx == SHN_UNDEF) return false;
    if (bind != STB_GLOBAL && bind != STB_WEAK) return false;
    /* STV_HIDDEN (2) and STV_INTERNAL (1) never leave the library. */
    if ((s->st_other & 3) == 1 || (s->st_other & 3) == 2) return false;
    return true;
}

static const ElfW(Sym) *lib_lookup(const mg_lib *lib, const char *name, u32 gh, u32 sh)
{
    if (lib->gnu_buckets) {
        enum { BITS = sizeof(mg_addr) * 8 };
        mg_addr word = lib->gnu_bloom[(gh / BITS) % lib->gnu_bloom_size];
        mg_addr mask = ((mg_addr)1 << (gh % BITS)) | ((mg_addr)1 << ((gh >> lib->gnu_bloom_shift) % BITS));
        u32 i;
        if ((word & mask) != mask) return NULL;
        i = lib->gnu_buckets[gh % lib->gnu_nbuckets];
        if (i < lib->gnu_symoffset) return NULL;
        for (;; i++) {
            u32 hh = lib->gnu_chain[i - lib->gnu_symoffset];
            const ElfW(Sym) *s = &lib->symtab[i];
            if ((hh | 1) == (gh | 1) && sym_exported(s) && !strcmp(lib->strtab + s->st_name, name)) return s;
            if (hh & 1) break;
        }
        return NULL;
    }
    if (lib->sysv_bucket && lib->sysv_nbucket) {
        u32 i;
        for (i = lib->sysv_bucket[sh % lib->sysv_nbucket]; i && i < lib->sysv_nchain; i = lib->sysv_chain[i]) {
            const ElfW(Sym) *s = &lib->symtab[i];
            if (sym_exported(s) && !strcmp(lib->strtab + s->st_name, name)) return s;
        }
    }
    return NULL;
}

#if MG_ARCH_ARM32
bool mg_ld_exports_function(const mg_lib *lib, const char *name)
{
    const ElfW(Sym) *s = lib_lookup(lib, name, gnu_hash(name), sysv_hash(name));
    return s && ELF_ST_TYPE(s->st_info) == STT_FUNC;
}
#endif

static mg_addr sym_address(const mg_lib *lib, const ElfW(Sym) *s)
{
    mg_addr a = (mg_addr)lib->base + s->st_value;
    /* An IFUNC's resolver runs on the first pass only when nothing deferred it; otherwise its address is the resolver's. */
    if (ELF_ST_TYPE(s->st_info) == STT_GNU_IFUNC && !g_defer_ifunc) a = MG_GFN(mg_addr (*)(void), a)();
    return a;
}

static bool same_kind(const mg_lib *a, const mg_lib *b) { return a->runtime == b->runtime && a->service_scope == b->service_scope; }

/*
 * The library a load began with, while it and what it needs load: the root of bionic's local group, which every library
 * of the load looks its imports up in. A library's own scope here is its own DT_NEEDED closure, which leaves out its
 * siblings; a weak import one of them defines is found among those of the root's closure loaded so far.
 */
static mg_lib *g_load_root;
/* How many libraries are in the global group (mg_lib.global): none, as in most apps, and resolve looks at none. */
static volatile i32 g_nglobal;

static bool local_group_lookup(const mg_lib *lib, const char *name, u32 gh, u32 sh, mg_addr *addr, const ElfW(Sym) **sym, mg_lib **def)
{
    mg_lib *group[256];
    int n = 0, head = 0, i, k;
    if (!g_load_root || g_load_root == lib || !same_kind(g_load_root, lib)) return false;
    group[n++] = g_load_root;
    while (head < n) {
        mg_lib *l = group[head++];
        const ElfW(Sym) *s = lib_lookup(l, name, gh, sh);
        if (s) {
            *sym = s;
            *def = l;
            *addr = ELF_ST_TYPE(s->st_info) == STT_TLS ? s->st_value : sym_address(l, s);
            return true;
        }
        for (i = 0; i < l->nneeded && n < (int)(sizeof(group) / sizeof(group[0])); i++) {
            bool seen = false;
            if (!l->needed || !l->needed[i]) continue;
            for (k = 0; k < n && !seen; k++) seen = group[k] == l->needed[i];
            if (!seen) group[n++] = l->needed[i];
        }
    }
    return false;
}

static void *system_function(const char *name, bool load);
/* What only Megler's own libraries import from the core, by no name of the registry's (jni/mg_jni.c, dvm/mg_dvm_artdex.c). */
static void *mg_runtime_private(const char *name)
{
    void *mg_jni_private(const char *name);
    void *mg_dvm_art_private(const char *name);
    void *p = mg_jni_private(name);
    return p ? p : mg_dvm_art_private(name);
}

/*
 * Who defines `name` for an import of `lib`, as bionic's linker looks: the global group (libraries opened RTLD_GLOBAL or
 * marked DF_1_GLOBAL), then its own scope, then the system -- and for an import that is not weak, then any library of its
 * own kind, where Android would have refused to load it at all.
 *
 * Not for a weak one: Android leaves that 0 when neither group has it, and the library looks before it calls. Discord
 * Phoenix's liblibdiscord_wasm_host.so imports folly's sdallocx so (a sized free it uses when jemalloc is there, free
 * otherwise), and React Native's libreactnative.so, which it does not need, exports a variable of that name: folly's
 * pointer to the function, 0, in its .bss. Where libreactnative.so had loaded first, the import was bound to that
 * variable, and the first sized free executed the .bss: "access violation executing at pc ... in libreactnative.so
 * sdallocx", in ARM state, the variable's address being even (0.1.0.758 on a Surface 2).
 */
static bool resolve(mg_lib *lib, const char *name, bool weak, mg_addr *addr, const ElfW(Sym) **sym, mg_lib **def)
{
    u32 gh = gnu_hash(name), sh = sysv_hash(name);
    void *sys;
    mg_lib *l;
    int i;
    *sym = NULL;
    *def = NULL;
    for (i = 0; i < g_ninterposed; i++) {
        if (!strcmp(g_interposed[i].name, name)) {
            *addr = (mg_addr)g_interposed[i].fn;
            return true;
        }
    }
    for (l = g_nglobal ? g_libs : NULL; l; l = l->next) {
        const ElfW(Sym) *s = l->global && same_kind(l, lib) ? lib_lookup(l, name, gh, sh) : NULL;
        if (s) {
            *sym = s;
            *def = l;
            *addr = ELF_ST_TYPE(s->st_info) == STT_TLS ? s->st_value : sym_address(l, s);
            return true;
        }
    }
    for (i = 0; i < lib->nscope; i++) {
        const ElfW(Sym) *s = lib_lookup(lib->scope[i], name, gh, sh);
        if (s) {
            *sym = s;
            *def = lib->scope[i];
            *addr = ELF_ST_TYPE(s->st_info) == STT_TLS ? s->st_value : sym_address(lib->scope[i], s);
            return true;
        }
    }
    /* The system's libc.so's own imports, each a function of the core's by the rest of its name (tools/libc-so.py). */
    if (!strncmp(name, "__megler_", 9)) {
        /* (Or a function or table of the core's that only Megler's own libraries import, by no name dlsym knows: libart.so's.) */
        sys = mg_runtime_private(name + 9);
        if (!sys) sys = mg_bionic_find(name + 9);
        *addr = (mg_addr)sys;
        return sys != NULL;
    }
    /* A system function: libc.so's export where it has it (system_function); EGL and OpenGL ES are ANGLE's, found (and
       ANGLE loaded) only when something asks for them. */
    sys = system_function(name, false);
    if (sys) {
        *addr = (mg_addr)sys;
        return true;
    }
    if (weak) return local_group_lookup(lib, name, gh, sh, addr, sym, def);
    for (l = g_libs; l; l = l->next) {
        const ElfW(Sym) *s = same_kind(l, lib) ? lib_lookup(l, name, gh, sh) : NULL;
        if (s) {
            *sym = s;
            *def = l;
            *addr = ELF_ST_TYPE(s->st_info) == STT_TLS ? s->st_value : sym_address(l, s);
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------ relocations */

typedef struct reloc_hit {
    u32 index;
    bool want_fn;
    mg_addr addr;
    const ElfW(Sym) *sym;
    mg_lib *def;
} reloc_hit;

typedef struct reloc_ctx {
    mg_lib *lib;
    /* Only nonzero indices are looked up. Cache within one relocation
     * phase so IFUNC results and interposition never leak across loads. */
#ifdef MG_WP81
    reloc_hit recent[32];
#else
    reloc_hit recent[1];
#endif
    bool needs_resolvers;
    bool failed;
    /* 1: the relocations that run no guest code; 2: IFUNC and IRELATIVE, whose resolvers run on the now-executable text. */
    int phase;
} reloc_ctx;

/*
 * An import nothing provides, kept by its name in the library's string table the first time: several relocations may ask
 * for one name, and it is counted once. False when it was kept already. The same for a weak import nothing provides.
 */
static bool keep_name(const char ***names, u32 *count, u32 *cap, const char *name)
{
    u32 i;
    for (i = 0; i < *count; i++)
        if (!strcmp((*names)[i], name)) return false;
    if (*count == *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *names = (const char **)mg_realloc((void *)*names, *cap * sizeof(**names));
    }
    (*names)[(*count)++] = name;
    return true;
}

static bool keep_unresolved(mg_lib *lib, const char *name) { return keep_name(&lib->unresolved, &lib->stats.unresolved, &lib->unresolved_cap, name); }

/*
 * A weak import nobody provides is 0, as bionic leaves it, and the library is meant to look before it calls -- but an app
 * that imports a newer Android's functions weakly looks at the API level the platform says instead (Megler says 14), and
 * calls 0: 2GIS called AThermal_acquireManager so (0.1.0.799), and the log said nothing of it. So such names are said in a
 * line of their own as the library loads. Not those that are 0 on Android as well by design: C++'s initializers of
 * thread_local variables (_ZTH...), the toolchain's hooks (__gmon_start__, __register_frame_info, _ITM_..., _Jv_...).
 */
static void keep_weak_absent(mg_lib *lib, const char *name)
{
    if (!strncmp(name, "_ZTH", 4) || !strncmp(name, "__", 2) || !strncmp(name, "_ITM_", 5) || !strncmp(name, "_Jv_", 4)) return;
    keep_name(&lib->weak_absent, &lib->stats.weak_absent, &lib->weak_absent_cap, name);
}

/*
 * Those names, for the library's lines in the log as it loads: as many as fit in `cap` (the first at least in part), then
 * how many more there are.
 */
static void names_line(const char *const *names, u32 count, char *out, size_t cap)
{
    enum { MORE = 24 };                                       /* room kept for ", and 4294967295 more" */
    size_t n = 0;
    u32 i, said = 0;
    out[0] = 0;
    for (i = 0; i < count; i++) {
        size_t len = strlen(names[i]);
        if (n + 2 + len + MORE >= cap) break;
        n += (size_t)snprintf(out + n, cap - n, "%s%s", i ? ", " : "", names[i]);
        said++;
    }
    if (!said && count) {
        /* (A name too long for the line, a C++ one's: its start.) */
        n = (size_t)snprintf(out, cap - MORE, "%.*s...", (int)(cap - MORE - 4), names[0]);
        said = 1;
    }
    if (said < count) snprintf(out + n, cap - n, ", and %u more", (unsigned)(count - said));
}

static bool reloc_symbol(reloc_ctx *c, u32 index, bool want_fn, mg_addr *addr, const ElfW(Sym) **sym, mg_lib **def)
{
    mg_lib *lib = c->lib;
    const ElfW(Sym) *own;
    const char *name;
    reloc_hit *hit = &c->recent[index % MG_COUNT(c->recent)];
    if (hit->index == index && hit->want_fn == want_fn) {
        *addr = hit->addr;
        *sym = hit->sym;
        *def = hit->def;
        return true;
    }
    if (index >= lib->nsyms && lib->nsyms) {
        mg_err("ld: %s: relocation against symbol %u of %u", lib->name, index, lib->nsyms);
        return false;
    }
    own = &lib->symtab[index];
    name = lib->strtab + own->st_name;
    if (!resolve(lib, name, ELF_ST_BIND(own->st_info) == STB_WEAK, addr, sym, def)) {
        *sym = NULL;
        *def = NULL;
        if (ELF_ST_BIND(own->st_info) == STB_WEAK) {
            *addr = 0;
            if (c->phase == 1) keep_weak_absent(lib, name);
        } else if (c->phase != 1) {
            /* Counted, said and given its stub on the first pass: the second applies only what resolvers give, which this is not. */
            *addr = 0;
        } else if (!strncmp(name, "__megler_", 9)) {
            /* libc.so's entry for a function the core has not: a stub that says the function's name when it is called (the
               load says how many: system_libc). */
            *addr = mg_patch_unresolved_stub(lib, name + 9);
        } else {
            /* (Each name counted once, and said with the others in the library's line as it loads: mg_ld_load.) */
            bool first = keep_unresolved(lib, name);
            if (first) g_unresolved++;
            if (first && g_verbosity >= 2) mg_warn("ld: %s: unresolved %s %s", lib->name, want_fn ? "function" : "symbol", name);
            /* A function gets a stub that says so when called; data gets NULL, and a note now. */
            *addr = want_fn || ELF_ST_TYPE(own->st_info) == STT_FUNC ? mg_patch_unresolved_stub(lib, name) : 0;
            if (!*addr && first && g_verbosity < 2) mg_warn("ld: %s: unresolved data symbol %s", lib->name, name);
        }
    }
    hit->index = index;
    hit->want_fn = want_fn;
    hit->addr = *addr;
    hit->sym = *sym;
    hit->def = *def;
    return true;
}

/* A word of the guest's at `place`: 32 bits on the 32-bit ABIs, 64 on the others. */
static mg_addr rd_word(const u8 *place) { mg_addr v; memcpy(&v, place, sizeof(v)); return v; }
static void wr_word(u8 *place, mg_addr v) { memcpy(place, &v, sizeof(v)); }

#if MG_ARCH_ARM64 && MG_GUEST_CODE
/*
 * ARM64's TLS descriptors (R_AARCH64_TLSDESC), its compilers' way to a thread-local variable of another module or of the
 * global-dynamic kind: two words, a function and its argument. Code calls the function with x0 the descriptor and adds
 * what it returns in x0 to its thread pointer; the function may change no other register. Every library's thread-local
 * block is in this layer's static block (ld/mg_tls.c), so one function serves them all: it returns the descriptor's
 * second word, the variable's offset from the thread pointer.
 */
void mg_tlsdesc_static(void);
__asm__(".text\n"
        ".p2align 2\n"
        ".globl mg_tlsdesc_static\n"
        ".hidden mg_tlsdesc_static\n"
        ".type mg_tlsdesc_static, %function\n"
        "mg_tlsdesc_static:\n"
        "ldr x0, [x0, #8]\n"
        "ret\n"
        ".size mg_tlsdesc_static, .-mg_tlsdesc_static\n");
#endif

/*
 * One relocation. `addend` is RELA's (the 64-bit ABIs), or for REL (the 32-bit ones) what the place holds, read here when
 * `has_addend` is false. The values are the same on every processor, but for TLS: a thread pointer offset is from the
 * guest's thread pointer to the variable, which is this layer's own block (ld/mg_tls.c) and not x86's variant II, and
 * code adds it to the pointer whichever way the architecture lays its static TLS out.
 */
static void apply_reloc(reloc_ctx *c, mg_addr r_offset, mg_addr r_info, mg_addr addend, bool has_addend)
{
    mg_lib *lib = c->lib;
    u32 type = (u32)ELFW_R_TYPE(r_info), index = (u32)ELFW_R_SYM(r_info);
    u8 *place;
    mg_addr s = 0;
    const ElfW(Sym) *sym = NULL;
    mg_lib *def = NULL;
    if (type == MG_R_NONE) return;
    if (r_offset < lib->vmin || r_offset > lib->vmax - sizeof(mg_addr)) {
        mg_err("ld: %s: relocation outside the image (0x%llx)", lib->name, (unsigned long long)r_offset);
        c->failed = true;
        return;
    }
    if (lib->text && r_offset < lib->thi && r_offset + sizeof(mg_addr) > lib->tlo) {
        /* (A text relocation in a library that does not say it has them, DT_TEXTREL: its code is shared, and not written.) */
        mg_err("ld: %s: a relocation into its code (+0x%llx), which is shared: left out", lib->name, (unsigned long long)r_offset);
        c->failed = true;
        return;
    }
    place = lib->base + r_offset;
    if (!has_addend) addend = rd_word(place);
    if (index && !reloc_symbol(c, index, type == MG_R_JUMP_SLOT, &s, &sym, &def)) {
        c->failed = true;
        return;
    }
    /*
     * A relocation whose value a resolver gives -- IRELATIVE, or one against an IFUNC symbol -- is applied on the second
     * pass, when the text that holds the resolver is executable; every other relocation on the first. (In the first pass,
     * sym_address returned the resolver's own address, not its result, so sym still tells an IFUNC apart.)
     */
    bool resolver = type == MG_R_IRELATIVE || (sym && ELF_ST_TYPE(sym->st_info) == STT_GNU_IFUNC);
    if (resolver) c->needs_resolvers = true;
    if (resolver != (c->phase == 2)) return;
    if (type == MG_R_RELATIVE) {
        wr_word(place, (mg_addr)lib->base + addend);
    } else if (type == MG_R_ABS) {
        wr_word(place, s + addend);
    } else if (type == MG_R_PCREL) {
        wr_word(place, s + addend - (mg_addr)place);
    } else if (type == MG_R_GLOB_DAT || type == MG_R_JUMP_SLOT) {
        /* (RELA's addend is added on ARM64, as its psABI says; x86_64's is 0.) */
        wr_word(place, MG_RELOC_RELA ? s + addend : s);
    } else if (type == MG_R_IRELATIVE) {
        wr_word(place, MG_GFN(mg_addr (*)(void), (mg_addr)lib->base + addend)());
    } else if (type == MG_R_DTPMOD) {
        wr_word(place, index ? (def ? def->tls_module : 0) : lib->tls_module);
    } else if (type == MG_R_DTPOFF) {
        wr_word(place, s + addend);
    } else if (type == MG_R_TPOFF) {
        mg_lib *owner = index ? def : lib;
        if (!owner || !owner->has_tls) {
            mg_err("ld: %s: thread-local relocation against a library with no thread-local data", lib->name);
            c->failed = true;
            return;
        }
        if (owner->tls_dynamic) {
            /* (Its block is in no place a thread pointer offset reaches: ld/mg_tls.c, "dynamic".) */
            mg_err("ld: %s: an initial-exec access to %s's thread-local data, which had no place left in the static blocks", lib->name,
                   owner->name);
            c->failed = true;
            return;
        }
        wr_word(place, owner->tls_offset + s + addend);
#if MG_ARCH_ARM64 && MG_GUEST_CODE
    } else if (type == MG_R_TLSDESC) {
        mg_lib *owner = index ? def : lib;
        if (!owner || !owner->has_tls || owner->tls_dynamic || r_offset > lib->vmax - 2 * sizeof(mg_addr)) {
            mg_err("ld: %s: a TLS descriptor against a library with no thread-local data, or outside the image", lib->name);
            c->failed = true;
            return;
        }
        wr_word(place, (mg_addr)mg_tlsdesc_static);
        wr_word(place + sizeof(mg_addr), owner->tls_offset + s + addend);
#endif
    } else {
        mg_err("ld: %s: relocation type %u is not supported", lib->name, type);
        c->failed = true;
    }
}

static bool sleb(const u8 **p, const u8 *end, i64 *out)
{
    u64 v = 0;
    u32 shift = 0;
    u8 b;
    do {
        if (*p >= end || shift > 63) return false;
        b = *(*p)++;
        v |= (u64)(b & 0x7f) << shift;
        shift += 7;
    } while (b & 0x80);
    if (shift < 64 && (b & 0x40)) v |= ~(u64)0 << shift;
    *out = (i64)v;
    return true;
}

/* Android's packed relocations ("APS2"): groups of entries sharing an info word or an offset step. */
static bool apply_packed(reloc_ctx *c, const u8 *data, u32 size)
{
    const u8 *p = data + 4, *end = data + size;
    i64 count, offset, n = 0, addend = 0;
    if (size < 4 || memcmp(data, "APS2", 4)) {
        mg_err("ld: %s: packed relocations in an unknown format", c->lib->name);
        return false;
    }
    if (!sleb(&p, end, &count) || !sleb(&p, end, &offset)) return false;
    while (n < count) {
        i64 group, flags, delta = 0, info = 0, i, d;
        if (!sleb(&p, end, &group) || !sleb(&p, end, &flags)) return false;
        if ((flags & 2) && !sleb(&p, end, &delta)) return false;      /* grouped by offset delta */
        if ((flags & 1) && !sleb(&p, end, &info)) return false;       /* grouped by info */
        /* An addend shared by the group, or (below) one for each: deltas from the last, RELA's only (REL's are in place). */
        if ((flags & 8) && (flags & 4)) {
            if (!sleb(&p, end, &d)) return false;
            addend += d;
        } else if (!(flags & 8)) {
            addend = 0;
        }
        for (i = 0; i < group && n < count; i++, n++) {
            if (flags & 2) offset += delta;
            else {
                if (!sleb(&p, end, &d)) return false;
                offset += d;
            }
            if (!(flags & 1) && !sleb(&p, end, &info)) return false;
            if ((flags & 8) && !(flags & 4)) {
                if (!sleb(&p, end, &d)) return false;
                addend += d;
            }
            apply_reloc(c, (mg_addr)offset, (mg_addr)info, (mg_addr)addend, MG_RELOC_RELA != 0);
        }
    }
    return true;
}

/* RELR: an address, then bitmaps each covering the words that follow the last one (31 on the 32-bit ABIs, 63 on the others). */
static void apply_relr(mg_lib *lib, const mg_addr *relr, size_t size)
{
    enum { W = sizeof(mg_addr), BITS = sizeof(mg_addr) * 8 - 1 };
    size_t n = size / W, i;
    mg_addr where = 0;
    for (i = 0; i < n; i++) {
        mg_addr e = relr[i];
        if (!(e & 1)) {
            if (e < lib->vmin || e > lib->vmax - W || (lib->text && e < lib->thi)) continue;
            wr_word(lib->base + e, rd_word(lib->base + e) + (mg_addr)lib->base);
            where = e + W;
        } else {
            u32 bit;
            for (bit = 0; bit < BITS; bit++) {
                if ((e >> (bit + 1)) & 1) {
                    mg_addr at = where + bit * W;
                    if (at >= lib->vmin && at <= lib->vmax - W && !(lib->text && at < lib->thi))
                        wr_word(lib->base + at, rd_word(lib->base + at) + (mg_addr)lib->base);
                }
            }
            where += BITS * W;
        }
    }
}

/*
 * Relocations in two passes. Pass 1 (phase 1) applies all that read or write only data -- the great majority -- while the
 * text is still writable and not yet made executable. Between the passes the caller patches the text and makes it
 * executable (seal_text). Pass 2 (phase 2) applies the few whose value a resolver computes: IRELATIVE, and relocations
 * against an IFUNC symbol. Those resolvers are the library's own functions; they must run on executable text, and they
 * write the GOT, which is still writable until the RELRO is sealed afterwards. On a device that enforces W^X (the phone)
 * running a resolver before its text is executable faults; qemu, which reads guest pages rather than executing them, does
 * not, so this showed only on the phone.
 */
static bool relocate(mg_lib *lib, int phase, bool *needs_resolvers)
{
    reloc_ctx c;
    size_t i;
    memset(&c, 0, sizeof(c));
    c.lib = lib;
    c.phase = phase;
    g_defer_ifunc = phase == 1;
    if (phase == 1 && lib->relr) apply_relr(lib, lib->relr, lib->relrsz);   /* RELR is all base-relative: no resolvers */
    if (lib->android_rel && !apply_packed(&c, lib->android_rel, lib->android_relsz)) {
        mg_err("ld: %s: packed relocations are damaged", lib->name);
        g_defer_ifunc = false;
        return false;
    }
#if MG_RELOC_RELA
    for (i = 0; i < lib->relsz / sizeof(mg_reloc); i++) apply_reloc(&c, lib->rel[i].r_offset, lib->rel[i].r_info, (mg_addr)lib->rel[i].r_addend, true);
    for (i = 0; i < lib->pltrelsz / sizeof(mg_reloc); i++)
        apply_reloc(&c, lib->jmprel[i].r_offset, lib->jmprel[i].r_info, (mg_addr)lib->jmprel[i].r_addend, true);
#else
    for (i = 0; i < lib->relsz / sizeof(mg_reloc); i++) apply_reloc(&c, lib->rel[i].r_offset, lib->rel[i].r_info, 0, false);
    for (i = 0; i < lib->pltrelsz / sizeof(mg_reloc); i++) apply_reloc(&c, lib->jmprel[i].r_offset, lib->jmprel[i].r_info, 0, false);
#endif
    g_defer_ifunc = false;
    if (needs_resolvers && !c.failed) *needs_resolvers = c.needs_resolvers;
    return !c.failed;
}

/* ---------------------------------------------------------------- mapping */

static bool in_image(const mg_lib *lib, mg_addr vaddr, mg_addr size)
{
    return vaddr >= lib->vmin && vaddr <= lib->vmax && size <= lib->vmax - vaddr;
}

static bool parse_dynamic(mg_lib *lib)
{
    const ElfW(Dyn) *d;
    mg_addr strsz = 0, hash = 0, gnu = 0, symtab = 0, strtab = 0, rel = 0, jmprel = 0, arel = 0, relr = 0, init_array = 0, soname = 0;
    u32 nneeded = 0, i;
    bool have_soname = false;
    if (!lib->dyn) {
        mg_err("ld: %s: no dynamic section", lib->name);
        return false;
    }
    for (d = lib->dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_NEEDED: nneeded++; break;
        case DT_STRTAB: strtab = d->d_val; break;
        case DT_STRSZ: strsz = d->d_val; break;
        case DT_SYMTAB: symtab = d->d_val; break;
        case DT_HASH: hash = d->d_val; break;
        case DT_GNU_HASH: gnu = d->d_val; break;
#if MG_RELOC_RELA
        case DT_RELA: rel = d->d_val; break;
        case DT_RELASZ: lib->relsz = d->d_val; break;
        case DT_REL:
            mg_err("ld: %s: REL relocations in a library of a 64-bit ABI, which has RELA", lib->name);
            return false;
        case DT_ANDROID_RELA: arel = d->d_val; break;
        case DT_ANDROID_RELASZ: lib->android_relsz = d->d_val; break;
#else
        case DT_REL: rel = d->d_val; break;
        case DT_RELSZ: lib->relsz = d->d_val; break;
        case DT_RELA:
            mg_err("ld: %s: RELA relocations in a library of a 32-bit ABI, which has REL", lib->name);
            return false;
        case DT_ANDROID_REL: arel = d->d_val; break;
        case DT_ANDROID_RELSZ: lib->android_relsz = d->d_val; break;
#endif
        case DT_JMPREL: jmprel = d->d_val; break;
        case DT_PLTRELSZ: lib->pltrelsz = d->d_val; break;
        case DT_PLTREL:
            if (d->d_val != (MG_RELOC_RELA ? DT_RELA : DT_REL)) {
                mg_err("ld: %s: its PLT's relocations are not of its ABI's kind", lib->name);
                return false;
            }
            break;
        case DT_RELR: case DT_ANDROID_RELR: relr = d->d_val; break;
        case DT_RELRSZ: case DT_ANDROID_RELRSZ: lib->relrsz = d->d_val; break;
        case DT_INIT: lib->init_fn = d->d_val; break;
        case DT_INIT_ARRAY: init_array = d->d_val; break;
        case DT_INIT_ARRAYSZ: lib->init_array_count = (u32)(d->d_val / sizeof(mg_addr)); break;
        case DT_SONAME: soname = d->d_val; have_soname = true; break;
        case DT_FLAGS_1:
            if ((d->d_val & DF_1_GLOBAL) && !lib->global) {
                lib->global = true;
                mg_atomic_add(&g_nglobal, 1);
            }
            break;
        default: break;
        }
    }
    if (!strtab || !symtab || !in_image(lib, strtab, strsz) || !in_image(lib, symtab, 16)) {
        mg_err("ld: %s: symbol or string table missing", lib->name);
        return false;
    }
    lib->strtab = (const char *)lib->base + strtab;
    lib->symtab = (const ElfW(Sym) *)(lib->base + symtab);
    if (rel && in_image(lib, rel, lib->relsz)) lib->rel = (const mg_reloc *)(lib->base + rel); else lib->relsz = 0;
    if (jmprel && in_image(lib, jmprel, lib->pltrelsz)) lib->jmprel = (const mg_reloc *)(lib->base + jmprel); else lib->pltrelsz = 0;
    if (arel && in_image(lib, arel, lib->android_relsz)) lib->android_rel = lib->base + arel; else lib->android_relsz = 0;
    if (relr && in_image(lib, relr, lib->relrsz)) lib->relr = (const mg_addr *)(lib->base + relr); else lib->relrsz = 0;
    if (init_array && in_image(lib, init_array, lib->init_array_count * sizeof(mg_addr))) lib->init_array = (const mg_addr *)(lib->base + init_array);
    else lib->init_array_count = 0;

    if (gnu && in_image(lib, gnu, 16)) {
        const u32 *g = (const u32 *)(lib->base + gnu);
        lib->gnu_nbuckets = g[0];
        lib->gnu_symoffset = g[1];
        lib->gnu_bloom_size = g[2];
        lib->gnu_bloom_shift = g[3];
        lib->gnu_bloom = (const mg_addr *)(g + 4);
        lib->gnu_buckets = (const u32 *)(lib->gnu_bloom + lib->gnu_bloom_size);
        lib->gnu_chain = lib->gnu_buckets + lib->gnu_nbuckets;
        if (!lib->gnu_nbuckets || !lib->gnu_bloom_size
            || !in_image(lib, gnu, 16 + sizeof(mg_addr) * lib->gnu_bloom_size + 4 * (mg_addr)lib->gnu_nbuckets)) {
            lib->gnu_buckets = NULL;
        } else {
            /* The table does not say how many symbols there are: the last chain of the highest bucket ends them. */
            u32 top = 0;
            for (i = 0; i < lib->gnu_nbuckets; i++)
                if (lib->gnu_buckets[i] > top) top = lib->gnu_buckets[i];
            if (top >= lib->gnu_symoffset) {
                while (!(lib->gnu_chain[top - lib->gnu_symoffset] & 1)) top++;
                lib->nsyms = top + 1;
            } else {
                lib->nsyms = lib->gnu_symoffset;
            }
        }
    }
    if (hash && in_image(lib, hash, 8)) {
        const u32 *h = (const u32 *)(lib->base + hash);
        if (in_image(lib, hash, 8 + 4 * (h[0] + h[1]))) {
            lib->sysv_nbucket = h[0];
            lib->sysv_nchain = h[1];
            lib->sysv_bucket = h + 2;
            lib->sysv_chain = h + 2 + h[0];
            if (lib->sysv_nchain > lib->nsyms) lib->nsyms = lib->sysv_nchain;
        }
    }
    if (!lib->gnu_buckets && !lib->sysv_bucket) {
        mg_err("ld: %s: no symbol hash table", lib->name);
        return false;
    }
    if (have_soname && soname < strsz) lib->soname = mg_strdup(lib->strtab + soname);
    lib->needed_names = (char **)mg_alloc(sizeof(char *) * (nneeded + 1));
    lib->needed = (mg_lib **)mg_alloc(sizeof(mg_lib *) * (nneeded + 1));
    for (d = lib->dyn; d->d_tag != DT_NULL; d++)
        if (d->d_tag == DT_NEEDED && d->d_val < strsz) lib->needed_names[lib->nneeded++] = mg_strdup(lib->strtab + d->d_val);
    return true;
}

/* Thread-pointer reads in [off, off + size) of the source, as mg_patch_count_tp_reads counts them in one buffer. */
static size_t count_tp_reads(const lib_source *src, u64 off, size_t size)
{
    enum { PIECE = 1 << 20 };
    size_t done = 0, n = 0;
    u8 *buf;
    if (src->file) return mg_patch_count_tp_reads(src->file + off, size);
    /* A piece at a time, each read 2 bytes longer, so that an instruction across a piece's end is counted once, in that piece
       (a window is 4 bytes, taken every 2; PIECE is a multiple of 4, which keeps the 32-bit ARM ones' alignment). */
    buf = (u8 *)mg_alloc(PIECE + 2);
    while (done < size) {
        size_t want = size - done > PIECE + 2 ? PIECE + 2 : size - done;
        if (!src_read(src, off + done, buf, want)) break;
        n += mg_patch_count_tp_reads(buf, want);
        done += PIECE;
    }
    free(buf);
    return n;
}

/*
 * Island bytes per thread-pointer read counted: 12 for the coprocessor read, 24 for QNX's chain of loads (arm/mg_patch.c,
 * mg_guest_tp_chain).
 */
#if defined(__QNXNTO__)
#define MG_ISLAND_PER_TP_READ 24
#else
#define MG_ISLAND_PER_TP_READ 16
#endif

/* How much island a library may need, from its file alone: PLT entries and thread-pointer reads, plus a stub per import. */
static size_t island_estimate(const lib_source *src, const ElfW(Phdr) *ph, int phnum)
{
    size_t need = 8192, size = src->size;
    int i;
    for (i = 0; i < phnum; i++) {
        if (ph[i].p_type == PT_LOAD && (ph[i].p_flags & PF_X) && ph[i].p_offset <= size && ph[i].p_filesz <= size - ph[i].p_offset)
            need += count_tp_reads(src, ph[i].p_offset, ph[i].p_filesz) * MG_ISLAND_PER_TP_READ;
        if (ph[i].p_type == PT_DYNAMIC && ph[i].p_offset <= size && ph[i].p_filesz <= size - ph[i].p_offset) {
            ElfW(Dyn) *d = (ElfW(Dyn) *)mg_alloc(ph[i].p_filesz + sizeof(ElfW(Dyn)));
            size_t n = (size_t)(ph[i].p_filesz / sizeof(ElfW(Dyn))), k;
            if (!src_read(src, ph[i].p_offset, d, ph[i].p_filesz)) n = 0;
            for (k = 0; k < n && d[k].d_tag != DT_NULL; k++) {
                /* 12 bytes of thunk per PLT entry, 16 of stub should its import be missing; other relocations may need stubs too. */
                if (d[k].d_tag == DT_PLTRELSZ) need += (size_t)(d[k].d_val / sizeof(mg_reloc)) * 28;
                if (d[k].d_tag == (MG_RELOC_RELA ? DT_RELASZ : DT_RELSZ)) need += (size_t)(d[k].d_val / sizeof(mg_reloc)) / 4;
            }
            free(d);
        }
    }
    return MG_ALIGN_UP(need, 65536);
}

#if MG_ARCH_ARM64
static int cmp_mark(const void *a, const void *b)
{
    const mg_addr *x = (const mg_addr *)a, *y = (const mg_addr *)b;
    return x[0] < y[0] ? -1 : x[0] > y[0] ? 1 : 0;
}

/*
 * ARM64: the spans of data among the library's executable sections (mg_lib's data), from its symbol table's mapping
 * symbols -- local, untyped, $d (or $d.<any>) where data starts and $x where instructions start again, as the AArch64
 * ELF ABI tells a disassembler the two apart -- where it still has a symbol table. Hand-written assembly keeps its
 * constants and banners beside its code (BoringSSL's ChaCha20 its "expand 32-byte k", SHA-256 its table), and a word of
 * them may read as an instruction that writes x18. A table of more than 4 MB (an app's library left unstripped) is not
 * read at every load: nothing is left out of such a library's count.
 */
static void read_data_spans(mg_lib *lib, const lib_source *src, const ElfW(Shdr) *sh, size_t n)
{
    const ElfW(Shdr) *tab = NULL, *str;
    ElfW(Sym) *syms;
    char *names;
    mg_addr (*marks)[3];                /* address, 1 where data starts, the end of its section */
    size_t i, count, nmarks = 0;
    for (i = 0; i < n && !tab; i++)
        if (sh[i].sh_type == SHT_SYMTAB && sh[i].sh_entsize == sizeof(ElfW(Sym)) && sh[i].sh_link < n) tab = &sh[i];
    if (!tab) return;
    str = &sh[tab->sh_link];
    count = (size_t)(tab->sh_size / sizeof(ElfW(Sym)));
    if (str->sh_type != SHT_STRTAB || !count || !str->sh_size || tab->sh_size > (4u << 20) || str->sh_size > (4u << 20)) return;
    syms = (ElfW(Sym) *)mg_alloc(count * sizeof(ElfW(Sym)));
    names = (char *)mg_alloc((size_t)str->sh_size + 1);
    marks = (mg_addr(*)[3])mg_alloc(count * sizeof(*marks));
    if (src_read(src, tab->sh_offset, syms, count * sizeof(ElfW(Sym))) && src_read(src, str->sh_offset, names, (size_t)str->sh_size)) {
        names[str->sh_size] = 0;
        for (i = 0; i < count; i++) {
            const ElfW(Sym) *s = &syms[i];
            const char *name = s->st_name < str->sh_size ? names + s->st_name : "";
            const ElfW(Shdr) *in;
            if (ELF_ST_BIND(s->st_info) != STB_LOCAL || ELF_ST_TYPE(s->st_info) != STT_NOTYPE || name[0] != '$'
                || (name[1] != 'd' && name[1] != 'x') || (name[2] && name[2] != '.') || s->st_shndx == SHN_UNDEF || s->st_shndx >= n)
                continue;
            in = &sh[s->st_shndx];
            if (in->sh_type != SHT_PROGBITS || (in->sh_flags & (SHF_ALLOC | SHF_EXECINSTR)) != (SHF_ALLOC | SHF_EXECINSTR)) continue;
            marks[nmarks][0] = (mg_addr)s->st_value;
            marks[nmarks][1] = name[1] == 'd';
            marks[nmarks][2] = (mg_addr)(in->sh_addr + in->sh_size);
            nmarks++;
        }
        qsort(marks, nmarks, sizeof(*marks), cmp_mark);
        /* Each $d to the next $x of its section (or the section's end); a run of $d is one span. */
        for (i = 0; i < nmarks;) {
            mg_addr start = marks[i][0], end = marks[i][2];
            size_t j = i + 1;
            if (!marks[i][1]) {
                i++;
                continue;
            }
            while (j < nmarks && marks[j][0] < end && marks[j][1]) j++;
            if (j < nmarks && marks[j][0] < end) end = marks[j][0];
            if (start < end) {
                if (!(lib->ndata & 15)) lib->data = (mg_addr(*)[2])mg_realloc(lib->data, (size_t)(lib->ndata + 16) * sizeof(*lib->data));
                lib->data[lib->ndata][0] = start;
                lib->data[lib->ndata][1] = end;
                lib->ndata++;
            }
            i = j;
        }
    }
    free(marks);
    free(names);
    free(syms);
}
#endif

/*
 * The library's executable sections from its section headers (mg_lib's code). Each must lie in an executable segment's
 * bytes from the file, at the address that segment gives its offset; headers that do not (stripped, or made up to
 * mislead a disassembler), or more than eight such sections, and none is known: the segments are then looked at whole.
 * On ARM64, where they are known, the spans of data among them too (read_data_spans).
 */
static void read_code_sections(mg_lib *lib, const lib_source *src, const ElfW(Ehdr) *eh)
{
    size_t n = eh->e_shnum, size = src->size, i;
    ElfW(Shdr) *sh;
    int found = 0, k;
    if (!eh->e_shoff || eh->e_shentsize != sizeof(ElfW(Shdr)) || !n || n > 4096 || eh->e_shoff > size
        || n * sizeof(ElfW(Shdr)) > size - eh->e_shoff)
        return;
    sh = (ElfW(Shdr) *)mg_alloc(n * sizeof(ElfW(Shdr)));
    if (!src_read(src, eh->e_shoff, sh, n * sizeof(ElfW(Shdr)))) {
        free(sh);
        return;
    }
    for (i = 0; i < n && found >= 0; i++) {
        const ElfW(Shdr) *s = &sh[i];
        bool inside = false;
        if (s->sh_type != SHT_PROGBITS || (s->sh_flags & (SHF_ALLOC | SHF_EXECINSTR)) != (SHF_ALLOC | SHF_EXECINSTR) || !s->sh_size) continue;
        for (k = 0; k < lib->phnum && !inside; k++) {
            const ElfW(Phdr) *p = &lib->phdr[k];
            inside = p->p_type == PT_LOAD && (p->p_flags & PF_X) && s->sh_addr >= p->p_vaddr && s->sh_size <= p->p_filesz
                && s->sh_addr - p->p_vaddr <= p->p_filesz - s->sh_size && s->sh_offset >= p->p_offset
                && s->sh_offset - p->p_offset == s->sh_addr - p->p_vaddr;
        }
        if (!inside || found == 8) {
            found = -1;
            break;
        }
        lib->code[found][0] = s->sh_addr;
        lib->code[found][1] = s->sh_addr + s->sh_size;
        found++;
    }
    lib->ncode = found > 0 ? found : 0;
#if MG_ARCH_ARM64
    if (lib->ncode) read_data_spans(lib, src, sh, n);
#endif
    free(sh);
}

/* Note `name` of `type` among the notes in [p, p + size), each name and description padded to `align`. */
static bool has_note(const u8 *p, size_t size, size_t align, const char *name, u32 type)
{
    size_t n = strlen(name) + 1;
    while (size >= 12) {
        u32 namesz, descsz, kind;
        size_t whole;
        memcpy(&namesz, p, 4);
        memcpy(&descsz, p + 4, 4);
        memcpy(&kind, p + 8, 4);
        if (namesz > size || descsz > size) return false;
        whole = 12 + MG_ALIGN_UP((size_t)namesz, align) + MG_ALIGN_UP((size_t)descsz, align);
        if (whole > size) return false;
        if (kind == type && namesz >= n && namesz <= MG_ALIGN_UP(n, 4) && !memcmp(p + 12, name, n)) return true;
        p += whole;
        size -= whole;
    }
    return false;
}

/*
 * Go's build ID note (owner "Go", type 4), which every library of Go's has in a PT_NOTE of its first segment; looked for
 * only where a segment has the notes' bytes from the file (elsewhere the image is not committed).
 */
static bool go_note(const mg_lib *lib)
{
    int i, k;
    for (i = 0; i < lib->phnum; i++) {
        const ElfW(Phdr) *note = &lib->phdr[i];
        if (note->p_type != PT_NOTE) continue;
        for (k = 0; k < lib->phnum; k++) {
            const ElfW(Phdr) *load = &lib->phdr[k];
            if (load->p_type == PT_LOAD && note->p_vaddr >= load->p_vaddr && note->p_filesz <= load->p_filesz &&
                note->p_vaddr - load->p_vaddr <= load->p_filesz - note->p_filesz &&
                has_note(lib->base + note->p_vaddr, (size_t)note->p_filesz, note->p_align == 8 ? 8 : 4, "Go", 4))
                return true;
        }
    }
    return false;
}

bool mg_ld_lib_is_go(const mg_lib *lib) { return lib && lib->go; }

/* The bytes of the PT_LOADs' pages (as map_library commits them, a segment at a time) that lie in [a, b), by address from base. */
static u64 segment_pages_in(const mg_lib *lib, mg_addr a, mg_addr b)
{
    u64 n = 0;
    int i;
    for (i = 0; i < lib->phnum; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        mg_addr lo, hi;
        if (p->p_type != PT_LOAD) continue;
        lo = MG_ALIGN_DOWN(p->p_vaddr, MG_PAGE);
        hi = MG_ALIGN_UP(p->p_vaddr + p->p_memsz, MG_PAGE);
        if (lo < a) lo = a;
        if (hi > b) hi = b;
        if (hi > lo) n += hi - lo;
    }
    return n;
}

static MG_THREAD_LOCAL u64 t_map_steps[6];

static mg_lib *map_library(const char *name, const lib_source *src)
{
    ElfW(Ehdr) ehdr;
    const ElfW(Ehdr) *eh = &ehdr;
    ElfW(Phdr) *ph;
    mg_lib *lib;
    mg_ld_text *text = NULL;
    mg_addr vmin = (mg_addr)-1, vmax = 0;
    size_t isl, image, below, size = src->size;
    u64 committed = 0;
    int i;
    if (size < sizeof(ElfW(Ehdr)) || !src_read(src, 0, &ehdr, sizeof(ehdr)) || memcmp(eh->e_ident, "\177ELF", 4)) {
        mg_err("ld: %s: not an ELF file", name);
        return NULL;
    }
    if (eh->e_ident[4] != MG_ELFCLASS || eh->e_ident[5] != 1 || eh->e_machine != MG_EM || eh->e_type != ET_DYN) {
        mg_err("ld: %s: not a shared object of %s (class %u, machine %u, type %u)", name, MG_GUEST_ABI, eh->e_ident[4], eh->e_machine, eh->e_type);
        return NULL;
    }
    /*
     * Protected or modded libraries (a mod menu's libRMS.so) are written with program headers that do not add up: an
     * entry size that is not the standard one, or more of them than the file holds. Android's linker reads e_phnum
     * entries of the standard size whatever e_phentsize says (bionic's ElfReader::ReadProgramHeaders), and so does this
     * one; the count is cut to what the file holds, and only no header at all stops the load.
     */
    size_t phent = sizeof(ElfW(Phdr)), phnum = eh->e_phnum;
    if (eh->e_phoff >= size || size - eh->e_phoff < sizeof(ElfW(Phdr)) || !phnum) phnum = 0;
    else if (phnum > (size - eh->e_phoff - sizeof(ElfW(Phdr))) / phent + 1) phnum = (size - eh->e_phoff - sizeof(ElfW(Phdr))) / phent + 1;
    if (!phnum) {
        mg_err("ld: %s: program headers outside the file (phoff %u, phentsize %u, phnum %u, file %u bytes)", name, (unsigned)eh->e_phoff,
               (unsigned)eh->e_phentsize, (unsigned)eh->e_phnum, (unsigned)size);
        return NULL;
    }
    if (phent != eh->e_phentsize || phnum != eh->e_phnum)
        mg_warn("ld: %s: odd program headers (phoff %u, phentsize %u, phnum %u, file %u bytes): %u of %u bytes each read", name,
                (unsigned)eh->e_phoff, (unsigned)eh->e_phentsize, (unsigned)eh->e_phnum, (unsigned)size, (unsigned)phnum, (unsigned)phent);
    ph = (ElfW(Phdr) *)mg_alloc(sizeof(ElfW(Phdr)) * phnum);
    for (i = 0; i < (int)phnum; i++) {
        if (!src_read(src, eh->e_phoff + (size_t)i * phent, &ph[i], sizeof(ElfW(Phdr)))) {
            mg_err("ld: %s: its program headers cannot be read", name);
            free(ph);
            return NULL;
        }
    }
    for (i = 0; i < (int)phnum; i++) {
        mg_addr lo, hi;
        /* (An image's addresses within 2 GB of its start: a 32-bit process has no more, and no library is larger.) */
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_offset > size || ph[i].p_filesz > size - ph[i].p_offset || ph[i].p_filesz > ph[i].p_memsz ||
            ph[i].p_vaddr > 0x7FFFFFFFu || ph[i].p_memsz > 0x7FFFFFFFu - ph[i].p_vaddr) {
            mg_err("ld: %s: a segment lies outside the file", name);
            free(ph);
            return NULL;
        }
        lo = MG_ALIGN_DOWN(ph[i].p_vaddr, MG_PAGE);
        hi = MG_ALIGN_UP(ph[i].p_vaddr + ph[i].p_memsz, MG_PAGE);
        if (lo < vmin) vmin = lo;
        if (hi > vmax) vmax = hi;
    }
    if (vmax <= vmin) {
        mg_err("ld: %s: nothing to load", name);
        free(ph);
        return NULL;
    }

    lib = (mg_lib *)mg_alloc(sizeof(*lib));
    lib->name = mg_strdup(name);
    lib->vmin = vmin;
    lib->vmax = vmax;
    lib->phnum = (int)phnum;
    lib->phdr = ph;
    t_map_steps[0] = mg_time_monotonic_ns();
    read_code_sections(lib, src, eh);
    t_map_steps[1] = mg_time_monotonic_ns();

    /*
     * One reservation: [island] image [island]. A Thumb branch reaches 16 MB,
     * so a library whose image is larger than that gets an island on both
     * sides, and each patched instruction uses the nearer one.
     */
    isl = island_estimate(src, ph, (int)phnum);
    t_map_steps[2] = mg_time_monotonic_ns();
    image = MG_ALIGN_UP((size_t)(vmax - vmin), 65536);
    below = image > 14u * 1024 * 1024 ? isl : 0;
    if (g_place.active && (g_place.first || g_place.recursive)) {
        /*
         * Where the app reserved (mg_ld_load_placed): the image starts at the range's start, as bionic puts it, and the
         * upper island follows it in the range. The island below, for a large image, is a reservation of its own just
         * under the range, within a branch's reach of the image's beginning.
         */
        size_t need = MG_ALIGN_UP((size_t)(vmax - vmin), MG_PAGE) + isl;
        g_place.first = false;
        if (need > (size_t)(g_place.end - g_place.next)) {
            snprintf(g_place.failed, sizeof(g_place.failed), "\"%s\" needs %u KB and the reserved space has %u KB", name, (unsigned)(need >> 10),
                     (unsigned)((size_t)(g_place.end - g_place.next) >> 10));
            if (!g_place.hint) goto bad;
        } else {
            u8 *at = g_place.next;
            image = MG_ALIGN_UP((size_t)(vmax - vmin), MG_PAGE);
            lib->placed = true;
            lib->map = at;
            lib->map_size = image + isl;
            lib->base = at - vmin;
            lib->island[1] = at + image;
            lib->island_size[1] = isl;
            if (below) {
                /*
                 * Below the range, as near as it can be had. When nothing near is free (the app's reservation lies against
                 * another mapping), there is none: what the patcher adds then all goes above the image, and a patch in the
                 * image's first 16 MB that cannot reach it fails, with a line in the log (mg_island_alloc).
                 */
                u8 *want = (u8 *)MG_ALIGN_DOWN((mg_addr)at - below, (mg_addr)65536);
                int k;
                for (k = 0; k < 64 && !lib->island[0]; k++) lib->island[0] = (u8 *)mg_mem_reserve_at(want - (size_t)k * 65536, below);
                if (lib->island[0]) lib->island_size[0] = below;
                else mg_warn("ld: %s: no room below the reserved space for the code the patcher adds; it goes above the image", name);
            }
            /* The range is the app's (an anonymous mapping, all of it committed); the image's pages are made writable to fill. */
            g_place.next = (u8 *)MG_ALIGN_UP((mg_addr)(at + image + isl), (mg_addr)MG_PAGE);
        }
    }
    if (!lib->placed) {
        lib->map_size = below + image + isl;
        /*
         * Its code shared with a copy of it in another scope, or filled as it is touched (mg_ld_text.c): its addresses in
         * parts round the span its text holds -- the other copy's text's views, or a reservation of its own that the patch
         * is made in, to be swapped for the views of a text of its own. Elsewhere one reservation, as before.
         */
        if (mg_ld_text_span(lib)) {
            text = mg_ld_text_find(lib, src, lib->map_size, below, isl);
            if (text || mg_ld_text_wanted(lib, src)) lib->map = mg_ld_text_reserve(lib, text, lib->map_size, below);
            if (!lib->map) text = NULL;
        }
        /* (At the top of what is free on a 32-bit host: an image lasts, and the next process's copy goes where one that ended was, mg_libc_mem.c.) */
        if (!lib->map) lib->map = (u8 *)mg_mem_reserve_lasting(lib->map_size);
        /* (No room: one of the reserves of addresses given back for it, and once more there, mg_host.h.) */
        if (!lib->map && mg_host_reserve_held(NULL)) {
            char why[160];
            snprintf(why, sizeof(why), "%s, whose image found no room", name);
            if (mg_host_reserve_free_for(lib->map_size, why)) lib->map = (u8 *)mg_mem_reserve_lasting(lib->map_size);
        }
        if (!lib->map) {
            u32 free_mb = 0, largest = 0, reserved = 0, committed = 0, stretch[4] = { 0, 0, 0, 0 };
            mg_err("ld: %s: no address space for %u MB", name, (unsigned)(lib->map_size >> 20));
            if (mg_host_address_space(&free_mb, &largest, &reserved, &committed))
                mg_err("ld:   the process has %u MB free (the largest stretch %u MB), %u MB reserved, %u MB committed, %u MB of it views",
                       (unsigned)free_mb, (unsigned)largest, (unsigned)reserved, (unsigned)committed, (unsigned)(mg_views_kb() >> 10));
            if (mg_host_free_stretches(stretch, 4))
                mg_err("ld:   the largest free stretches: %u, %u, %u and %u MB", (unsigned)stretch[0], (unsigned)stretch[1],
                       (unsigned)stretch[2], (unsigned)stretch[3]);
            /* (And what lies between them: the map, at most twice a minute.) */
            {
                char why[120];
                snprintf(why, sizeof(why), "no room for %s, %u MB", name, (unsigned)(lib->map_size >> 20));
                mg_host_address_map(why, false);
            }
            goto bad;
        }
        lib->base = lib->map + below - vmin;
        if (below) {
            lib->island[0] = lib->map;
            lib->island_size[0] = below;
        }
        lib->island[1] = lib->map + below + image;
        lib->island_size[1] = isl;
    }

    t_map_steps[3] = mg_time_monotonic_ns();
    for (i = 0; i < lib->phnum; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        mg_addr lo, hi;
        if (p->p_type == PT_DYNAMIC) lib->dyn = (const ElfW(Dyn) *)(lib->base + p->p_vaddr);
        if (MG_ARCH_ARM32 && p->p_type == PT_ARM_EXIDX) {
            lib->exidx = lib->base + p->p_vaddr;
            lib->exidx_count = (int)(p->p_memsz / 8);
        }
        if (p->p_type != PT_LOAD) continue;
        lo = MG_ALIGN_DOWN(p->p_vaddr, MG_PAGE);
        hi = MG_ALIGN_UP(p->p_vaddr + p->p_memsz, MG_PAGE);
        if (text) {
            /* A copy of another's text: only what lies outside it is its own to commit and read (mg_ld_text_fill_own the rest). */
            mg_addr own[2][2];
            int n = 0, k;
            mg_ld_text_own_parts(lib, lo, hi, own, &n);
            for (k = 0; k < n; k++) {
                mg_addr a = own[k][0], b = own[k][1], from = a > p->p_vaddr ? a : p->p_vaddr, to = p->p_vaddr + p->p_filesz;
                if (!mg_mem_commit(lib->base + a, b - a, MG_PROT_RW)) {
                    mg_err("ld: %s: out of memory mapping a %u KB segment", name, (unsigned)((b - a) >> 10));
                    goto bad;
                }
                if (to > b) to = b;
                if (to > from && !src_read(src, p->p_offset + (from - p->p_vaddr), lib->base + from, to - from)) {
                    mg_err("ld: %s: a %u KB segment cannot be read", name, (unsigned)(p->p_filesz >> 10));
                    goto bad;
                }
                committed += b - a;
            }
            continue;
        }
        if (!mg_mem_commit(lib->base + lo, hi - lo, MG_PROT_RW) || (lib->placed && !mg_mem_protect(lib->base + lo, hi - lo, MG_PROT_RW))) {
            mg_err("ld: %s: out of memory mapping a %u KB segment", name, (unsigned)((hi - lo) >> 10));
            goto bad;
        }
        if (!src_read(src, p->p_offset, lib->base + p->p_vaddr, p->p_filesz)) {
            mg_err("ld: %s: a %u KB segment cannot be read", name, (unsigned)(p->p_filesz >> 10));
            goto bad;
        }
        committed += hi - lo;
    }
    if (text && !mg_ld_text_fill_own(lib, src)) goto bad;
    t_map_steps[4] = mg_time_monotonic_ns();
    lib->go = go_note(lib);
    if (lib->dyn && !in_image(lib, (mg_addr)((const u8 *)lib->dyn - lib->base), 8)) lib->dyn = NULL;
    if (!parse_dynamic(lib)) goto bad;
    if (text) {
        /* Patched already: its text is the first copy's, its islands and traps as that copy's patch made them. */
        mg_ld_text_clone(lib);
        committed += mg_ld_text_span_committed(lib);
    } else if (lib->parts && lib->thi) {
        /* The first copy: patched here, in the reservation of its span; the patch recorded and the span swapped for a text's views. */
        if (!mg_ld_text_make(lib, src, lib->map_size, below, isl)) goto bad;
        if (lib->text) committed = committed - segment_pages_in(lib, lib->tlo, lib->thi) + mg_ld_text_span_committed(lib);
    }
    t_map_steps[5] = mg_time_monotonic_ns();
    /* (A placed image is in the app's own mapping, a reservation of no access to it, which mg_mmap_usage does not count.) */
    lib->committed = committed;
    mg_lock_acquire(&g_lock);
    g_image_bytes += committed;
    mg_lock_release(&g_lock);
    return lib;
bad:
    /* (A placed image's range is the app's: only what the loader reserved itself is given back.) */
    if (lib->placed) {
        if (lib->island[0]) mg_mem_release(lib->island[0], lib->island_size[0]);
        mg_mem_protect(lib->map, lib->map_size, MG_PROT_NONE);
    } else if (lib->parts) {
        mg_ld_text_release(lib);
    } else if (lib->map) {
        mg_mem_release(lib->map, lib->map_size);
    }
    free(lib->phdr);
    free(lib->name);
    free(lib->data);
    free(lib->packed);
    free(lib);
    return NULL;
}

/* Patch what cannot run as it is, then give every segment its final protection. Nothing is written to the text after this. */
/*
 * Patch the executable text (ARM to Thumb, the PLT, thread-pointer reads) and make each segment its final protection:
 * text read-execute, the rest read-only or read-write. After this the text runs; the IFUNC resolvers of relocate's second
 * pass need it. The RELRO is not yet sealed and the islands are not yet executable (seal_protect does those last, once the
 * resolvers have written the GOT). The library is not marked sealed here: the second pass may still add island stubs.
 */
static bool seal_text(mg_lib *lib)
{
    int i;
    for (i = 0; i < lib->phnum && !lib->patched; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        if (p->p_type == PT_LOAD && (p->p_flags & PF_X)) mg_patch_segment(lib, lib->base + p->p_vaddr, p->p_filesz);
    }
    for (i = 0; i < lib->phnum; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        mg_addr lo, hi;
        int prot;
        if (p->p_type != PT_LOAD) continue;
        lo = MG_ALIGN_DOWN(p->p_vaddr, MG_PAGE);
        hi = MG_ALIGN_UP(p->p_vaddr + p->p_memsz, MG_PAGE);
        /* (What its text holds has its access from the text: mg_ld_text.c. Only what follows the span is the copy's own here.) */
        if (lib->text && lo < lib->thi) lo = lib->thi;
        if (lo >= hi) continue;
        if ((p->p_flags & PF_X) && (p->p_flags & PF_W))
            mg_warn("ld: %s: a segment is both writable and executable; it becomes executable only, and code that rewrites itself will fault", lib->name);
        prot = (p->p_flags & PF_X) ? MG_PROT_RX : (p->p_flags & PF_W) ? MG_PROT_RW : MG_PROT_R;
        if (prot != MG_PROT_RW && !mg_mem_protect(lib->base + lo, hi - lo, prot)) {
            mg_err("ld: %s: cannot make a segment %s -- is the codeGeneration capability granted?", lib->name, prot == MG_PROT_RX ? "executable" : "read-only");
            return false;
        }
        if (prot == MG_PROT_RX) mg_icache_flush(lib->base + lo, hi - lo);
    }
    return true;
}

/* Seal the RELRO read-only and make the islands executable: the last step, once every relocation (the IFUNC ones included) is done. */
static bool seal_protect(mg_lib *lib)
{
    int i, k;
    lib->sealed = true;
    for (i = 0; i < lib->phnum; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        if (p->p_type == PT_GNU_RELRO) {
            /* Whole pages inside the range only: the last one is shared with data that stays writable. */
            mg_addr lo = MG_ALIGN_UP((mg_addr)p->p_vaddr, (mg_addr)MG_PAGE), hi = MG_ALIGN_DOWN((mg_addr)(p->p_vaddr + p->p_memsz), (mg_addr)MG_PAGE);
            if (hi > lo && in_image(lib, lo, hi - lo)) mg_mem_protect(lib->base + lo, hi - lo, MG_PROT_R);
        }
    }
    for (k = 0; k < 2; k++) {   /* the patch islands */
        if (!lib->island_committed[k]) continue;
        if (!mg_mem_protect(lib->island[k], lib->island_committed[k], MG_PROT_RX)) {
            mg_err("ld: %s: cannot make the island executable", lib->name);
            return false;
        }
        mg_icache_flush(lib->island[k], lib->island_committed[k]);
    }
    return true;
}

static void build_scope(mg_lib *lib)
{
    /* Breadth-first over DT_NEEDED, each library once. */
    int cap = 16, head = 0, i, k;
    lib->scope = (mg_lib **)mg_alloc(sizeof(mg_lib *) * cap);
    lib->scope[0] = lib;
    lib->nscope = 1;
    while (head < lib->nscope) {
        mg_lib *l = lib->scope[head++];
        for (i = 0; i < l->nneeded; i++) {
            mg_lib *n = l->needed[i];
            bool seen = false;
            if (!n) continue;
            for (k = 0; k < lib->nscope; k++)
                if (lib->scope[k] == n) seen = true;
            if (seen) continue;
            if (lib->nscope == cap) {
                cap *= 2;
                lib->scope = (mg_lib **)mg_realloc(lib->scope, sizeof(mg_lib *) * cap);
            }
            lib->scope[lib->nscope++] = n;
        }
    }
}

static void count_functions(mg_lib *lib)
{
    u32 i;
    for (i = 1; i < lib->nsyms; i++) {
        const ElfW(Sym) *s = &lib->symtab[i];
        if (s->st_shndx == SHN_UNDEF || ELF_ST_TYPE(s->st_info) != STT_FUNC) continue;
        if (!MG_ARCH_ARM32) continue;
        if (s->st_value & 1) lib->stats.thumb_functions++;
        else lib->stats.arm_functions++;
    }
}

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static mg_lib *find_lib(const char *name, bool runtime)
{
    mg_lib *l;
    name = base_name(name);
    mg_lock_acquire(&g_lock);
    for (l = g_libs; l; l = l->next)
        if (l->runtime == runtime && l->service_scope == (runtime ? 0 : g_service_scope) && (!strcmp(l->name, name) || (l->soname && !strcmp(l->soname, name)))) break;
    mg_lock_release(&g_lock);
    return l;
}

mg_lib *mg_ld_find_lib(const char *name) { return find_lib(name, false); }
mg_lib *mg_ld_find_runtime_lib(const char *name) { return find_lib(name, true); }
bool mg_ld_lib_is_runtime(const mg_lib *lib) { return lib && lib->runtime; }

/* `host_path`: the library is that file (an app's own, loaded by its path); otherwise it is looked for by name where its kind is kept. */
static mg_lib *load_lib_as(const char *name, bool runtime, const char *host_path);
static mg_lib *system_libc(void);

static mg_lib *load_lib(const char *name, bool runtime, const char *host_path)
{
    if (mg_bionic_is_system_lib(base_name(name))) return NULL;
    /* (The system's libc.so first, once the runtime's folders are known: every import of the C library is bound to it.) */
    system_libc();
    return load_lib_as(name, runtime, host_path);
}

/* A library loaded, whatever its name: load_lib's, and the system's libc.so's (system_libc). */
/*
 * A load of half a second or more, said step by step (the loader's lock waited for, the file found, mapped, what it needs,
 * relocated and patched, sealed): Google Play services' libraries took 1.4 to 5.4 s each to load in Play Store's process on
 * the BlackBerry Leap, a 72 KB one among them, on the way to Play Store's first request.
 */
static void say_slow_steps(const char *name, const u64 *t, int n)
{
    static const char *const k[] = { "the loader's lock", "the file found", "mapped", "what it needs", "relocated and patched", "sealed" };
    char line[400];
    size_t at = 0;
    int i;
    if (t[n - 1] - t[0] < 500000000ull) return;
    for (i = 1; i < n && at < sizeof(line); i++)
        at += (size_t)snprintf(line + at, sizeof(line) - at, "%s%s %u", i > 1 ? ", " : "", k[i - 1], (unsigned)((t[i] - t[i - 1]) / 1000000u));
    mg_info("ld: %s: %u ms to load before its constructors: %s (ms); mapping: code sections read %u, island sizing %u, reserved %u, segments %u, its text made %u",
            name, (unsigned)((t[n - 1] - t[0]) / 1000000u), line, (unsigned)((t_map_steps[1] - t_map_steps[0]) / 1000000u),
            (unsigned)((t_map_steps[2] - t_map_steps[1]) / 1000000u), (unsigned)((t_map_steps[3] - t_map_steps[2]) / 1000000u),
            (unsigned)((t_map_steps[4] - t_map_steps[3]) / 1000000u),
            (unsigned)((t_map_steps[5] - t_map_steps[4]) / 1000000u));
}

static mg_lib *load_lib_as(const char *name, bool runtime, const char *host_path)
{
    mg_lib *lib;
    lib_source src;
    bool owned = false, found;
    int i;
    u64 steps[7];
    name = base_name(name);
    steps[0] = mg_time_monotonic_ns();
    load_lock();
    steps[1] = mg_time_monotonic_ns();
    lib = find_lib(name, runtime);
    if (lib) {
        load_unlock();
        return lib;
    }
    if (host_path) {
        memset(&src, 0, sizeof(src));
        found = open_lib_file(&src, mg_strdup(host_path));
        if (found && g_load_guest) src.guest = mg_strdup(g_load_guest);
    } else {
        found = read_lib_file(name, runtime, &src, &owned);
    }
    if (!found) {
        if (host_path) mg_err("ld: %s cannot be read", host_path);
        else mg_err("ld: %s: not found in %s, or it cannot be read", name, runtime ? "the Android root's libraries" : "the APK");
        load_unlock();
        return NULL;
    }
    steps[2] = mg_time_monotonic_ns();
    lib = map_library(name, &src);
    steps[3] = mg_time_monotonic_ns();
    if (owned) free((void *)src.file);
    close_lib_source(&src);
    /* (An app's file by the path the app knows it by: dladdr, dl_iterate_phdr and maps name it so -- mg_ld_lib_path.) */
    if (lib && !runtime && src.guest) {
        lib->android_path = src.guest;
        src.guest = NULL;
    }
    free(src.guest);
    if (!lib) {
        load_unlock();
        return NULL;
    }
    lib->runtime = runtime;
    lib->service_scope = runtime ? 0 : g_service_scope;
    /* Listed before its dependencies load, so a cycle finds it instead of loading it again. */
    mg_lock_acquire(&g_lock);
    if (g_libs_tail) g_libs_tail->next = lib;
    else g_libs = lib;
    g_libs_tail = lib;
    mg_lock_release(&g_lock);
    if (!g_load_root) g_load_root = lib;

    for (i = 0; i < lib->nneeded; i++) {
        if (mg_bionic_is_system_lib(lib->needed_names[i])) continue;
        /* Where this one came from, and nowhere else: an app's library is never handed one of the runtime's, nor the other way round. */
        lib->needed[i] = load_lib(lib->needed_names[i], runtime, NULL);
        if (!lib->needed[i]) mg_warn("ld: %s needs %s, which did not load", lib->name, lib->needed_names[i]);
    }
    steps[4] = mg_time_monotonic_ns();
    build_scope(lib);
    for (i = 0; i < lib->phnum; i++) {
        if (lib->phdr[i].p_type == PT_TLS) {
            lib->has_tls = true;
            lib->tls_filesz = lib->phdr[i].p_filesz;
            lib->tls_memsz = lib->phdr[i].p_memsz;
            lib->tls_align = lib->phdr[i].p_align ? lib->phdr[i].p_align : 1;
            lib->tls_image = lib->base + lib->phdr[i].p_vaddr;
            if (!mg_tls_register(lib)) mg_err("ld: %s: no room for %u bytes of thread-local data", lib->name, (unsigned)lib->tls_memsz);
        }
    }
    /* (For the tests: listed, and so in maps, and not linked yet -- mg_ld_wait_linked's case.) */
    if (g_linking_hook) g_linking_hook(lib, g_linking_user);
    /*
     * Relocate, patch, relocate again: the IFUNC resolvers (relocate's second pass) run on text that seal_text has just
     * made executable, which a device enforcing W^X needs (see relocate). seal_protect is last, once the resolvers have
     * written the GOT.
     */
    bool second_pass = true;
    if (!relocate(lib, 1, &second_pass)) mg_err("ld: %s: relocation failed; the library may not work", lib->name);
#ifdef MG_WP81
    const u64 after_reloc = mg_time_monotonic_ns();
#endif
    if (!seal_text(lib)) {
        if (g_load_root == lib) g_load_root = NULL;
        load_unlock();
        return NULL;
    }
    /* Most Phone libraries have no deferred resolvers. Avoid walking
       their packed relocations, imports and PLT for a second time. */
#ifndef MG_WP81
    second_pass = true;
#endif
    if (second_pass && !relocate(lib, 2, NULL)) mg_err("ld: %s: an IFUNC relocation failed; the library may not work", lib->name);
    steps[5] = mg_time_monotonic_ns();
#ifdef MG_WP81
    if (steps[5] - steps[4] >= 100000000ull)
        mg_info("ld: %s: relocations %u ms, text patching and sealing including resolvers %u ms, resolver pass %d",
                lib->name, (unsigned)((after_reloc - steps[4]) / 1000000), (unsigned)((steps[5] - after_reloc) / 1000000), second_pass);
#endif
    if (g_load_root == lib) g_load_root = NULL;
    lib->relocated = true;
    mg_tls_ready(lib);
    count_functions(lib);
    if (!seal_protect(lib)) {
        load_unlock();
        return NULL;
    }
    steps[6] = mg_time_monotonic_ns();
    say_slow_steps(lib->name, steps, 7);
    note_code_range(lib->map, lib->map_size);
    if (lib->placed && lib->island[0]) note_code_range(lib->island[0], lib->island_size[0]);
    /* (In the linker's list once linked and before its constructors run, as bionic adds it.) */
    mg_ld_debug_add(lib);
    if (g_verbosity >= 1) {
        mg_info("ld: %s at %p (%u KB), %u Thumb / %u ARM functions, %u thread-pointer reads and %u PLT entries rewritten%s",
                lib->name, (void *)(lib->base + lib->vmin), (unsigned)((lib->vmax - lib->vmin) >> 10), lib->stats.thumb_functions, lib->stats.arm_functions,
                lib->stats.tp_reads, lib->stats.plt_entries, lib->stats.unresolved ? ", with unresolved imports" : "");
        if (lib->stats.unresolved) {
            /* Which, by name: the first ones, as many as the line has room for (DANA's libjabe.so had one, and said only "1"). */
            char names[320];
            names_line(lib->unresolved, lib->stats.unresolved, names, sizeof(names));
            mg_warn("ld: %s: %u imports are not provided: %s", lib->name, lib->stats.unresolved, names);
        }
        if (lib->stats.weak_absent) {
            char names[320];
            names_line(lib->weak_absent, lib->stats.weak_absent, names, sizeof(names));
            mg_info("ld: %s: %u weak imports nobody provides, 0 as on a phone without them: %s", lib->name, lib->stats.weak_absent, names);
        }
#if MG_ARCH_ARM32
        if (lib->stats.tp_reads_failed) mg_err("ld: %s: %u thread-pointer reads are out of an island's reach", lib->name, lib->stats.tp_reads_failed);
        if (lib->stats.tp_trapped)
            mg_warn("ld: %s: %u thread-pointer reads out of every island's reach made traps the fault handler answers (each read a fault)",
                    lib->name, lib->stats.tp_trapped);
        /* (arm/mg_patch.c: a library of Go's, whose calls are made on its goroutines' small stacks.) */
        if (lib->stats.svc_led_out)
            mg_info("ld: %s: %u of its %u system calls by number led out to the core, made on a stack of the thread's for them", lib->name,
                    lib->stats.svc_led_out, lib->stats.svc_sites);
        if (lib->stats.far_sites)
            mg_info("ld: %s: %u thread-pointer reads and system calls with no island in a branch's reach jump to theirs by its address",
                    lib->name, lib->stats.far_sites);
#elif MG_ARCH_X86_64 || MG_ARCH_X86
        /* (x86/mg_patch_x86.c: libcrypto's 16 were all data among its code -- ChaCha's "expand 32-byte k", AES's tables.) */
        if (lib->stats.tp_reads_failed)
            mg_warn("ld: %s: %u reads of the thread pointer's segment at other places than bionic's two slots are left as they are "
                    "(data among the code reads as such, too)", lib->name, lib->stats.tp_reads_failed);
#else
        if (lib->stats.tp_reads_failed) mg_err("ld: %s: %u accesses of the thread pointer are left as they are", lib->name, lib->stats.tp_reads_failed);
        if (lib->stats.tp_native)
            mg_info("ld: %s: %u accesses of TPIDR_EL0 left as Android has them: the register holds the guest's thread pointer here", lib->name,
                    lib->stats.tp_native);
#endif
    }
    load_unlock();
    return lib;
}

/* ---------------------------------------------------------------- the system's libc.so */

/*
 * The system's libc.so: a library of its own in the Android root's lib (tools/libc-so.py), each of Android 9's exports a
 * stub that jumps through its GOT entry for __megler_<name> to the core's function, as Android's libc.so is a file mapped
 * from itself, named so in maps, in dl_iterate_phdr and in the linker's list, its functions where an app's GOT points.
 *
 * Loaded once, as the runtime's, from the first runtime folder that has it as an ELF (the Android root's lib; the tests'
 * system folder), the first time a library loads after one is known; /system/lib/libc.so (lib64 on the 64-bit ABIs) is
 * that file. Its imports __megler_* are bound to the core's functions (resolve), and one the core has not to a stub that
 * says so when it is called, under the function's own name. An import of a function of the C library that the core has
 * is bound to libc.so's export from then on (system_function): the app's GOT entry points into libc.so, whose stub goes on
 * to the core. The rest is as it was: data objects (environ, __sF...) are the core's, and a function the core has not is
 * an import nothing provides, said as before. The flag libc-direct binds every import to the core's function, as before.
 */
static mg_lib *g_libc, *g_linker, *g_art;
static char *g_art_file;               /* libart.so's file, whose .symtab the core reads (file_symbols) */
void mg_jni_runtime_tables(void *env_table, void *vm_table);
static volatile i32 g_libc_state;      /* 0 not tried, 1 being loaded, 2 done (g_libc NULL: none, or the flag) */

/* A file that begins as an ELF does. */
static bool is_elf_file(const char *path)
{
    int err = 0;
    mg_file *f = mg_file_open(path, MG_O_READ, &err);
    u8 magic[4] = { 0, 0, 0, 0 };
    bool elf;
    if (!f) return false;
    elf = mg_file_read(f, magic, 4, &err) == 4 && magic[0] == 0x7f && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F';
    mg_file_close(f);
    return elf;
}

/*
 * The values of the `n` symbols `names` in the .symtab of the ELF file `file` (a library of Megler's own, read again from
 * its file: libart.so), as addresses in `lib`'s image, in `out` (0 for one it has not). For the library's own symbols the
 * core uses and no app is to find among its exports (the JNI tables, the runtime's open of a DEX file). One read of the file.
 */
static void file_symbols(const mg_lib *lib, const char *file, const char *const *names, mg_addr *out, u32 n)
{
    size_t size = 0, i, k;
    u8 *f = mg_file_read_all(file, &size);
    const ElfW(Ehdr) *eh = (const ElfW(Ehdr) *)f;
    u32 j;
    for (j = 0; j < n; j++) out[j] = 0;
    if (!f || size < sizeof(*eh) || eh->e_shoff + (u64)eh->e_shnum * sizeof(ElfW(Shdr)) > size) {
        free(f);
        return;
    }
    for (i = 0; i < eh->e_shnum; i++) {
        const ElfW(Shdr) *sh = (const ElfW(Shdr) *)(f + eh->e_shoff) + i, *strs;
        if (sh->sh_type != SHT_SYMTAB || sh->sh_link >= eh->e_shnum || sh->sh_offset + sh->sh_size > size) continue;
        strs = (const ElfW(Shdr) *)(f + eh->e_shoff) + sh->sh_link;
        for (k = 1; k < sh->sh_size / sizeof(ElfW(Sym)); k++) {
            const ElfW(Sym) *s = (const ElfW(Sym) *)(f + sh->sh_offset) + k;
            if (s->st_shndx == SHN_UNDEF || strs->sh_offset + s->st_name >= size) continue;
            for (j = 0; j < n; j++)
                if (!out[j] && !strcmp((const char *)f + strs->sh_offset + s->st_name, names[j])) out[j] = (mg_addr)lib->base + (mg_addr)s->st_value;
        }
    }
    free(f);
}

/* A library of Megler's own beside libc.so in its folder, mounted at `guest` and loaded as the runtime's; its file in *file. */
static mg_lib *beside_libc(const char *libc_path, const char *name, const char *guest, char **file)
{
    const char *slash = strrchr(libc_path, '/');
    char *path;
    mg_lib *lib = NULL;
    if (!slash) return NULL;
    path = mg_sprintf("%.*s/%s", (int)(slash - libc_path), libc_path, name);
    if (is_elf_file(path)) {
        mg_fs_mount_host_file(guest, path);
        lib = load_lib_as(name, true, NULL);
        if (lib) mg_info("ld: %s, the system's, at %p (%s)", name, (void *)lib->base, guest);
        else mg_warn("ld: %s did not load: it is in no line of maps", path);
    }
    if (lib && file) *file = path;
    else free(path);
    return lib;
}

bool mg_ld_runtime_libs_loaded(void) { return g_libc_state == 2; }

void *mg_ld_art_symbol(const char *name)
{
    mg_addr a = 0;
    if (g_libc_state == 2 && g_art && g_art_file) file_symbols(g_art, g_art_file, &name, &a, 1);
    return (void *)a;
}

static mg_lib *system_libc(void)
{
    char *path = NULL;
    int i;
    if (g_libc_state == 2 || !g_nruntime_dirs) return g_libc;
    /* (Being loaded, by this thread -- its own load -- or another: the core's functions meanwhile.) */
    if (mg_atomic_cas(&g_libc_state, 0, 1) != 0) return NULL;
    if (mg_flag("libc-direct")) {
        mg_info("ld: the flag libc-direct: imports of the C library are bound to the core's functions, not to libc.so's");
    } else {
        for (i = 0; i < g_nruntime_dirs && !path; i++) {
            path = mg_sprintf("%s/libc.so", g_runtime_dirs[i]);
            if (!is_elf_file(path)) {
                free(path);
                path = NULL;
            }
        }
    }
    if (path) {
        u32 funcs = 0, missing = 0, k;
        char *guest = mg_fs_lib_path("libc.so", true);
        mg_fs_mount_host_file(guest, path);
        g_libc = load_lib_as("libc.so", true, NULL);
        for (k = 1; g_libc && k < g_libc->nsyms; k++) {
            const ElfW(Sym) *s = &g_libc->symtab[k];
            if (s->st_shndx == SHN_UNDEF || ELF_ST_TYPE(s->st_info) != STT_FUNC || !sym_exported(s)) continue;
            funcs++;
            if (!mg_bionic_find(g_libc->strtab + s->st_name)) missing++;
        }
        if (g_libc)
            mg_info("ld: libc.so, the system's, at %p (%s): %u functions, %u of them not the core's (each says so when called); "
                    "imports of the C library are bound to it", (void *)g_libc->base, guest, (unsigned)funcs, (unsigned)missing);
        else
            mg_err("ld: %s did not load: imports of the C library are bound to the core's functions", path);
        free(guest);
        /*
         * And the linker beside it (tools/build-libc.sh, `linker`): Android's /system/bin/linker (linker64) is a file mapped
         * from itself, there in maps, whose .symtab names its own functions (do_dlopen, dlsym_impl, its __openat, read and
         * __mmap2), each of which goes on to the core here (tools/libc-so.py's linker mode). Protection code reads the file
         * by its line in maps and hooks those functions: AppGuard (Ark ReCode's) opened a file by the empty name it took from
         * maps for want of the line, and went on with no file.
         */
        if (g_libc) {
            g_linker = beside_libc(path, "linker", MG_GUEST_LP64 ? "/system/bin/linker64" : "/system/bin/linker", NULL);
            /*
             * And libart.so (tools/build-libc.sh, `libart.so`): the runtime's library, mapped where maps says, its JNI functions'
             * stubs and tables, ART's entry points (art::DexFileLoader::OpenCommon...) and Runtime::instance_. AppGuard looks up
             * those among its dynamic symbols in the file's mapping and aborts where one is missing. The JNI tables move to it
             * (jni/mg_jni.c, mg_jni_runtime_tables), the runtime opens the app's DEX files through it (dvm/mg_dvm_artdex.c).
             */
            /* (Not with the flag art: Android's own libart.so is the runtime then, artvm/mg_artvm.c.) */
            if (!mg_artvm_flagged()) {
                char *art_guest = mg_fs_lib_path("libart.so", true);
                g_art = beside_libc(path, "libart.so", art_guest, &g_art_file);
                free(art_guest);
                if (g_art && g_art_file) {
                    static const char *const tables[] = { "megler_art_env_table", "megler_art_vm_table" };
                    mg_addr at[2];
                    file_symbols(g_art, g_art_file, tables, at, 2);
                    if (at[0] && at[1]) mg_jni_runtime_tables((void *)at[0], (void *)at[1]);
                    mg_info("ld: libart.so, the runtime's, at %p: the JNI functions' tables and stubs, ART's entry points", (void *)g_art->base);
                }
            }
        }
        free(path);
    }
    mg_atomic_xchg(&g_libc_state, 2);
    return g_libc;
}

mg_lib *mg_ld_system_libc(void) { return system_libc(); }
/* (By what it is, not by g_libc, which is set once its load is over: the linker's list takes it in while it loads.) */
bool mg_ld_is_system_libc(const mg_lib *lib) { return lib && lib->runtime && !strcmp(lib->name, "libc.so"); }
bool mg_ld_is_system_linker(const mg_lib *lib) { return lib && lib->runtime && !strcmp(lib->name, "linker"); }
bool mg_ld_is_megler_runtime_lib(const mg_lib *lib)
{
    return lib && lib->runtime && (!strcmp(lib->name, "libc.so") || !strcmp(lib->name, "linker") || !strcmp(lib->name, "libart.so") ||
                                   !strcmp(lib->name, "libandroidfw.so"));
}
void *mg_ld_linker_function(const char *name)
{
    mg_lib *linker = g_libc_state == 2 ? g_linker : NULL;
    const ElfW(Sym) *s = linker ? lib_lookup(linker, name, gnu_hash(name), sysv_hash(name)) : NULL;
    return s && s->st_shndx != SHN_UNDEF && ELF_ST_TYPE(s->st_info) == STT_FUNC ? (void *)sym_address(linker, s) : NULL;
}

/*
 * What an import of a system function `name` is bound to, and what dlsym answers for one: libc.so's export where it is
 * loaded and exports the function and the core has it; else the core's own (EGL's and OpenGL ES's through ANGLE); NULL
 * where nothing has it. `load`: libc.so loaded first where it can be (not from inside another library's relocation).
 */
static void *system_function(const char *name, bool load)
{
    void *sys = mg_bionic_find(name);
    mg_lib *libc = load ? system_libc() : g_libc_state == 2 ? g_libc : NULL;
    if (!sys) return mg_egl_resolve(name);
    if (libc) {
        const ElfW(Sym) *s = lib_lookup(libc, name, gnu_hash(name), sysv_hash(name));
        if (s && ELF_ST_TYPE(s->st_info) == STT_FUNC) return (void *)sym_address(libc, s);
    }
    return sys;
}

void *mg_ld_system_function(const char *name) { return system_function(name, true); }

/* libc.so's export `name` where the system's libc.so is loaded, else NULL; never loads it (bionic/mg_libc_io.c,
   mg_guest_open: the core's stdio opens files through libc.so's open, as bionic's fopen does). */
void *mg_ld_libc_function(const char *name)
{
    mg_lib *libc = g_libc_state == 2 ? g_libc : NULL;
    const ElfW(Sym) *s = libc ? lib_lookup(libc, name, gnu_hash(name), sysv_hash(name)) : NULL;
    return s && s->st_shndx != SHN_UNDEF && ELF_ST_TYPE(s->st_info) == STT_FUNC ? (void *)sym_address(libc, s) : NULL;
}

mg_lib *mg_ld_load(const char *name) { return load_lib(name, false, NULL); }

bool mg_ld_placed_overlap(const void *p, size_t size, u8 **lo, u8 **hi)
{
    const u8 *a = (const u8 *)p, *b = a + size;
    mg_lib *l;
    bool found = false;
    mg_lock_acquire(&g_lock);
    for (l = g_libs; l && !found; l = l->next) {
        if (!l->placed || b <= l->map || a >= l->map + l->map_size) continue;
        *lo = a > l->map ? (u8 *)a : l->map;
        *hi = b < l->map + l->map_size ? (u8 *)b : l->map + l->map_size;
        found = true;
    }
    mg_lock_release(&g_lock);
    return found;
}

mg_lib *mg_ld_load_placed(const char *name, void *at, size_t size, bool hint, bool recursive, char *why, size_t why_size)
{
    mg_lib *lib;
    why[0] = 0;
    load_lock();
    if (g_place.active) {
        /* (A constructor's own android_dlopen_ext inside one: loaded where it goes.) */
        load_unlock();
        return mg_ld_load(name);
    }
    g_place.active = true;
    g_place.first = true;
    g_place.recursive = recursive;
    g_place.hint = hint;
    g_place.next = (u8 *)at;
    g_place.end = (u8 *)at + size;
    g_place.failed[0] = 0;
    lib = load_lib(name, false, NULL);
    g_place.active = false;
    if (!lib && g_place.failed[0]) snprintf(why, why_size, "dlopen failed: %s", g_place.failed);
    else if (lib && g_place.failed[0] && hint) mg_info("ld: %s: loaded elsewhere (%s)", name, g_place.failed);
    load_unlock();
    return lib;
}
mg_lib *mg_ld_load_runtime(const char *name) { return load_lib(name, true, NULL); }

mg_lib *mg_ld_load_file(const char *host_path) { return mg_ld_load_file_at(host_path, NULL); }

/*
 * `guest_path`: the file's path as the app named it (System.load, dlopen), which Android's linker keeps as the library's
 * realpath and gives back -- dladdr's dli_fname, dl_iterate_phdr's dlpi_name, the line of /proc/self/maps; the libraries
 * it needs from the same folder are named by that folder. Facebook's libdexload.so takes the folder of its own file from
 * dladdr to find the libraries it fadvises in lib-compressed; given the bare name, it found no '/' and made a string of a
 * null pointer: an access violation in strlen at every start (0.1.0.826).
 */
mg_lib *mg_ld_load_file_at(const char *host_path, const char *guest_path)
{
    const char *slash = strrchr(host_path, '/'), *back = strrchr(host_path, '\\');
    const char *name = back && (!slash || back > slash) ? back + 1 : slash ? slash + 1 : host_path;
    const char *gslash = guest_path && guest_path[0] == '/' ? strrchr(guest_path, '/') : NULL;
    const char *was = g_load_guest;
    mg_lib *lib;
    /* (Only a path whose file is this one: the same name after its last '/'.) */
    if (gslash && strcmp(gslash + 1, name)) gslash = NULL;
    load_lock();
    /* Libraries unpacked by an app's native loader need their siblings too.
     * Keep this in the app namespace; service scopes must not inherit it. */
    if (!g_service_scope && name > host_path) {
        size_t n = (size_t)(name - host_path - 1);
        char *dir = (char *)mg_alloc(n + 1), *guest_dir = NULL;
        memcpy(dir, host_path, n);
        dir[n] = 0;
        if (gslash && gslash > guest_path) {
            size_t g = (size_t)(gslash - guest_path);
            guest_dir = (char *)mg_alloc(g + 1);
            memcpy(guest_dir, guest_path, g);
            guest_dir[g] = 0;
        }
        add_search_dir(dir, guest_dir);
        free(dir);
        free(guest_dir);
    }
    g_load_guest = gslash ? guest_path : NULL;
    lib = load_lib(name, false, host_path);
    g_load_guest = was;
    load_unlock();
    return lib;
}

void mg_ld_make_global(mg_lib *lib)
{
    int i;
    if (!lib) return;
    load_lock();
    for (i = 0; i < lib->nscope; i++) {
        mg_lib *l = lib->scope[i];
        if (l->global || (i && (l->inited || l->initing))) continue;
        l->global = true;
        mg_atomic_add(&g_nglobal, 1);
    }
    load_unlock();
}

bool mg_ld_init(mg_lib *lib)
{
    /* (argv, envp and the auxiliary vector in one block, as the kernel puts them: Go's runtime looks past envp for it.) */
    char **argv = mg_bionic_initial_argv(), **envp = argv + 2;
    u32 i;
    int k;
    if (!lib || lib->inited || lib->initing) return true;
    load_lock();
    lib->initing = true;
    for (k = 0; k < lib->nneeded; k++)
        if (lib->needed[k]) mg_ld_init(lib->needed[k]);
    if (lib->init_fn) MG_GFN(void (*)(int, char **, char **), (mg_addr)lib->base + lib->init_fn)(1, argv, envp);
    for (i = 0; i < lib->init_array_count; i++) {
        mg_addr fn = lib->init_array[i];
        if (!fn || fn == (mg_addr)-1) continue;
        MG_GFN(void (*)(int, char **, char **), fn)(1, argv, envp);
    }
    lib->inited = true;
    lib->initing = false;
    load_unlock();
    return true;
}

/* ---------------------------------------------------------------- queries */

void *mg_ld_sym(mg_lib *lib, const char *name)
{
    u32 gh = gnu_hash(name), sh = sysv_hash(name);
    const ElfW(Sym) *s;
    mg_lib *l;
    if (lib) {
        s = lib_lookup(lib, name, gh, sh);
        return s ? (void *)sym_address(lib, s) : NULL;
    }
    /* dlsym(RTLD_DEFAULT) from the app's code: the app's libraries, then the system. */
    for (l = g_libs; l; l = l->next) {
        s = l->runtime || l->service_scope != g_service_scope ? NULL : lib_lookup(l, name, gh, sh);
        if (s) return (void *)sym_address(l, s);
    }
    return system_function(name, true);
}

void *mg_ld_sym_among(bool runtime, const char *name, mg_lib **found_in)
{
    u32 gh = gnu_hash(name), sh = sysv_hash(name);
    mg_lib *l;
    if (found_in) *found_in = NULL;
    for (l = g_libs; l; l = l->next) {
        const ElfW(Sym) *s = l->runtime == runtime && l->service_scope == (runtime ? 0 : g_service_scope) ? lib_lookup(l, name, gh, sh) : NULL;
        if (s && ELF_ST_TYPE(s->st_info) != STT_TLS) {
            if (found_in) *found_in = l;
            return (void *)sym_address(l, s);
        }
    }
    return NULL;
}

void *mg_ld_sym_deep(mg_lib *lib, const char *name, mg_lib **found_in)
{
    u32 gh = gnu_hash(name), sh = sysv_hash(name);
    int i;
    for (i = 0; i < lib->nscope; i++) {
        const ElfW(Sym) *s = lib_lookup(lib->scope[i], name, gh, sh);
        if (s) {
            if (found_in) *found_in = lib->scope[i];
            return (void *)sym_address(lib->scope[i], s);
        }
    }
    if (found_in) *found_in = NULL;
    return NULL;
}

/*
 * Where the libraries are, for mg_ld_is_guest_code: asked about a thread that
 * has been stopped wherever it was, possibly in the middle of loading a
 * library, so it takes no lock. Entries are only ever added (a library stays
 * for the life of the process), each written before it is counted.
 */
static struct {
    mg_addr lo, hi;
} g_code_ranges[512];
static volatile i32 g_code_range_count;

static mg_lock g_code_range_lock = MG_LOCK_NAMED("the linker's code ranges");

static void note_code_range(const u8 *map, size_t size)
{
    i32 n, i;
    mg_lock_acquire(&g_code_range_lock);
    n = g_code_range_count;
    /* (A range an unloaded library left empty is used again: its low end first, so that a reader sees none till both are in.) */
    for (i = 0; i < n && g_code_ranges[i].hi; i++) { }
    if (i < n) {
        g_code_ranges[i].lo = (mg_addr)map;
        mg_atomic_add(&g_code_range_count, 0);     /* (a full barrier) */
        g_code_ranges[i].hi = (mg_addr)map + size;
    } else if (n < (i32)MG_COUNT(g_code_ranges)) {
        g_code_ranges[n].lo = (mg_addr)map;
        g_code_ranges[n].hi = (mg_addr)map + size;
        mg_atomic_add(&g_code_range_count, 1);
    }
    mg_lock_release(&g_code_range_lock);
}

/* The range [map, map + size) holds no library's code any more (mg_ld_unload_scope): its high end first, as a reader looks. */
static void forget_code_range(const u8 *map, size_t size)
{
    i32 n, i;
    mg_lock_acquire(&g_code_range_lock);
    n = g_code_range_count;
    for (i = 0; i < n; i++)
        if (g_code_ranges[i].lo == (mg_addr)map && g_code_ranges[i].hi == (mg_addr)map + size) {
            g_code_ranges[i].hi = 0;
            mg_atomic_add(&g_code_range_count, 0); /* (a full barrier) */
            g_code_ranges[i].lo = 0;
        }
    mg_lock_release(&g_code_range_lock);
}

/*
 * The libraries of linker scope `scope` -- the copies of an isolated process of the app's that has ended, none of whose
 * threads can run their code any more (bionic/mg_libc_misc.c, mg_bionic_end_process) -- taken out of the linker's lists:
 * no lookup, dlsym, dl_iterate_phdr, unwinding or r_debug finds them from now on, and their code is no guest code. Their
 * records stay (a thread walking the list without the lock may be on one; each still leads to the rest), and so does their
 * memory until mg_ld_release_unloaded. Up to `max` of them in `out`; how many.
 */
int mg_ld_unload_scope(int scope, mg_lib **out, int max)
{
    mg_lib *l, *prev = NULL, *next;
    int n = 0, i;
    if (scope <= 0) return 0;
    mg_lock_acquire(&g_lock);
    for (l = g_libs; l; l = next) {
        next = l->next;
        if (l->runtime || l->service_scope != scope || n >= max) {
            prev = l;
            continue;
        }
        if (prev) prev->next = next;
        else g_libs = next;
        if (g_libs_tail == l) g_libs_tail = prev;
        out[n++] = l;
    }
    mg_lock_release(&g_lock);
    /* (Its APK's directory, which only loads in this scope read, and its file: closed, as nothing loads there again.) */
    if (scope < MG_LD_MAX_SCOPES && g_service_apk_ready[scope]) {
        g_service_apk_ready[scope] = false;
        mg_zip_close(&g_service_apks[scope]);
    }
    for (i = 0; i < n; i++) {
        l = out[i];
        if (l->map) forget_code_range(l->map, l->map_size);
        if (l->placed && l->island[0]) forget_code_range(l->island[0], l->island_size[0]);
        mg_ld_debug_remove(l);
        mg_tls_forget(l);
    }
    return n;
}

/* Whether `a` is in what library `lib` occupies: its reservation, or what it was placed in, and its island below. */
bool mg_ld_lib_holds(const mg_lib *lib, mg_addr a)
{
    return (a >= (mg_addr)lib->map && a < (mg_addr)lib->map + lib->map_size) ||
           (lib->island[0] && a >= (mg_addr)lib->island[0] && a < (mg_addr)lib->island[0] + lib->island_size[0]);
}

/*
 * The address space of libraries mg_ld_unload_scope took out given back: a library's own reservation, all of it; a placed
 * one's island below (its image is in the app's range, which goes with the app's mappings). The bytes given back. Their
 * segments leave what mg_ld_image_bytes counts, the "native libraries" of the memory line: an ended Chrome renderer's
 * libchrome.so stayed in it, and four copies were said where two were left (0.1.0.782).
 */
u64 mg_ld_release_unloaded(mg_lib **libs, int n)
{
    u64 bytes = 0, images = 0;
    int i;
    for (i = 0; i < n; i++) images += libs[i]->committed;
    mg_lock_acquire(&g_lock);
    g_image_bytes -= images < g_image_bytes ? images : g_image_bytes;
    mg_lock_release(&g_lock);
    for (i = 0; i < n; i++) {
        mg_lib *l = libs[i];
        if (l->placed) {
            if (l->island[0]) {
                mg_mem_release(l->island[0], l->island_size[0]);
                bytes += l->island_size[0];
            }
        } else if (l->parts) {
            /* (Its addresses in parts round its text's views: mg_ld_text.c gives them back, and the text with its last copy.) */
            mg_ld_text_release(l);
            bytes += l->map_size;
        } else if (l->map) {
            mg_mem_release(l->map, l->map_size);
            bytes += l->map_size;
        }
    }
    return bytes;
}

bool mg_ld_is_guest_code(mg_addr pc)
{
    i32 n = g_code_range_count, i;
    for (i = 0; i < n; i++)
        if (pc >= g_code_ranges[i].lo && pc < g_code_ranges[i].hi) return true;
    return false;
}

/*
 * A library is listed -- named in /proc/self/maps, dl_iterate_phdr and the linker's list -- from the moment it is mapped
 * (load_lib_as lists it before its dependencies load), and its code is guest code only once it is linked: relocated,
 * patched and protected (note_code_range). A thread of the app's may act on it in between. Asphalt 9's mod menu
 * (libXaViewMenu.so) reads maps every second from a thread of its own until libAsphalt9.so is there, and then patches its
 * code -- mprotect(PROT_READ | PROT_WRITE | PROT_EXEC) and memcpy -- while the main thread is still linking it; mprotect
 * took the page for the host's and refused it, and the memcpy ended the game at its start (0.1.0.836), where Android's
 * mprotect does as asked. Such a thread waits here for the linking to end, as the loader's own protections would undo
 * what it did meanwhile, up to ten seconds; never the loading thread itself (an IFUNC resolver), nor for a library no
 * thread is loading any more (one whose loading failed half way). Whether `p` is in a library's image, linked or listed.
 */
bool mg_ld_wait_linked(const void *p)
{
    static volatile i32 said;
    u64 start = 0, now = 0;
    const char *name = NULL;
    for (;;) {
        mg_lib *l;
        u32 owner;
        if (mg_ld_is_guest_code((mg_addr)p)) break;
        mg_lock_acquire(&g_lock);
        for (l = g_libs; l && !mg_ld_lib_holds(l, (mg_addr)p); l = l->next) { }
        if (l) name = l->name;
        mg_lock_release(&g_lock);
        if (!l) return false;
        owner = *(volatile u32 *)&g_load_owner;
        if (!owner || owner == mg_thread_self_id()) break;
        now = mg_time_monotonic_ns();
        if (!start) start = now;
        if (now - start > 10ull * 1000000000ull) {
            mg_warn("ld: %s: still being linked after 10 s; an app's thread goes on with its pages as they are", name);
            return true;
        }
        mg_sleep_ns(1000000);
    }
    if (start && mg_atomic_add(&said, 1) < 8)
        mg_info("ld: %s was being linked: a thread of the app's that acts on its pages waited %u ms for that to end", name ? name : "?",
                (unsigned)((mg_time_monotonic_ns() - start) / 1000000u));
    return true;
}

void mg_ld_code_unpacked(void *p, size_t size)
{
#if MG_ARCH_X86_64 || MG_ARCH_X86 || MG_ARCH_ARM32
    mg_lib *lib = mg_ld_lib_of(p);
    if (lib && lib->packed) mg_patch_unpacked(lib, (u8 *)p, size);
#else
    (void)p;
    (void)size;
#endif
}

mg_lib *mg_ld_lib_of(const void *addr)
{
    mg_lib *l;
    for (l = g_libs; l; l = l->next)
        if (((const u8 *)addr >= l->map && (const u8 *)addr < l->map + l->map_size) ||
            (l->placed && l->island[0] && (const u8 *)addr >= l->island[0] && (const u8 *)addr < l->island[0] + l->island_size[0]))
            return l;
    return NULL;
}

void *mg_ld_lib_base(const mg_lib *lib) { return lib->base; }
size_t mg_ld_lib_span(const mg_lib *lib) { return (size_t)lib->vmax; }

/*
 * A library's path as Android's linker has it (its realpath): the runtime's in the system's folder, the linker's
 * /system/bin/linker; an app's own file loaded by its path (mg_ld_load_file_at) that path, or its folder's when it was
 * found beside one; any other app library in the app's library folder, /data/app/<package>-1/lib/<isa>/<name>, as maps
 * names it (mg_fs_lib_path). An app's library was its bare file name in dladdr and dl_iterate_phdr.
 */
const char *mg_ld_lib_path(mg_lib *lib)
{
    /* (Made once and kept: a reader may hold it as long as the library is there, which is for good.) */
    if (!lib->android_path) {
        /* (The linker's is its own: /system/bin/linker, linker64 on the 64-bit ABIs.) */
        char *path = !lib->runtime ? mg_fs_lib_path(lib->name, false)
                     : mg_ld_is_system_linker(lib) ? mg_strdup(MG_GUEST_LP64 ? "/system/bin/linker64" : "/system/bin/linker")
                                                   : mg_fs_lib_path(lib->name, true);
        if (mg_atomic_cas_ptr((void *volatile *)&lib->android_path, NULL, path) != NULL) free(path);
    }
    return lib->android_path;
}
size_t mg_ld_lib_extent(const mg_lib *lib) { return lib->map_size + (lib->placed ? lib->island_size[0] : 0); }

u64 mg_ld_scope_bytes(int scope)
{
    mg_lib *l;
    u64 bytes = 0;
    if (scope <= 0) return 0;
    mg_lock_acquire(&g_lock);
    for (l = g_libs; l; l = l->next)
        if (!l->runtime && l->service_scope == scope) bytes += mg_ld_lib_extent(l);
    mg_lock_release(&g_lock);
    return bytes;
}

mg_lib *mg_ld_image_of(const void *p, size_t size)
{
    const u8 *a = (const u8 *)p;
    mg_lib *l;
    for (l = g_libs; l; l = l->next)
        if (a >= l->base + l->vmin && a < l->base + l->vmax && size <= (size_t)(l->base + l->vmax - a)) return l;
    return NULL;
}

const char *mg_ld_lib_name(const mg_lib *lib) { return lib->name; }
int mg_ld_lib_scope(const mg_lib *lib) { return lib->service_scope; }
void mg_ld_get_stats(const mg_lib *lib, mg_ld_stats *out) { *out = lib->stats; }

u64 mg_ld_reserved_bytes(void)
{
    mg_lib *l;
    u64 n = 0;
    mg_lock_acquire(&g_lock);
    for (l = g_libs; l; l = l->next)
        if (l->map) n += mg_host_reserved_in(l->map, l->map_size);
    mg_lock_release(&g_lock);
    return n;
}

u64 mg_ld_image_bytes(void)
{
    u64 n;
    mg_lock_acquire(&g_lock);
    n = g_image_bytes;
    mg_lock_release(&g_lock);
    return n;
}

static const char *symbol_at(const void *addr, const char **lib_name, const void **sym_addr, const void **lib_base, bool value);

const char *mg_ld_symbol_at(const void *addr, const char **lib_name, const void **sym_addr, const void **lib_base)
{
    return symbol_at(addr, lib_name, sym_addr, lib_base, false);
}

/*
 * As dladdr answers: the symbol's address as bionic's gives it, its value and the load bias -- a Thumb function's with
 * bit 0 set, the address a pointer to it holds (a crash report's mg_ld_symbol_at gives where its code begins).
 */
const char *mg_ld_dladdr(const void *addr, const char **lib_name, const void **sym_addr, const void **lib_base)
{
    return symbol_at(addr, lib_name, sym_addr, lib_base, true);
}

static const char *symbol_at(const void *addr, const char **lib_name, const void **sym_addr, const void **lib_base, bool value)
{
    mg_lib *lib = mg_ld_lib_of(addr);
    const ElfW(Sym) *best = NULL;
    mg_addr off;
    u32 i;
    if (lib_name) *lib_name = lib ? lib->name : NULL;
    if (sym_addr) *sym_addr = NULL;
    if (lib_base) *lib_base = lib ? lib->base : NULL;
    if (!lib || (const u8 *)addr < lib->base + lib->vmin || (const u8 *)addr >= lib->base + lib->vmax) return NULL;
    /* (Its symbol table in its text, filled as touched: filled first, so that a crash report reading it does not fault again.) */
    if (lib->text && !mg_ld_text_page_in(lib->symtab, (size_t)lib->nsyms * sizeof(ElfW(Sym)))) return NULL;
    off = (mg_addr)((const u8 *)addr - lib->base);
    for (i = 1; i < lib->nsyms; i++) {
        const ElfW(Sym) *s = &lib->symtab[i];
        mg_addr v = MG_CODE_ADDR((mg_addr)s->st_value);
        int t = ELF_ST_TYPE(s->st_info);
        if (s->st_shndx == SHN_UNDEF || (t != STT_FUNC && t != STT_OBJECT)) continue;
        if (v <= off && (!best || v > MG_CODE_ADDR((mg_addr)best->st_value))) best = s;
    }
    if (!best) return NULL;
    /* A symbol with a size only names addresses inside it. */
    if (best->st_size && off >= MG_CODE_ADDR((mg_addr)best->st_value) + best->st_size) return NULL;
    if (lib->text && !mg_ld_text_page_in(lib->strtab + best->st_name, 256)) return NULL;
    if (sym_addr) *sym_addr = lib->base + (value ? (mg_addr)best->st_value : MG_CODE_ADDR((mg_addr)best->st_value));
    return lib->strtab + best->st_name;
}

mg_lib *mg_ld_first_lib(void) { return g_libs; }

int mg_ld_iterate(mg_ld_phdr_cb cb, void *user)
{
    mg_lib *l;
    int r = 0;
    for (l = g_libs; l && !r; l = l->next) r = cb((mg_addr)l->base, l->name, l->phdr, (unsigned)l->phnum, user);
    return r;
}

const void *mg_ld_find_exidx(mg_addr pc, int *count)
{
    mg_lib *l = mg_ld_lib_of((const void *)pc);
    if (!l || !l->exidx) {
        if (count) *count = 0;
        return NULL;
    }
    if (count) *count = l->exidx_count;
    return l->exidx;
}

const void *mg_ld_find_eh_frame_hdr(mg_addr pc, const u8 **lo, const u8 **hi)
{
    mg_lib *l = mg_ld_lib_of((const void *)pc);
    int i;
    if (!l) return NULL;
    for (i = 0; i < l->phnum; i++)
        if (l->phdr[i].p_type == PT_GNU_EH_FRAME && l->phdr[i].p_memsz >= 4) {
            if (lo) *lo = l->map;
            if (hi) *hi = l->map + l->map_size;
            return l->base + l->phdr[i].p_vaddr;
        }
    return NULL;
}

/* ------------------------------------------------------------- guest code */

/*
 * Off 32-bit ARM, guest code reads its thread pointer straight from the slot the patched reads load it from (x86/, arm64/)
 * -- ARM64's code its stack guard too, at TPIDR_EL0 + 0x28 in every function with an array on its stack -- and the slot is
 * empty on a thread that has not been given its guest block: a Java thread calling its first native method, a host
 * thread with a callback. So the block is made here, before such a thread's first call into guest code. (32-bit ARM's
 * code reads its guard from a global; its threads are as they were.)
 */
mg_addr mg_code_entry(mg_addr fn)
{
#if !MG_ARCH_ARM32 && MG_GUEST_CODE
    if (!mg_guest_tp_get()) mg_tls_thread_pointer();
#endif
#if defined(__APPLE__)
    /*
     * Android code takes it that sp is a multiple of 8 when it is called; iOS keeps it to 4, and wherever iOS calls into
     * the core the stack is aligned first (mg_call_aligned, host/darwin/mg_ios_asm.S). A path that was missed is said here,
     * once for each of the first few: the call works, but a 64-bit argument the guest then passes through `...` would not.
     */
    {
        static volatile i32 said;
        u32 sp;
        __asm__ volatile("mov %0, sp" : "=r"(sp));
        if ((sp & 7) && mg_atomic_add(&said, 1) <= 8)
            mg_err("ld: a call into guest code on a stack aligned to 4 only (sp %08x), from %p", sp, __builtin_return_address(0));
    }
    /*
     * The entries to host functions keep the guest's r9 in the calling thread's guest block (host/darwin/mg_ios_asm.S); a
     * thread without one -- the layer's own, calling an app's callback (OpenSL ES's mixer, a timer) -- would pass its calls
     * on unsaved, and the app would find r9 changed. Seen on an iPad 2: the demo's sound callback wrote through it and
     * faulted. So a thread is given its block before it first runs guest code.
     */
    mg_tls_thread_pointer();
#endif
    return fn;
}

/*
 * A rewritten PLT entry is one ARM instruction, `ldr pc, [pc, #-4]`, and the
 * address it loads. If the thread is interrupted exactly there, Windows
 * resumes it in Thumb state, where those bytes are an undefined instruction
 * (see arm/mg_patch.c). Finish the jump the instruction was about to make.
 */
bool mg_ld_plt_target(mg_addr pc, mg_addr *target)
{
    mg_lib *lib = mg_ld_lib_of((const void *)pc);
    int i;
    if (!MG_ARCH_ARM32 || !lib || (pc & 3)) return false;
    for (i = 0; i < lib->phnum; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        const u8 *lo = lib->base + p->p_vaddr;
        if (p->p_type != PT_LOAD || !(p->p_flags & PF_X)) continue;
        if ((const u8 *)pc < lo || (const u8 *)pc + 8 > lo + p->p_filesz) continue;
        if (mg_rd32((const void *)pc) != 0xE51FF004u) return false;
        *target = mg_rd32((const void *)(pc + 4));
        return true;
    }
    return false;
}

int mg_ld_after_call(mg_addr lr)
{
    mg_lib *lib = mg_ld_lib_of((const void *)lr);
    mg_addr at = lr & ~(mg_addr)1;
    int i;
    /* (Its islands are the loader's code, which calls into the core: not known.) */
    if (!MG_ARCH_ARM32 || !lib || at < (mg_addr)lib->base + lib->vmin || at >= (mg_addr)lib->base + lib->vmax) return -1;
    for (i = 0; i < lib->phnum; i++) {
        const ElfW(Phdr) *p = &lib->phdr[i];
        mg_addr lo = (mg_addr)lib->base + p->p_vaddr;
        if (p->p_type != PT_LOAD || !(p->p_flags & PF_X) || at < lo + 4 || at > lo + p->p_filesz) continue;
        /* (Code filled as touched, ld/mg_ld_text.c: filled before it is read here, in a crash report.) */
        if (lib->text && !mg_ld_text_page_in((const void *)(at >= lo + 8 ? at - 8 : at - 4), at >= lo + 8 ? 8 : 4)) return -1;
        if (lr & 1) {
            /* Thumb: BL or BLX, 11110... then 11x1x... or 11x0x...; or the 16-bit BLX of a register, 010001111xxxx000. */
            u16 h1 = mg_rd16((const void *)(at - 4)), h2 = mg_rd16((const void *)(at - 2));
            return ((h1 & 0xF800) == 0xF000 && (h2 & 0xC000) == 0xC000) || (h2 & 0xFF87) == 0x4780;
        } else {
            /*
             * ARM: BL (cond 1011), BLX of an immediate (1111101x), BLX of a register (cond 0001 0010 1111 1111 1111 0011);
             * or any jump after `mov lr, pc`, ARMv4's call through a register.
             */
            u32 w = mg_rd32((const void *)(at - 4));
            if (at >= lo + 8 && mg_rd32((const void *)(at - 8)) == 0xE1A0E00Fu) return 1;
            if ((w >> 28) == 0xF) return (w & 0xFE000000u) == 0xFA000000u;
            return (w & 0x0F000000u) == 0x0B000000u || (w & 0x0FFFFFF0u) == 0x012FFF30u;
        }
    }
    return 0;
}
