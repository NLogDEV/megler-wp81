/*
 * The JIT's caches: compiled code kept between runs (docs/JIT.md, "Kept between runs").
 *
 * Every start began interpreted, the framework's code too, in every app: a method was compiled only once its jumps back
 * and calls passed the JIT's threshold (mg_dvm_jit.c), and the next start did it all again. Here what one run compiled is
 * kept in files, and the next run takes a method's code from them at its first call or jump back.
 *
 *   The framework's: the code of the methods of the boot class path and of Megler's framework (the DEX files added before
 *   mg_dvm_app_follows), which is the same in every app. It is kept in the shared storage's folder -- the publisher's folder
 *   every app's package of Megler shares on a phone (megler_config.storage_dir), the app's own data folder where there is no
 *   such folder -- so that one app's runs fill it for all, and each app maps the same file: a view of it, read and run, is
 *   the file's pages, shared by every process that maps it and charged to none (mg_file_map_code). Its name carries the
 *   build's key, so that two builds of Megler side by side each keep theirs; another build's is removed once it has not been
 *   written for three days.
 *
 *   The app's: the code of its own DEX files (and those it loads itself), in <data_dir>/apps/<package>/jit-cache, beside its
 *   private folder and out of the app's sight, which Clear Cache empties.
 *
 * A method's code holds nothing of the process it was compiled in: what it reaches beyond the frame it loads from its
 * table (mg_dvm_jit.c, "the table"), whose entries are records of what they name -- a string, a type or a field by its
 * index in the method's DEX file, a call by its pc, a runtime function by its number -- and are filled again here as the
 * runtime has them now. What cannot be had yet (a string not made, a class not initialised, a call's method not resolved)
 * makes the code hand the frame back there, or go the general way, until it is had (mg_dvm_jit_rebind); what a later run has
 * otherwise (a field of another slot, an in-place call whose plan is another) does so for good. So a method's code is
 * taken as it is, wherever it is mapped, and nothing of it is patched.
 *
 * A file is never trusted further than it is checked. Its header names the format, the instruction set, the processor's
 * features and the flags that change the code (mg_dvm_jit_features), the build of Megler that wrote it (build_key: the
 * core's own image's identity, so another build's file is refused whole), and holds a CRC-32 of itself and of its tables;
 * each method's record, its entries, its table's records and its code have one of their own, checked as the method is
 * taken, with its DEX file's identity (its SHA-1, checksum and size: another version of the file is another file) and a
 * CRC-32 of its bytecode. Anything that differs: refused, and the method is interpreted and compiled as before. A file is
 * written whole beside the old one and renamed over it once it is on the disk, so that a run ended in the middle of
 * writing leaves the old file or none; and a file that three starts in a row did not run far with (twenty seconds, or a
 * clean end) is not taken again -- its code could be what ended them -- but removed, and made anew.
 *
 * Written (mg_dvm_jit_cache_save) half a minute after the start, then every two minutes while methods are compiled, as the
 * app goes to the background, as it is suspended and as it ends: each time with what this run compiled or took, and what
 * else the file had that runs since have not been without for eight writes, up to a size (8 MB of the framework's, 6 of
 * an app's). The flag no-jit-cache neither reads nor writes them.
 */
#include "../artvm/mg_artvm.h"
#include "mg_dvm_internal.h"
#include "../mg_core.h"
#ifdef MG_WP81
#include "../run/mg_run.h"
#include "mg_wp81_start.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static mg_lock g_cache_lock = MG_LOCK_INIT;
static mg_dvm_jit_cache_stats g_stats;

#if MG_DVM_JIT

/* ------------------------------------------------------------------ the file */

#define FILE_MAGIC 0x434A474Du                     /* "MGJC" */
#define FILE_VERSION 1u
#define MAX_AGE 8u
#define FRAMEWORK_CAP (8u << 20)
#define APP_CAP (6u << 20)
#define CODE_ALIGN 16u
#define FILE_CODE_ALIGN 4096u
/* The method record's flags: its calls done in place look at hooks (mg_dvm_jit_code's hook_checks). */
#define REC_HOOK_CHECKS 1u

/*
 * The header; then the DEX files' table (dex_off), the methods' (meth_off: by their DEX file's place in that table, then by
 * their index in it), the methods' entries and tables' records (data_off), and their code (code_off, on a page of its own).
 * `sum` is a CRC-32 of the header with `sum` 0, and of both tables.
 */
typedef struct file_header {
    u32 magic, version, isa, features;
    u64 build;
    u32 kind, ndex, nmeth, written;
    u32 dex_off, meth_off, data_off, data_size;
    u32 code_off, code_size, file_size, sum;
} file_header;
/* A DEX file as its header has it: its SHA-1, its checksum and its size. */
typedef struct file_dex {
    u8 sig[20];
    u32 checksum, size;
} file_dex;
/*
 * A method: which DEX file and which of its methods, a CRC-32 of its bytecode and its length; its code (in the code region),
 * its entries and then its table's records (in the data region); its calls done in place and its flags; how many writes ago
 * a run last had it; a CRC-32 of this record with `sum` 0, then of its entries and records, then of its code.
 */
typedef struct file_method {
    u32 dex, idx, insns_sum, ninsns;
    u32 code_at, code_size, data_at;
    u16 nentries, nrefs;
    u32 in_place, flags, age, sum;
} file_method;
typedef char file_header_size[sizeof(file_header) == 72 ? 1 : -1];
typedef char file_dex_size[sizeof(file_dex) == 28 ? 1 : -1];
typedef char file_method_size[sizeof(file_method) == 48 ? 1 : -1];
typedef char file_entry_size[sizeof(struct mg_dvm_jit_entry) == 8 ? 1 : -1];
typedef char file_ref_size[sizeof(mg_dvm_jit_ref) == 12 ? 1 : -1];

/* CRC-32 (IEEE's, as zlib's), its table made at the first use. */
static u32 g_crc_table[256];
static volatile i32 g_crc_made;

static u32 crc(u32 c, const void *data, size_t n)
{
    const u8 *p = (const u8 *)data;
    if (!g_crc_made) {
        u32 i, k;
        for (i = 0; i < 256; i++) {
            u32 v = i;
            for (k = 0; k < 8; k++) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            g_crc_table[i] = v;
        }
        mg_atomic_xchg(&g_crc_made, 1);
    }
    c = ~c;
    while (n--) c = g_crc_table[(c ^ *p++) & 0xFF] ^ (c >> 8);
    return ~c;
}

/* A method record's sum, as file_method says it is made. */
static u32 method_sum(const file_method *fm, const u8 *data, size_t data_size, const u8 *code)
{
    file_method r = *fm;
    u32 c;
    r.sum = 0;
    c = crc(0, &r, sizeof(r));
    c = crc(c, data, data_size);
    return crc(c, code, fm->code_size);
}

static size_t data_bytes(u32 nentries, u32 nrefs) { return (size_t)nentries * sizeof(struct mg_dvm_jit_entry) + (size_t)nrefs * sizeof(mg_dvm_jit_ref); }

/* A DEX file's identity, from its header. */
static bool dex_identity(const mg_dvm_dex *d, file_dex *out)
{
    if (!d || !d->b || d->size < 0x70 || d->size > 0xFFFFFFFFu) return false;
    memcpy(out->sig, d->b + 12, 20);
    out->checksum = mg_dvm_rd32(d->b + 8);
    out->size = (u32)d->size;
    return true;
}

/* The bytes one unit of code is (MG_DVM_JIT_AT's). */
#define UNIT (MG_ARCH_ARM32 ? 2u : MG_ARCH_ARM64 ? 4u : 1u)

/* The name the instruction set goes by in a file's name. */
static const char *isa_name(void) { return MG_ARCH_ARM32 ? "thumb2" : MG_ARCH_ARM64 ? "a64" : MG_ARCH_X86_64 ? "x86-64" : "x86"; }
/* And in the log. */
static const char *isa_label(void) { return MG_ARCH_ARM32 ? "Thumb-2" : MG_ARCH_ARM64 ? "A64" : MG_ARCH_X86_64 ? "x86-64" : "x86"; }

/* ------------------------------------------------------------------ the build's key */

static u64 fnv64(u64 h, const void *data, size_t n)
{
    const u8 *p = (const u8 *)data;
    while (n--) h = (h ^ *p++) * 1099511628211ull;
    return h;
}
static u64 fnv64_u32(u64 h, u32 v) { return fnv64(h, &v, sizeof(v)); }

#if defined(_WIN32)
/* The image the core is (Megler.exe on a phone): its header's time stamp, size and checksum, the same in every copy of one build. */
extern const u8 __ImageBase[];
static u64 image_identity(u64 h)
{
    const u8 *dos = __ImageBase, *pe;
    u32 at = mg_dvm_rd32(dos + 0x3C);
    if (dos[0] != 'M' || dos[1] != 'Z' || at > 4096) return 0;
    pe = dos + at;
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] || pe[3]) return 0;
    h = fnv64(h, pe + 4, 20);                          /* the file header: machine, sections, time stamp... */
    h = fnv64(h, pe + 24 + 56, 4);                     /* SizeOfImage */
    h = fnv64(h, pe + 24 + 64, 4);                     /* CheckSum */
    return h;
}
#elif defined(__APPLE__)
/* The Mach-O image the core is (Megler on iOS): its LC_UUID, which each build's link makes anew (mg_host_module_stamp). */
static u64 image_identity(u64 h)
{
    u32 stamp = 0;
    return mg_host_module_stamp((mg_addr)image_identity, &stamp) ? fnv64_u32(h, stamp) : 0;
}
#elif defined(__GNUC__)
/*
 * The ELF the core is (the tests' program, the desktop's megler-core.so): its GNU build ID, which the linker makes of its
 * contents. Through the header the linker places at __ehdr_start; none, and the time this file was compiled stands in.
 */
extern const char __ehdr_start[] __attribute__((weak, visibility("hidden")));
static u64 image_identity(u64 h)
{
    const u8 *e = (const u8 *)__ehdr_start, *ph;
    u32 i, phnum, phentsize;
    size_t phoff;
    if (!e || e[0] != 0x7F || e[1] != 'E' || e[2] != 'L' || e[3] != 'F') return 0;
    if (e[4] == 2) {
        phoff = (size_t)((u64)mg_dvm_rd32(e + 32) | (u64)mg_dvm_rd32(e + 36) << 32);
        phentsize = mg_dvm_rd16(e + 54);
        phnum = mg_dvm_rd16(e + 56);
    } else {
        phoff = mg_dvm_rd32(e + 28);
        phentsize = mg_dvm_rd16(e + 42);
        phnum = mg_dvm_rd16(e + 44);
    }
    for (i = 0; i < phnum; i++) {
        const u8 *n, *end;
        size_t off, filesz;
        u64 vaddr;
        ph = e + phoff + (size_t)i * phentsize;
        if (mg_dvm_rd32(ph) != 4) continue;                                     /* PT_NOTE */
        if (e[4] == 2) {
            vaddr = (u64)mg_dvm_rd32(ph + 16) | (u64)mg_dvm_rd32(ph + 20) << 32;
            filesz = (size_t)((u64)mg_dvm_rd32(ph + 32) | (u64)mg_dvm_rd32(ph + 36) << 32);
            off = (size_t)((u64)mg_dvm_rd32(ph + 8) | (u64)mg_dvm_rd32(ph + 12) << 32);
        } else {
            vaddr = mg_dvm_rd32(ph + 8);
            filesz = mg_dvm_rd32(ph + 16);
            off = mg_dvm_rd32(ph + 4);
        }
        /* (Where the note is in memory: as far from the header as in the file, for the segment that holds both.) */
        (void)vaddr;
        n = e + off;
        end = n + filesz;
        while (n + 12 <= end) {
            u32 namesz = mg_dvm_rd32(n), descsz = mg_dvm_rd32(n + 4), type = mg_dvm_rd32(n + 8);
            const u8 *name = n + 12, *desc = name + ((namesz + 3) & ~3u);
            if (desc + descsz > end) break;
            if (type == 3 && namesz == 4 && !memcmp(name, "GNU", 4)) return fnv64(h, desc, descsz);
            n = desc + ((descsz + 3) & ~3u);
        }
    }
    return 0;
}
#else
static u64 image_identity(u64 h)
{
    (void)h;
    return 0;
}
#endif

static u64 g_test_build;
static bool g_test_copy;

void mg_dvm_jit_cache_test_build(u64 key) { g_test_build = key; }
void mg_dvm_jit_cache_test_copy(bool copy) { g_test_copy = copy; }

/*
 * The key of this build: the image's identity, with what the code's layout leans on (the runtime's structures as the code
 * reads them) and the file's format; where the image has none to give, the time this file was compiled.
 */
static u64 build_key(void)
{
    static const char when[] = __DATE__ " " __TIME__;
    u64 h = 14695981039346656037ull, image;
    if (g_test_build) return g_test_build;
    h = fnv64_u32(h, FILE_VERSION);
    h = fnv64_u32(h, (u32)sizeof(void *));
    h = fnv64_u32(h, (u32)MG_DVM_HEADER);
    h = fnv64_u32(h, (u32)offsetof(mg_dvm_method, jit));
    h = fnv64_u32(h, (u32)offsetof(mg_dvm_method, hooked));
    h = fnv64_u32(h, (u32)offsetof(mg_dvm_class, nslots));
    h = fnv64_u32(h, (u32)offsetof(mg_dvm_class, vtab));
    h = fnv64_u32(h, (u32)offsetof(mg_dvm_jit_code, fast));
    h = fnv64_u32(h, (u32)offsetof(mg_jobj, u.str.u16));
    image = image_identity(h);
    return image ? image : fnv64(h, when, sizeof(when));
}

/* ------------------------------------------------------------------ the files read */

typedef struct cache cache;
struct mg_dvm_jit_cached_dex {
    cache *c;
    u32 first, end;                    /* its methods in c->meth */
};
struct cache {
    char *path;
    u8 origin;                         /* MG_DVM_JIT_FROM_* */
    const u8 *base;                    /* the file: a view of it (`view`: one to run code from), or a copy */
    size_t size, mapped;               /* mapped: what mg_section_unmap takes for `base`, 0 where that is a block of the heap's */
    bool view;
    const file_header *h;
    file_header hc;                    /* the header as it was checked, a copy of its own (view_code_wrong) */
    const file_dex *dex;
    const file_method *meth;
    struct mg_dvm_jit_cached_dex *dexes;
    volatile u8 *used;                 /* each method: taken in this run */
};

/*
 * The two files read (the framework's, the app's), each never let go of: code taken from it runs where it is. Published by
 * an interlocked exchange; the generation says which reading a DEX file's answer (jit_cached) is of.
 */
static cache *volatile g_caches[2];
static volatile i32 g_generation;
static char *g_dirs[2], *g_paths[2];
static int g_on = -1;
static u64 g_key, g_start_ns;
static bool g_healthy;
static u32 g_saved_compiled, g_saves;
static u64 g_last_save_ns;

static bool cache_on(void)
{
    if (g_on < 0) {
        g_on = !mg_flag("no-jit-cache");
        if (!g_on) mg_info("jit: the flag no-jit-cache: its caches are neither read nor written, and every start compiles anew");
    }
    return g_on > 0;
}

void mg_dvm_jit_cache_dirs(const char *framework, const char *app)
{
    MG_ART_ROUTE_VOID(((void)framework, (void)app));
    mg_lock_acquire(&g_cache_lock);
    free(g_dirs[0]);
    free(g_dirs[1]);
    g_dirs[0] = framework ? mg_strdup(framework) : NULL;
    g_dirs[1] = app ? mg_strdup(app) : NULL;
    mg_lock_release(&g_cache_lock);
}

static void refusal(const char *fmt, ...) MG_PRINTF(1, 2);
static void refusal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_stats.last_refusal, sizeof(g_stats.last_refusal), fmt, ap);
    va_end(ap);
}

/* The file of the starts made with a cache file that have not run far yet: 3 in a row, and it is not taken (see above). */
static char *starts_path(const char *path) { return mg_sprintf("%s.starts", path); }

static int starts_read(const char *path)
{
    char *sp = starts_path(path);
    size_t n = 0;
    u8 *b = mg_file_read_all(sp, &n);
    int k = b ? atoi((const char *)b) : 0;
    free(b);
    free(sp);
    return k;
}

static void starts_write(const char *path, int k)
{
    char *sp = starts_path(path), text[16];
    if (k) {
        snprintf(text, sizeof(text), "%d", k);
        mg_file_write_all(sp, text, strlen(text));
    } else {
        mg_path_remove(sp, NULL);
    }
    free(sp);
}

/* A file gone from its name: removed, or where it cannot be yet (mapped, on Windows), renamed aside as a half-written one, which a later write removes. */
static void drop_file(const char *path)
{
    static volatile i32 serial;
    char *aside;
    if (mg_path_remove(path, NULL)) return;
    aside = mg_sprintf("%s.tmp-dropped-%d", path, (int)mg_atomic_add(&serial, 1));
    mg_path_rename(path, aside, NULL);
    free(aside);
}

/* A cache file's bytes given back: a view of `mapped` bytes, or a block of the heap's (0). */
static void bytes_free(const u8 *base, size_t mapped)
{
    if (!base) return;
    if (mapped) mg_section_unmap((void *)base, mapped);
    else free((void *)base);
}

/* A file read and checked, or NULL with why not in *why (NULL: there is none). Its methods' own sums are checked as each is taken. */
static cache *read_file(const char *path, u8 origin, const char **why)
{
    static char reason[200];
    file_header h;
    mg_stat st;
    mg_file *f;
    cache *c = NULL;
    const u8 *base = NULL;
    size_t size = 0, mapped = 0;
    bool view = false;
    u32 i, sum;
    int err = 0;
    i64 got;
    *why = NULL;
    f = mg_file_open(path, MG_O_READ, &err);
    if (!f) return NULL;
    got = mg_file_pread(f, &h, sizeof(h), 0, &err);
    if (!mg_file_stat(f, &st)) st.size = 0;
    mg_file_close(f);
#define REFUSE(...)                                                                  \
    do {                                                                             \
        snprintf(reason, sizeof(reason), __VA_ARGS__);                               \
        *why = reason;                                                               \
        goto fail;                                                                   \
    } while (0)
    if (got != (i64)sizeof(h)) REFUSE("it is shorter than its header");
    if (h.magic != FILE_MAGIC || h.version != FILE_VERSION) REFUSE("it is not of this format (version %u)", (unsigned)h.version);
    if (h.isa != mg_dvm_jit_isa()) REFUSE("it is another processor's code");
    if (h.features != mg_dvm_jit_features()) REFUSE("it was made for other features of the processor or other flags (%#x, here %#x)", (unsigned)h.features,
                                                    (unsigned)mg_dvm_jit_features());
    if (h.build != g_key) REFUSE("another build of Megler wrote it");
    if (h.kind != (u32)(origin == MG_DVM_JIT_FROM_APP)) REFUSE("it is not of this kind");
    if ((u64)h.file_size != st.size) REFUSE("it is not whole: %llu bytes where its header says %u", (unsigned long long)st.size, (unsigned)h.file_size);
    if (!g_test_copy) {
        base = (const u8 *)mg_file_map_code(path, &size);
        view = base != NULL;
        if (view) mapped = size;
    }
    /*
     * Where the host runs no code from a file's view (iOS), a view to copy the methods from: read whole, the two files of Google
     * Play held 9.3 MB of an iPad 2's memory for good, with the copies of what had been taken from them beside.
     */
    if (!base && !g_test_copy && (f = mg_file_open(path, MG_O_READ, &err)) != NULL) {
        void *at = NULL;
        base = (const u8 *)mg_file_map(f, 0, (size_t)st.size, &at, &mapped);
        if (base) size = (size_t)st.size;
        else mapped = 0;
        mg_file_close(f);
    }
    if (!base) base = mg_file_read_all(path, &size);
    if (!base) REFUSE("it could not be read");
    if (size != h.file_size || memcmp(base, &h, sizeof(h))) REFUSE("it changed as it was read");
    if ((h.dex_off | h.meth_off | h.data_off) & 3 || h.code_off % CODE_ALIGN || (u64)h.dex_off + (u64)h.ndex * sizeof(file_dex) > size ||
        (u64)h.meth_off + (u64)h.nmeth * sizeof(file_method) > size || (u64)h.data_off + h.data_size > size || (u64)h.code_off + h.code_size > size ||
        h.ndex > 0xFFFF)
        REFUSE("its tables lie outside it");
    {
        file_header z = h;
        z.sum = 0;
        sum = crc(0, &z, sizeof(z));
        sum = crc(sum, base + h.dex_off, (size_t)h.ndex * sizeof(file_dex));
        sum = crc(sum, base + h.meth_off, (size_t)h.nmeth * sizeof(file_method));
        if (sum != h.sum) REFUSE("it is damaged (its tables' sum is %08x, its header says %08x)", (unsigned)sum, (unsigned)h.sum);
    }
    c = (cache *)mg_alloc(sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->path = mg_strdup(path);
    c->origin = origin;
    c->base = base;
    c->size = size;
    c->mapped = mapped;
    c->view = view;
    c->h = (const file_header *)(const void *)base;
    c->hc = h;
    c->dex = (const file_dex *)(const void *)(base + h.dex_off);
    c->meth = (const file_method *)(const void *)(base + h.meth_off);
    c->dexes = (struct mg_dvm_jit_cached_dex *)mg_alloc(sizeof(*c->dexes) * (h.ndex ? h.ndex : 1));
    c->used = (volatile u8 *)mg_alloc(h.nmeth ? h.nmeth : 1);
    memset((void *)c->used, 0, h.nmeth ? h.nmeth : 1);
    for (i = 0; i < h.ndex; i++) {
        c->dexes[i].c = c;
        c->dexes[i].first = c->dexes[i].end = 0;
    }
    for (i = 0; i < h.nmeth; i++) {
        const file_method *m = &c->meth[i];
        if (m->dex >= h.ndex || (i && (m->dex < c->meth[i - 1].dex || (m->dex == c->meth[i - 1].dex && m->idx <= c->meth[i - 1].idx)))) {
            free(c->dexes);
            free((void *)c->used);
            free(c->path);
            free(c);
            c = NULL;
            REFUSE("its methods are out of order");
        }
        if (!i || m->dex != c->meth[i - 1].dex) c->dexes[m->dex].first = i;
        c->dexes[m->dex].end = i + 1;
    }
    return c;
fail:
    bytes_free(base, mapped);
    return NULL;
#undef REFUSE
}

static const char *origin_name(int k) { return k ? "the app's" : "the framework's"; }

void mg_dvm_jit_cache_load(void)
{
    int k;
    mg_lock_acquire(&g_cache_lock);
#ifdef MG_WP81
    enum wp_cache_mode mode = WP_NORMAL;
    if (g_dirs[1] && cache_on()) {
        char *path = mg_sprintf("%s/app-%s.jit", g_dirs[1], isa_name());
        mode = wp_cache_mode_for(starts_read(path));
        if (mode == WP_COLD) {
            /* The marker used to stay at 1 forever after an interrupted
             * retry. Advance before running any code from this launch. */
            starts_write(path, 2);
            mg_info("jit: previous app startup incomplete, trying one cold launch");
        } else if (mode == WP_FRAMEWORK_ONLY) {
            mg_info("jit: cold launch also incomplete, trying the framework cache alone");
        }
        free(path);
    }
#endif
    g_key = build_key();
    g_start_ns = mg_time_monotonic_ns();
    g_healthy = false;
    g_saves = 0;
    g_saved_compiled = 0;
    for (k = 0; k < 2; k++) {
        cache *c = NULL;
        const char *why = NULL;
        free(g_paths[k]);
        g_paths[k] = NULL;
#ifdef MG_WP81
        if (mode == WP_COLD || (mode == WP_FRAMEWORK_ONLY && k)) {
            if (k) {
                g_paths[k] = mg_sprintf("%s/app-%s.jit", g_dirs[k], isa_name());
                /* Clearing the marker after a short successful run must
                 * never reactivate the suspect app file before a save. */
                drop_file(g_paths[k]);
            }
            mg_atomic_cas_ptr((void *volatile *)&g_caches[k], g_caches[k], NULL);
            continue;
        }
#endif
        if (g_dirs[k] && cache_on()) {
            g_paths[k] = k ? mg_sprintf("%s/app-%s.jit", g_dirs[k], isa_name())
                           : mg_sprintf("%s/framework-%s-%016llx.jit", g_dirs[k], isa_name(), (unsigned long long)g_key);
            c = read_file(g_paths[k], k ? MG_DVM_JIT_FROM_APP : MG_DVM_JIT_FROM_FRAMEWORK, &why);
            if (c) {
                int starts = starts_read(g_paths[k]);
                if (starts >= 3) {
                    /* (Nothing of it has run: let go of, and the file made anew.) */
                    bytes_free(c->base, c->mapped);
                    free(c->dexes);
                    free((void *)c->used);
                    free(c->path);
                    free(c);
                    mg_warn("jit: %s cache %s is not taken: the last %d starts with it did not get far (twenty seconds, or a clean end), "
                            "and its code could be why; it is removed and made anew", origin_name(k), g_paths[k], starts);
                    refusal("the last %d starts with it did not get far", starts);
                    g_stats.files_refused++;
                    drop_file(g_paths[k]);
                    starts_write(g_paths[k], 0);
                    c = NULL;
                } else {
                    starts_write(g_paths[k], starts + 1);
                    g_stats.files++;
                    g_stats.methods_read += c->h->nmeth;
                    mg_info("jit: %s cache %s: %u methods' %s code (%u KB) for %u DEX files, written %u s ago, %s", origin_name(k), g_paths[k],
                            (unsigned)c->h->nmeth, isa_label(), (unsigned)(c->h->code_size >> 10), (unsigned)c->h->ndex,
                            (unsigned)((mg_time_realtime_ns() / 1000000000ull) - c->h->written),
                            c->view ? "run where its view of the file has it (shared, no private memory)" : "copied to the JIT's pages as it is taken");
                }
            } else if (why) {
                mg_warn("jit: %s cache %s is not taken: %s; it is written anew", origin_name(k), g_paths[k], why);
                refusal("%s", why);
                g_stats.files_refused++;
            } else {
                mg_info("jit: %s cache %s is not there yet: what this run compiles is kept there", origin_name(k), g_paths[k]);
            }
        }
        mg_atomic_cas_ptr((void *volatile *)&g_caches[k], g_caches[k], c);
    }
    /* (DEX files look again for their methods in what was read now.) */
    mg_atomic_add(&g_generation, 1);
    mg_lock_release(&g_cache_lock);
}

/* What the caches have of a DEX file's methods: worked out the first time it is asked, for this reading. */
static const struct mg_dvm_jit_cached_dex *dex_cached(mg_dvm_dex *d)
{
    const i32 gen = g_generation;
    const struct mg_dvm_jit_cached_dex *found = NULL;
    file_dex id;
    int k;
    u32 i;
    if (d->jit_known == gen) return d->jit_cached;
    if (dex_identity(d, &id)) {
        for (k = 0; k < 2 && !found; k++) {
            cache *c = g_caches[k];
            if (!c) continue;
            for (i = 0; i < c->h->ndex && !found; i++)
                if (!memcmp(&c->dex[i], &id, sizeof(id)) && c->dexes[i].end > c->dexes[i].first) found = &c->dexes[i];
        }
    }
    d->jit_cached = found;
    mg_atomic_xchg(&d->jit_known, gen);
    return found;
}

/* A method's record in what the caches have of its DEX file, or -1. */
static i64 find(const struct mg_dvm_jit_cached_dex *cd, u32 idx)
{
    u32 lo = cd->first, hi = cd->end;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        u32 at = cd->c->meth[mid].idx;
        if (at < idx) lo = mid + 1;
        else if (at > idx) hi = mid;
        else return mid;
    }
    return -1;
}

void mg_dvm_jit_cache_note(mg_dvm_method *m)
{
    const struct mg_dvm_jit_cached_dex *cd;
    if (!g_generation || !m->insns || m->jit_state || !g_dvm_jit_threshold) return;
    cd = dex_cached(m->cls->dex);
    if (cd && find(cd, m->idx) >= 0) m->jit_state = 4;
}

/* Whether a method's record holds together and is m's: why not, or NULL. */
static const char *record_wrong(const cache *c, const file_method *fm, const mg_dvm_method *m)
{
    const u8 *data, *code;
    size_t dn = data_bytes(fm->nentries, fm->nrefs);
    const struct mg_dvm_jit_entry *en;
    u32 i;
    if (fm->ninsns != m->ninsns || crc(0, m->insns, (size_t)m->ninsns * 2) != fm->insns_sum) return "it is not this method's code (another bytecode)";
    if (!fm->code_size || fm->code_at % CODE_ALIGN || (u64)fm->code_at + fm->code_size > c->h->code_size || fm->data_at & 3 ||
        (u64)fm->data_at + dn > c->h->data_size)
        return "its record lies outside the file";
    data = c->base + c->h->data_off + fm->data_at;
    code = c->base + c->h->code_off + fm->code_at;
    if (method_sum(fm, data, dn, code) != fm->sum) return "it is damaged";
    /* (Zeros of a record whose sum was made over them, as 0.1.0.850's phones had: run, they ended the app at every start.) */
    if (!mg_dvm_jit_code_looks_compiled(code, fm->code_size)) return "its code is not as compiled code is";
    en = (const struct mg_dvm_jit_entry *)(const void *)data;
    for (i = 0; i < fm->nentries; i++)
        if (en[i].pc >= m->ninsns || !en[i].at || (u64)(en[i].at - 1) * UNIT >= fm->code_size || (i && en[i].pc <= en[i - 1].pc)) return "its entries are wrong";
    return NULL;
}

bool mg_dvm_jit_cache_take(mg_dvm_method *m)
{
    const struct mg_dvm_jit_cached_dex *cd;
    const file_method *fm;
    const char *wrong;
    mg_dvm_jit_image img;
    cache *c;
    i64 i;
    if (!g_generation || !m->insns || !(cd = dex_cached(m->cls->dex)) || (i = find(cd, m->idx)) < 0) return false;
    c = cd->c;
    fm = &c->meth[i];
    if ((wrong = record_wrong(c, fm, m)) != NULL) {
        mg_lock_acquire(&g_cache_lock);
        g_stats.refused++;
        refusal("%s.%s%s: %s", m->cls->name, m->name, m->sig, wrong);
        if (g_stats.refused <= 5) mg_warn("jit: %s.%s%s's code in %s cache is not taken: %s", m->cls->name, m->name, m->sig, origin_name(c->origin == MG_DVM_JIT_FROM_APP), wrong);
        mg_lock_release(&g_cache_lock);
        return false;
    }
    memset(&img, 0, sizeof(img));
    img.code = c->base + c->h->code_off + fm->code_at;
    img.size = fm->code_size;
    img.entries = (const struct mg_dvm_jit_entry *)(const void *)(c->base + c->h->data_off + fm->data_at);
    img.nentries = fm->nentries;
    img.refs = (const mg_dvm_jit_ref *)(const void *)(c->base + c->h->data_off + fm->data_at + (size_t)fm->nentries * sizeof(struct mg_dvm_jit_entry));
    img.nrefs = fm->nrefs;
    img.in_place = fm->in_place;
    img.hook_checks = (fm->flags & REC_HOOK_CHECKS) != 0;
    img.view = c->view;
    img.origin = c->origin;
    if (!mg_dvm_jit_install(m, &img)) {
        mg_lock_acquire(&g_cache_lock);
        g_stats.refused++;
        refusal("%s.%s%s: not installed", m->cls->name, m->name, m->sig);
        mg_lock_release(&g_cache_lock);
        return false;
    }
    c->used[i] = 1;
    mg_lock_acquire(&g_cache_lock);
    g_stats.taken++;
    mg_lock_release(&g_cache_lock);
    return true;
}

void mg_dvm_jit_cache_stats_get(mg_dvm_jit_cache_stats *out)
{
    mg_lock_acquire(&g_cache_lock);
    *out = g_stats;
    mg_lock_release(&g_cache_lock);
}

/* ------------------------------------------------------------------ the files written */

/* A method to write: compiled or taken in this run, or carried over from the file read. */
typedef struct item {
    file_dex dex;
    u32 idx, insns_sum, ninsns;
    const u8 *code;
    u32 code_size;
    const u8 *data;                    /* its entries and records together, where a file had them so; else NULL */
    const struct mg_dvm_jit_entry *entries;
    const mg_dvm_jit_ref *refs;
    u32 nentries, nrefs, in_place, flags, age;
    bool here;
} item;

typedef struct items {
    item *v;
    u32 n, cap;
} items;

static item *push(items *l)
{
    if (l->n == l->cap) {
        u32 cap = l->cap ? l->cap * 2 : 256;
        item *v = (item *)realloc(l->v, sizeof(*v) * cap);
        if (!v) return NULL;
        l->v = v;
        l->cap = cap;
    }
    memset(&l->v[l->n], 0, sizeof(item));
    return &l->v[l->n++];
}

static int item_key_cmp(const item *a, const item *b)
{
    int r = memcmp(&a->dex, &b->dex, sizeof(a->dex));
    if (r) return r;
    return a->idx < b->idx ? -1 : a->idx > b->idx ? 1 : 0;
}

/* By DEX file and method, those of this run first. */
static int by_key(const void *pa, const void *pb)
{
    const item *a = (const item *)pa, *b = (const item *)pb;
    int r = item_key_cmp(a, b);
    return r ? r : (int)b->here - (int)a->here;
}

/* By what is kept first when the file is too big: this run's, then the youngest. */
static int by_worth(const void *pa, const void *pb)
{
    const item *a = (const item *)pa, *b = (const item *)pb;
    if (a->here != b->here) return a->here ? -1 : 1;
    if (a->age != b->age) return a->age < b->age ? -1 : 1;
    return item_key_cmp(a, b);
}

static size_t item_bytes(const item *it)
{
    return sizeof(file_method) + data_bytes(it->nentries, it->nrefs) + ((it->code_size + CODE_ALIGN - 1) & ~(CODE_ALIGN - 1));
}

/* The methods of a file read (base, size: checked as read_file checks them) carried over: each whole and of its sum, a write older but for those taken in this run. */
static void carry_over(items *l, const cache *c)
{
    u32 i;
    for (i = 0; i < c->h->nmeth; i++) {
        const file_method *fm = &c->meth[i];
        size_t dn = data_bytes(fm->nentries, fm->nrefs);
        const u8 *data, *code;
        item *it;
        u32 age = c->used[i] ? 0 : fm->age + 1;
        if (age > MAX_AGE || !fm->code_size || (u64)fm->code_at + fm->code_size > c->h->code_size || (u64)fm->data_at + dn > c->h->data_size) continue;
        data = c->base + c->h->data_off + fm->data_at;
        code = c->base + c->h->code_off + fm->code_at;
        if (method_sum(fm, data, dn, code) != fm->sum || !mg_dvm_jit_code_looks_compiled(code, fm->code_size)) continue;
        if (!(it = push(l))) return;
        it->dex = c->dex[fm->dex];
        it->idx = fm->idx;
        it->insns_sum = fm->insns_sum;
        it->ninsns = fm->ninsns;
        it->code = code;
        it->code_size = fm->code_size;
        it->data = data;
        it->nentries = fm->nentries;
        it->nrefs = fm->nrefs;
        it->in_place = fm->in_place;
        it->flags = fm->flags;
        it->age = age;
        it->here = false;
    }
}

/*
 * Whether code this run took from a cache and runs where the file's view has it (jc->pages in the view) is still what was
 * taken: its record found again in the view, its code where the record says, and the record's sum still over what is there.
 * Why not, or NULL (also for code that is not in a view: compiled, or copied to the JIT's pages). Its code was checked so
 * as it was taken, but only then: on 0.1.0.850's phones a view's pages read again after Windows had taken them out of
 * memory were zeros or other bytes (host/mg_host_win32.c, mg_file_map_code), and the cache written after had them under
 * sums made over them (build), which every start after ran. Read with the header as it was checked (hc), whatever the
 * view holds now.
 */
static const char *view_code_wrong(const mg_dvm_method *m, const mg_dvm_jit_code *jc)
{
    const cache *v = NULL;
    const file_method *fm;
    const u8 *data, *code;
    file_dex id;
    size_t dn;
    u32 j;
    i64 i = -1;
    int k;
    for (k = 0; k < 2 && !v; k++) {
        const cache *c = g_caches[k];
        if (c && c->view && jc->pages >= c->base && jc->pages < c->base + c->size) v = c;
    }
    if (!v) return NULL;
    if (jc->pages + jc->size > v->base + v->size) return "it runs past the file's view";
    if (!dex_identity(m->cls->dex, &id)) return "its DEX file has no identity";
    for (j = 0; j < v->hc.ndex && i < 0; j++)
        if (!memcmp(&v->dex[j], &id, sizeof(id)) && v->dexes[j].end > v->dexes[j].first) i = find(&v->dexes[j], m->idx);
    if (i < 0 || (u32)i >= v->hc.nmeth) return "its record is not in the view any more";
    fm = &v->meth[i];
    dn = data_bytes(fm->nentries, fm->nrefs);
    if (fm->code_size != jc->size || fm->code_at % CODE_ALIGN || (u64)fm->code_at + fm->code_size > v->hc.code_size || fm->data_at & 3 ||
        (u64)fm->data_at + dn > v->hc.data_size)
        return "its record in the view is another";
    data = v->base + v->hc.data_off + fm->data_at;
    code = v->base + v->hc.code_off + fm->code_at;
    if (code != jc->pages) return "its record in the view is another";
    if (method_sum(fm, data, dn, code) != fm->sum) return "the view's bytes are not the file's any more";
    return NULL;
}

/* A file's bytes made from the methods (sorted by key, one of each), into *out; its size. */
static size_t build(const item *v, u32 n, u32 kind, u8 **out)
{
    u32 i, ndex = 0, d = 0;
    size_t data_size = 0, code_size = 0, dex_off, meth_off, data_off, code_off, total, at_data = 0, at_code = 0;
    file_header h;
    file_dex *dex;
    file_method *meth;
    u8 *b;
    for (i = 0; i < n; i++) {
        if (!i || memcmp(&v[i].dex, &v[i - 1].dex, sizeof(file_dex))) ndex++;
        data_size += data_bytes(v[i].nentries, v[i].nrefs);
        code_size += (v[i].code_size + CODE_ALIGN - 1) & ~(CODE_ALIGN - 1);
    }
    dex_off = sizeof(file_header);
    meth_off = MG_ALIGN_UP(dex_off + (size_t)ndex * sizeof(file_dex), (size_t)8);
    data_off = meth_off + (size_t)n * sizeof(file_method);
    code_off = MG_ALIGN_UP(data_off + data_size, (size_t)FILE_CODE_ALIGN);
    total = code_off + code_size;
    b = (u8 *)calloc(1, total ? total : 1);
    if (!b) return 0;
    dex = (file_dex *)(void *)(b + dex_off);
    meth = (file_method *)(void *)(b + meth_off);
    for (i = 0; i < n; i++) {
        const item *it = &v[i];
        file_method *fm = &meth[i];
        size_t dn = data_bytes(it->nentries, it->nrefs);
        u8 *data = b + data_off + at_data;
        if (!i || memcmp(&it->dex, &v[i - 1].dex, sizeof(file_dex))) dex[d++] = it->dex;
        fm->dex = d - 1;
        fm->idx = it->idx;
        fm->insns_sum = it->insns_sum;
        fm->ninsns = it->ninsns;
        fm->code_at = (u32)at_code;
        fm->code_size = it->code_size;
        fm->data_at = (u32)at_data;
        fm->nentries = (u16)it->nentries;
        fm->nrefs = (u16)it->nrefs;
        fm->in_place = it->in_place;
        fm->flags = it->flags;
        fm->age = it->age;
        if (it->data) {
            memcpy(data, it->data, dn);
        } else {
            if (it->nentries) memcpy(data, it->entries, (size_t)it->nentries * sizeof(struct mg_dvm_jit_entry));
            if (it->nrefs) memcpy(data + (size_t)it->nentries * sizeof(struct mg_dvm_jit_entry), it->refs, (size_t)it->nrefs * sizeof(mg_dvm_jit_ref));
        }
        memcpy(b + code_off + at_code, it->code, it->code_size);
        fm->sum = method_sum(fm, data, dn, b + code_off + at_code);
        at_data += dn;
        at_code += (it->code_size + CODE_ALIGN - 1) & ~(CODE_ALIGN - 1);
    }
    memset(&h, 0, sizeof(h));
    h.magic = FILE_MAGIC;
    h.version = FILE_VERSION;
    h.isa = mg_dvm_jit_isa();
    h.features = mg_dvm_jit_features();
    h.build = g_key;
    h.kind = kind;
    h.ndex = ndex;
    h.nmeth = n;
    h.written = (u32)(mg_time_realtime_ns() / 1000000000ull);
    h.dex_off = (u32)dex_off;
    h.meth_off = (u32)meth_off;
    h.data_off = (u32)data_off;
    h.data_size = (u32)data_size;
    h.code_off = (u32)code_off;
    h.code_size = (u32)code_size;
    h.file_size = (u32)total;
    h.sum = 0;
    h.sum = crc(crc(crc(0, &h, sizeof(h)), dex, (size_t)ndex * sizeof(file_dex)), meth, (size_t)n * sizeof(file_method));
    memcpy(b, &h, sizeof(h));
    *out = b;
    return total;
}

/* Written beside the file and renamed over it once it is on the disk: a run ended meanwhile leaves the old file or none. */
static bool write_whole(const char *path, const u8 *b, size_t n)
{
    static volatile i32 serial;
    char *tmp = mg_sprintf("%s.tmp-%08x-%d", path, (unsigned)mg_thread_self_id(), (int)mg_atomic_add(&serial, 1));
    int err = 0;
    mg_file *f = mg_file_open(tmp, MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC, &err);
    bool ok = f != NULL;
    size_t done = 0;
    while (ok && done < n) {
        size_t chunk = n - done;
#ifdef MG_WP81
        // Bound each synchronous write while keeping the atomic final rename.
        if (chunk > 256 * 1024) chunk = 256 * 1024;
        if (done) mg_sleep_ns(1000000ull);
#endif
        i64 put = mg_file_write(f, b + done, chunk, &err);
        if (put <= 0) ok = false;
        else done += (size_t)put;
    }
    if (f) {
        ok = ok && mg_file_sync(f);
        mg_file_close(f);
    }
    ok = ok && mg_path_rename(tmp, path, &err);
    if (!ok) mg_path_remove(tmp, NULL);
    free(tmp);
    return ok;
}

/* What another build or an ended run left in a folder of caches: other builds' framework files three days old, half-written ones ten minutes old. */
typedef struct prune {
    const char *dir, *mine;
    i64 now;
    u32 removed;
} prune;

static MG_HOSTCB void prune_one(const char *name, const mg_stat *st, void *user)
{
    prune *p = (prune *)user;
    char prefix[40];
    bool other, half;
    snprintf(prefix, sizeof(prefix), "framework-%s-", isa_name());
    other = !strncmp(name, prefix, strlen(prefix)) && strstr(name, ".jit") && !strstr(name, ".tmp-") && strcmp(name, p->mine) &&
            p->now - st->mtime_ns > 3ll * 24 * 3600 * 1000000000ll;
    half = strstr(name, ".jit.tmp-") && p->now - st->mtime_ns > 600ll * 1000000000ll;
    if (!st->is_dir && (other || half)) {
        char *path = mg_sprintf("%s/%s", p->dir, name);
        if (mg_path_remove(path, NULL)) p->removed++;
        free(path);
    }
}

/* A run that got this far (twenty seconds, a write, the background, its end): its starts with the files read count no more against them. */
static void healthy(void)
{
    int k;
    if (g_healthy) return;
    g_healthy = true;
    for (k = 0; k < 2; k++)
        if (g_paths[k]) starts_write(g_paths[k], 0);
}

bool mg_dvm_jit_cache_save(const char *why)
{
    static mg_lock saving = MG_LOCK_INIT;
    mg_dvm_method **ms = NULL;
    mg_dvm_jit_code **cs = NULL;
    mg_dvm_jit_stats js;
    items l[2];
    u32 n, i, k, wrote = 0, changed = 0;
    const char *changed_why = NULL;
    u64 t0 = mg_time_monotonic_ns();
    char said[2][200];
    bool any = false;
    if (!cache_on() || (!g_paths[0] && !g_paths[1])) return false;
    mg_lock_acquire(&saving);
    mg_dvm_jit_census(&js);
    memset(l, 0, sizeof(l));
    said[0][0] = said[1][0] = 0;
    n = mg_dvm_jit_list(&ms, &cs);
    for (i = 0; i < n; i++) {
        mg_dvm_method *m = ms[i];
        mg_dvm_jit_code *c = cs[i];
        mg_dvm_dex *d = m->cls->dex;
        item *it;
        k = d && d->app ? 1 : 0;
        if (!c || !m->insns || !g_paths[k] || !c->size || c->nentries > 0xFFFF) continue;
        /*
         * Code taken from a cache that runs where the file's view has it: written only while the view still holds what was
         * taken (view_code_wrong). Else the view lost its file's pages, and the code it runs with them: said below, once.
         */
        if (c->origin != MG_DVM_JIT_COMPILED) {
            const char *why_not = view_code_wrong(m, c);
            if (why_not) {
                if (!changed++) changed_why = why_not;
                if (changed <= 3)
                    mg_warn("jit: %s.%s%s's code (%u bytes at %p, taken from %s cache) is not what was taken: %s", m->cls->name, m->name, m->sig,
                            (unsigned)c->size, (void *)c->pages, origin_name(c->origin == MG_DVM_JIT_FROM_APP), why_not);
                continue;
            }
        }
        /*
         * Code that is not as compiled code is is not written: a file kept it once with a sum made over it, and every
         * start after ran it (0.1.0.850). Said, with where it was, to find what left it so.
         */
        if (!mg_dvm_jit_code_looks_compiled(c->pages, c->size)) {
            static volatile i32 said_wrong;
            if (mg_atomic_add(&said_wrong, 1) < 5)
                mg_warn("jit: %s.%s%s's code (%u bytes at %p, %s) is not as compiled code is: it is not written to the cache", m->cls->name, m->name,
                        m->sig, (unsigned)c->size, (void *)c->pages,
                        c->origin == MG_DVM_JIT_FROM_APP ? "taken from the app's cache" : c->origin == MG_DVM_JIT_FROM_FRAMEWORK ? "taken from the framework's cache" : "compiled in this run");
            continue;
        }
        if (!(it = push(&l[k]))) break;
        if (!dex_identity(d, &it->dex)) {
            l[k].n--;
            continue;
        }
        it->idx = m->idx;
        it->insns_sum = crc(0, m->insns, (size_t)m->ninsns * 2);
        it->ninsns = m->ninsns;
        it->code = c->pages;
        it->code_size = (u32)c->size;
        it->entries = c->entries;
        it->nentries = c->nentries;
        it->refs = c->refs;
        it->nrefs = c->nrefs;
        it->in_place = c->in_place;
        it->flags = c->hook_checks ? REC_HOOK_CHECKS : 0;
        it->age = 0;
        it->here = true;
    }
    for (k = 0; k < 2; k++) {
        cache *c = g_caches[k];
        size_t cap = k ? APP_CAP : FRAMEWORK_CAP, total = 0, size;
        u32 kept = 0, j;
        u8 *b = NULL;
        if (!g_paths[k]) continue;
        if (c) carry_over(&l[k], c);
        /* One of each method, this run's where there are two; then as many as the size allows, this run's and the youngest first. */
        qsort(l[k].v, l[k].n, sizeof(item), by_key);
        for (i = 0, j = 0; i < l[k].n; i++)
            if (!j || item_key_cmp(&l[k].v[i], &l[k].v[j - 1])) l[k].v[j++] = l[k].v[i];
        l[k].n = j;
        qsort(l[k].v, l[k].n, sizeof(item), by_worth);
        for (i = 0; i < l[k].n && total + item_bytes(&l[k].v[i]) <= cap; i++) total += item_bytes(&l[k].v[i]);
        kept = i;
        /* (Nothing to keep -- an app whose own code nothing compiled -- is no file: none is written.) */
        if (!kept) {
            free(l[k].v);
            continue;
        }
        qsort(l[k].v, kept, sizeof(item), by_key);
        size = build(l[k].v, kept, (u32)k, &b);
        if (size) {
            char *dir = mg_sprintf("%s", g_dirs[k]);
            prune p;
            mg_path_mkdirs(dir);
            if (write_whole(g_paths[k], b, size)) {
                wrote++;
                snprintf(said[k], sizeof(said[k]), "%s %u methods (%u KB%s) to %s", origin_name(k), (unsigned)kept, (unsigned)(size >> 10),
                         kept < l[k].n ? ", the rest past its size" : "", g_paths[k]);
            } else {
                snprintf(said[k], sizeof(said[k]), "%s could not be written to %s", origin_name(k), g_paths[k]);
            }
            p.dir = dir;
            p.mine = strrchr(g_paths[k], '/') ? strrchr(g_paths[k], '/') + 1 : g_paths[k];
            p.now = (i64)mg_time_realtime_ns();
            p.removed = 0;
            mg_path_list_stat(dir, prune_one, &p, NULL);
            free(dir);
            any = true;
        }
        free(b);
        free(l[k].v);
    }
    free(ms);
    free(cs);
    if (changed) {
        /*
         * A view that does not hold what was taken from it any more runs that code too: every method's code is forgotten, and
         * taken again where its record is still whole (record_wrong checks it as it is taken), else compiled. (A thread in the
         * middle of such code goes on in it.)
         */
        u32 forgotten = mg_dvm_jit_forget_all();
        mg_lock_acquire(&g_cache_lock);
        g_stats.changed += changed;
        mg_lock_release(&g_cache_lock);
        mg_warn("jit: %u methods' code taken from the JIT's caches is not what was taken from them (%s): the file's view lost its pages; "
                "not written, and the code of all %u methods forgotten, to be taken again where it is whole or compiled",
                (unsigned)changed, changed_why, (unsigned)forgotten);
    }
    if (any) {
        mg_lock_acquire(&g_cache_lock);
        g_stats.written += wrote;
        g_saves++;
        g_saved_compiled = js.compiled;
        g_last_save_ns = mg_time_monotonic_ns();
        mg_lock_release(&g_cache_lock);
        mg_info("jit: its caches written (%s) in %.1f ms: %s%s%s", why, (double)(mg_time_monotonic_ns() - t0) / 1e6, said[0], said[0][0] && said[1][0] ? "; " : "",
                said[1]);
        g_healthy = false;
        healthy();
    }
    mg_lock_release(&saving);
    return wrote > 0;
}

bool mg_dvm_jit_cache_save_new(const char *why)
{
    mg_dvm_jit_stats js;
    if (!g_generation || !cache_on()) return false;
#ifdef MG_WP81
    if (!mg_run_frames()) return false;
#endif
    healthy();
    mg_dvm_jit_census(&js);
    return js.compiled > g_saved_compiled && mg_dvm_jit_cache_save(why);
}

void mg_dvm_jit_cache_tick(void)
{
    mg_dvm_jit_stats js;
    u64 now = mg_time_monotonic_ns(), up = now - g_start_ns;
    if (!g_generation || !cache_on()) return;
#ifdef MG_WP81
    /* A hung launch can spend minutes in onCreate. Elapsed time alone
       must not mark it healthy or overwrite the last working cache. */
    if (!mg_run_frames()) return;
    healthy();
#else
    if (up >= 20000000000ull) healthy();
#endif
    mg_dvm_jit_census(&js);
    if (js.compiled <= g_saved_compiled) return;
    if ((!g_saves && up >= 30000000000ull) || (g_saves && now - g_last_save_ns >= 120000000000ull && js.compiled - g_saved_compiled >= 16)) {
#ifdef MG_WP81
        /* Periodic snapshots may compete with a game that never goes idle.
           Leave suspension and exit saves at the caller's normal priority. */
        int priority = mg_thread_priority(NULL, NULL);
        if (priority >= 0) mg_thread_set_priority(NULL, -1);
#endif
        mg_dvm_jit_cache_save(g_saves ? "every two minutes while methods are compiled" : "half a minute after the start");
#ifdef MG_WP81
        if (priority >= 0) mg_thread_set_priority(NULL, priority);
#endif
    }
}

void mg_dvm_jit_cache_first_frame(u64 ns)
{
    mg_dvm_jit_stats js;
    mg_dvm_jit_census(&js);
    mg_info("jit: the app's first frame came %.0f ms after its start; by then %u methods' code was taken from the JIT's caches (%u of the framework's, "
            "%u of the app's; %.1f ms taking them; %u entries of their tables not had as they were taken, %u had since) and %u methods were compiled "
            "(%.1f ms compiling)%s",
            (double)ns / 1e6, (unsigned)(js.from_framework + js.from_app), (unsigned)js.from_framework, (unsigned)js.from_app, (double)js.take_ns / 1e6,
            (unsigned)js.unbound_taken, (unsigned)js.rebound, (unsigned)js.compiled, (double)js.compile_ns / 1e6, cache_on() ? "" : " (the flag no-jit-cache)");
}

#else

void mg_dvm_jit_cache_dirs(const char *framework, const char *app)
{
    MG_ART_ROUTE_VOID(((void)framework, (void)app));
    (void)framework;
    (void)app;
}
void mg_dvm_jit_cache_load(void) { }
bool mg_dvm_jit_cache_save(const char *why)
{
    (void)why;
    return false;
}
bool mg_dvm_jit_cache_save_new(const char *why)
{
    (void)why;
    return false;
}
void mg_dvm_jit_cache_tick(void) { }
void mg_dvm_jit_cache_first_frame(u64 ns) { (void)ns; }
void mg_dvm_jit_cache_note(mg_dvm_method *m) { (void)m; }
bool mg_dvm_jit_cache_take(mg_dvm_method *m)
{
    (void)m;
    return false;
}
void mg_dvm_jit_cache_test_build(u64 key) { (void)key; }
void mg_dvm_jit_cache_test_copy(bool copy) { (void)copy; }

void mg_dvm_jit_cache_stats_get(mg_dvm_jit_cache_stats *out)
{
    mg_lock_acquire(&g_cache_lock);
    *out = g_stats;
    mg_lock_release(&g_cache_lock);
}

#endif
