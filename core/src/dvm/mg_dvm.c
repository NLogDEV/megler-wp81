/* The runtime's interface to the rest of the core: starting it, adding DEX files, calling into it from C. See mg_dvm.h. */
#include "../artvm/mg_artvm.h"
#include "mg_dvm_internal.h"
#include "../mg_core.h"

#include <stdio.h>
#include <stdlib.h>

bool mg_dvm_running(void) { return mg_artvm_routed() ? mg_artvm_on() : g_dvm.running; }

static bool g_counting;
static void set_slow(void) { g_dvm.slow = (g_dvm.trace >= 3 || g_dvm.step_limit || g_counting || g_dvm.profiling) ? 1 : 0; }

/* ------------------------------------------------------------- the profile */

mg_dvm_method_prof *mg_dvm_prof_make(mg_dvm_method *m)
{
    mg_dvm_method_prof *p = (mg_dvm_method_prof *)mg_alloc(sizeof(*p)), *was;
    memset(p, 0, sizeof(*p));
    was = (mg_dvm_method_prof *)mg_atomic_cas_ptr((void *volatile *)&m->prof, NULL, p);
    if (was) {
        free(p);                       /* another thread made them first */
        return was;
    }
    return p;
}

static void profile_clear(mg_dvm_class *c, void *user)
{
    int pass, i;
    (void)user;
    for (pass = 0; pass < 2; pass++) {
        mg_dvm_method *list = pass ? c->virt : c->direct;
        for (i = 0; i < (pass ? c->nvirt : c->ndirect); i++)
            if (list[i].prof) memset(list[i].prof, 0, sizeof(*list[i].prof));
    }
}

void mg_dvm_profile(bool on)
{
    if (on) mg_dvm_each_linked(profile_clear, NULL);
    g_dvm.profiling = on ? 1 : 0;
    set_slow();
}

typedef struct profile_rows {
    mg_dvm_method **v;
    size_t n, cap;
    u64 instructions, objects, bytes, native_ns;
} profile_rows;

static void profile_collect(mg_dvm_class *c, void *user)
{
    profile_rows *r = (profile_rows *)user;
    int pass, i;
    for (pass = 0; pass < 2; pass++) {
        mg_dvm_method *list = pass ? c->virt : c->direct;
        for (i = 0; i < (pass ? c->nvirt : c->ndirect); i++) {
            mg_dvm_method *m = &list[i];
            const mg_dvm_method_prof *p = m->prof;
            if (!p || (!p->calls && !p->self && !p->objects)) continue;
            if (r->n == r->cap) {
                r->cap = r->cap ? r->cap * 2 : 1024;
                r->v = (mg_dvm_method **)mg_realloc(r->v, sizeof(*r->v) * r->cap);
            }
            r->v[r->n++] = m;
            r->instructions += p->self;
            r->objects += p->objects;
            r->bytes += p->bytes;
            /* Native time is counted once where natives do not nest; where one calls back into bytecode that calls another, twice. */
            r->native_ns += p->ns;
        }
    }
}

static int g_profile_key;
static int profile_order(const void *a, const void *b)
{
    const mg_dvm_method_prof *x = (*(mg_dvm_method *const *)a)->prof, *y = (*(mg_dvm_method *const *)b)->prof;
    u64 p = g_profile_key == 0 ? x->self : g_profile_key == 1 ? x->incl : g_profile_key == 2 ? x->ns : x->bytes;
    u64 q = g_profile_key == 0 ? y->self : g_profile_key == 1 ? y->incl : g_profile_key == 2 ? y->ns : y->bytes;
    return p < q ? 1 : p > q ? -1 : 0;
}

void mg_dvm_profile_report(int top, void (*line)(const char *text, void *user), void *user)
{
    static const char *const titles[] = { "by the instructions executed in the method itself", "by the instructions executed in the method and under it (summed over its calls)",
                                          "native methods by the time spent in them", "by the bytes of objects made in the method" };
    profile_rows r;
    char text[400];
    size_t i;
    int key;
    memset(&r, 0, sizeof(r));
    mg_dvm_each_linked(profile_collect, &r);
    snprintf(text, sizeof(text), "profile: %llu thousand instructions in %u methods; %llu objects (%llu KB) made; %llu ms in native methods", (unsigned long long)(r.instructions / 1000),
             (unsigned)r.n, (unsigned long long)r.objects, (unsigned long long)(r.bytes >> 10), (unsigned long long)(r.native_ns / 1000000ull));
    line(text, user);
    for (key = 0; key < 4; key++) {
        g_profile_key = key;
        if (r.n) qsort(r.v, r.n, sizeof(*r.v), profile_order);
        snprintf(text, sizeof(text), "  %s:", titles[key]);
        line(text, user);
        for (i = 0; i < r.n && (int)i < top; i++) {
            const mg_dvm_method *m = r.v[i];
            const mg_dvm_method_prof *p = m->prof;
            u64 value = key == 0 ? p->self : key == 1 ? p->incl : key == 2 ? p->ns : p->bytes;
            if (!value) break;
            if (key == 2) snprintf(text, sizeof(text), "    %8llu ms  %7u calls  %s.%s", (unsigned long long)(value / 1000000ull), (unsigned)p->calls, m->cls->name, m->name);
            else if (key == 3)
                snprintf(text, sizeof(text), "    %8llu KB  %7u objects  %s.%s", (unsigned long long)(value >> 10), (unsigned)p->objects, m->cls->name, m->name);
            else
                snprintf(text, sizeof(text), "    %9llu k  %5.1f%%  %7u calls  %s.%s%s", (unsigned long long)(value / 1000), r.instructions ? 100.0 * (double)value / (double)r.instructions : 0.0,
                         (unsigned)p->calls, m->cls->name, m->name, m->sig);
            line(text, user);
        }
    }
    free(r.v);
}

void mg_dvm_count_instructions(bool on)
{
    g_counting = on;
    set_slow();
}

void mg_dvm_set_trace(int level)
{
    g_dvm.trace = level;
    set_slow();
}

void mg_dvm_set_step_limit(u64 instructions)
{
    g_dvm.step_limit = instructions;
    set_slow();
}

static bool add_dex(const void *data, size_t size, const char *label, bool boot)
{
    mg_dvm_dex *d = mg_dvm_dex_open((const u8 *)data, size, label);
    if (!d) return false;
    d->boot = boot;
    d->app = g_dvm.app_follows;
    mg_dvm_classes_add_dex(d);
    return true;
}

bool mg_dvm_add_dex_scope(const void *data, size_t size, const char *label, int scope)
{
    mg_dvm_dex *d = mg_dvm_dex_open((const u8 *)data, size, label);
    if (!d) return false;
    d->scope = scope;
    d->app = true;
    mg_dvm_classes_add_dex(d);
    return true;
}

bool mg_dvm_add_dex(const void *data, size_t size, const char *label)
{
    MG_ART_ROUTE((mg_warn("art: a DEX file from memory (%s) is not given to ART yet", label ? label : "?"), false));
    return add_dex(data, size, label, !g_dvm.running);
}

bool mg_dvm_add_dex_lazy(const void *data, size_t size, const char *label, int scope, const char *map_path, u64 map_at, char *names, size_t names_size)
{
    mg_dvm_dex *d = mg_dvm_dex_open_lazy((const u8 *)data, size, label, map_path, map_at);
    if (!d) return false;
    d->names = names;
    d->names_size = names ? names_size : 0;
    if (scope) {
        d->scope = scope;
        d->app = true;
    } else {
        d->boot = !g_dvm.running;
        d->app = g_dvm.app_follows;
    }
    mg_dvm_classes_add_dex(d);
    /* (The caller unmaps the view the names were read from; the file is viewed again when it is needed.) */
    d->b = NULL;
    return true;
}

/*
 * A DEX file's bytes, for good: a view of the file where the host has one, so that a page no one looks at is not memory --
 * Megler's own framework, 11.5 MB in two files, was read whole into every process --, else the file read whole (*mapped 0).
 */
static u8 *file_bytes(const char *path, size_t *size, size_t *mapped)
{
    void *base = NULL;
    u8 *data = NULL;
    mg_stat st;
    int err;
    mg_file *f = mg_file_open(path, MG_O_READ, &err);
    *mapped = 0;
    if (f && mg_file_stat(f, &st) && st.size > 0 && st.size < ((u64)1 << 31)) {
        data = (u8 *)mg_file_map(f, 0, (size_t)st.size, &base, mapped);
        if (data) *size = (size_t)st.size;
        else *mapped = 0;
    }
    if (f) mg_file_close(f);
    if (data) mg_dvm_dex_viewed(*mapped);
    return data ? data : mg_file_read_all(path, size);
}

static bool add_dex_file(const char *path, bool boot)
{
    size_t size = 0, mapped = 0;
    u8 *data = file_bytes(path, &size, &mapped);
    const char *slash = strrchr(path, '/');
    if (!data) {
        mg_warn("dvm: %s cannot be read", path);
        return false;
    }
    if (!add_dex(data, size, slash ? slash + 1 : path, boot)) {
        if (mapped) mg_section_unmap(data, mapped);
        else free(data);
        return false;
    }
    return true;
}

bool mg_dvm_add_dex_file(const char *path)
{
    MG_ART_ROUTE(mg_artvm_add_path(path));
    return add_dex_file(path, !g_dvm.running);
}

/*
 * The shared libraries' DEX files the app has on its class path (android.test.base: mg_java.c, add_shared_libraries), their
 * bytes kept for the class scopes of the app's other processes (megler.Processes), whose loaders are made over its APK alone:
 * WeChat's ":push" made its Application with Tinker's code, whose static initialiser names junit.framework.Assert, and the
 * process ended at every start on "NoClassDefFoundError: junit/framework/Assert" while its main process had the class
 * (issue #80). On Android every process of the app has the same class path. The bytes are the dex's for good, one copy for all.
 */
#define MAX_APP_LIBRARIES 4
static struct { u8 *data; size_t size; char label[64]; } g_app_libraries[MAX_APP_LIBRARIES];
static int g_napp_libraries;

bool mg_dvm_add_app_library_file(const char *path)
{
    MG_ART_ROUTE(mg_artvm_add_app_library(path));
    size_t size = 0;
    u8 *data = mg_file_read_all(path, &size);
    const char *slash = strrchr(path, '/'), *label = slash ? slash + 1 : path;
    if (!data) {
        mg_warn("dvm: %s cannot be read", path);
        return false;
    }
    if (!add_dex(data, size, label, !g_dvm.running)) {
        free(data);
        return false;
    }
    mg_dvm_lock();
    if (g_napp_libraries < MAX_APP_LIBRARIES) {
        g_app_libraries[g_napp_libraries].data = data;
        g_app_libraries[g_napp_libraries].size = size;
        mg_strlcpy(g_app_libraries[g_napp_libraries].label, label, sizeof(g_app_libraries[0].label));
        g_napp_libraries++;
    }
    mg_dvm_unlock();
    return true;
}

int mg_dvm_add_app_libraries_scope(int scope)
{
    int i, n, added = 0;
    mg_dvm_lock();
    n = g_napp_libraries;
    mg_dvm_unlock();
    for (i = 0; i < n; i++)
        if (mg_dvm_add_dex_scope(g_app_libraries[i].data, g_app_libraries[i].size, g_app_libraries[i].label, scope)) added++;
    return added;
}

/* A boot class path file is mapped where the host can map it: its pages are the file's, there when touched, and no copy of 11 MB is kept. */
static u64 g_boot_viewed;

u64 mg_dvm_boot_viewed(void) { return g_boot_viewed; }

static bool add_boot_file(const char *path)
{
    const char *slash = strrchr(path, '/');
    mg_map map;
    if (mg_map_open(&map, path) && map.size < 0x7FFFFFFFu && add_dex(map.data, (size_t)map.size, slash ? slash + 1 : path, true)) {
        /* (Its addresses, a view of the whole file on the host's 64 KB: the memory census's views by kind. Before the app runs: one thread.) */
        g_boot_viewed += MG_ALIGN_UP(map.size, (u64)65536);
        return true;
    }
    return add_dex_file(path, true);
}

static bool g_libcore_natives;

bool mg_dvm_libcore_natives(void) { return g_libcore_natives; }

void mg_dvm_app_follows(void)
{
    MG_ART_ROUTE_VOID(mg_artvm_app_follows());
    g_dvm.app_follows = true;
}
bool mg_dvm_class_is_app(const mg_dvm_class *c) { return c && c->dex && c->dex->app; }

static void give_loader(mg_dvm_class *c, void *user)
{
    mg_jvalue v;
    v.j = 0;
    v.l = (mg_jobj *)user;
    /* (A class of a scope of its own keeps its loader's: an isolated split's, a module's.) */
    if (c->dex && c->dex->app && !c->scope && c->mirror) mg_dvm_set_field(c->mirror, "classLoader", v);
}

void mg_dvm_set_app_loader(mg_jobj *loader)
{
    MG_ART_ROUTE_VOID(mg_artvm_set_app_loader(loader));
    g_dvm.app_loader = loader;
    if (g_dvm.libcore) mg_dvm_each_linked(give_loader, loader);
}

bool mg_dvm_start_android(const char *root)
{
#if MG_ARCH_ARM32
    /* Android's own runtime in its place unless the flag dvm says otherwise (docs/ART-PLAN.md): started when first
     * needed (mg_artvm.h). */
    if (mg_artvm_flagged()) return mg_artvm_prepare(root);
#endif
    static const char *const names[] = { "megler-libcore", "core-oj", "core-libart", "conscrypt", "okhttp", "bouncycastle", "apache-xml" };
    const char *paths[MG_COUNT(names)];
    char *made[MG_COUNT(names)], *crypto;
    mg_stat st;
    size_t i;
    int n = 0;
    bool ok;
    if (g_dvm.running) return g_dvm.libcore;
    /*
     * Whether conscrypt's native library is there decides who the security providers are (mg_dvm_art.c, "the security providers"):
     * there, and on a host that runs ARM code, which is where libcore's libraries load. On the PC's own build its providers could
     * not start, and with them none could.
     */
    crypto = mg_sprintf("%s/lib/libjavacrypto.so", root);
    g_dvm.conscrypt = MG_GUEST_CODE && mg_path_stat(crypto, &st, NULL) && !st.is_dir;
    free(crypto);
    for (i = 0; i < MG_COUNT(names); i++) {
        made[i] = mg_sprintf("%s/framework/%s.dex", root, names[i]);
        if (mg_path_stat(made[i], &st, NULL) && !st.is_dir) paths[n++] = made[i];
    }
    g_dvm.android_root = mg_strdup(root);
    ok = n > 0 && mg_dvm_start(paths, n) && g_dvm.libcore;
    if (!ok) mg_err("dvm: Android's boot class path was not found in %s/framework (core-oj.dex and the rest)", root);
    /* libcore's own libraries, where they are and this host can run them. Without them libcore is its bytecode and what mg_dvm_art_host.c stands in with. */
    else g_libcore_natives = mg_dvm_load_libcore_natives(root);
    /* libjavacrypto.so stands on libjavacore.so and libnativehelper.so: without them it would not load when conscrypt asks for it. */
    if (g_dvm.conscrypt && !g_libcore_natives) {
        mg_warn("dvm: conscrypt's native library is in %s/lib, but libcore's did not load: the runtime's own security provider stands in", root);
        g_dvm.conscrypt = false;
    }
    for (i = 0; i < MG_COUNT(names); i++) free(made[i]);
    return ok;
}

bool mg_dvm_start(const char *const *boot, int nboot)
{
    mg_core_set_fault_detail(mg_dvm_fault_frames);
    static const char *const first[] = { "java/lang/Object", "java/lang/Class", "java/lang/String", "java/lang/Throwable" };
    const u16 one = 1;
    char why[300];
    size_t k;
    int i;
    if (g_dvm.running) return true;
    /* The JNI layer first: every class linked from here on is declared there too, and objects carry that class where it looks. */
    mg_jni_init();
    mg_jni_dvm_join(&g_dvm.jni);
    /* Code units, array data and the bits of floats are read from the file as they lie, which is little-endian. So are all the hosts. */
    if (*(const u8 *)&one != 1) {
        mg_err("dvm: this host is big-endian, which the interpreter does not handle");
        return false;
    }
    if (nboot <= 0) {
        if (!mg_dvm_boot_add()) return false;
    } else {
        for (i = 0; i < nboot; i++)
            if (!add_boot_file(boot[i])) mg_warn("dvm: boot class path entry %s was not added", boot[i]);
        /* A boot class path with libcore's own String on it is libcore's: its natives are Android's runtime's, done in mg_dvm_art.c. */
        if (mg_dvm_class_exists("java/lang/StringFactory") && !mg_dvm_art_start()) return false;
    }
    if (!mg_dvm_class_exists("java/lang/Object")) {
        mg_err("dvm: no java.lang.Object on the boot class path");
        return false;
    }
    g_dvm.running = true;
    /* The classes everything else leans on, linked in the order they lean on each other. */
    for (k = 0; k < MG_COUNT(first); k++) {
        if (mg_dvm_find_class(first[k])) continue;
        mg_err("dvm: %s cannot be linked: %s", first[k], mg_dvm_describe_pending(why, sizeof(why)) ? why : "?");
        mg_dvm_clear_pending();
        g_dvm.running = false;
        return false;
    }
    mg_dvm_objects_start();
    if (g_dvm.libcore) mg_dvm_intrinsics_start();
    /*
     * The JIT (mg_dvm_jit.c): on unless the flag no-jit says otherwise; trace-jit says each method compiled. The tests set
     * MEGLER_JIT_THRESHOLD (1: every loop compiled at its first jump back) to run their code compiled, and MEGLER_JIT_TRACE=1.
     */
    {
        const char *t = getenv("MEGLER_JIT_THRESHOLD");
        u32 threshold = t && *t ? (u32)strtoul(t, NULL, 10) : 1000;
        const char *trace = getenv("MEGLER_JIT_TRACE");
        mg_dvm_jit_start(!mg_flag("no-jit") && threshold > 0, threshold, mg_flag("trace-jit") || (trace && *trace == '1'));
    }
    /* From here on allocation collects when enough has been made (mg_dvm_gc.c). */
    mg_dvm_gc_enable(true);
    return true;
}

/*
 * The StringFactory method each String constructor's signature was found to be, kept: every new String(...) looked it up
 * by a name and a signature made anew (perf-1129: ResTable$StringPool.get's new Strings, 5% of TikTok Lite's bytecode).
 * Each written whole before its slot is published; a full table only means the lookup each time.
 */
typedef struct string_factory {
    char sig[80];
    mg_dvm_method *m;
} string_factory;
static string_factory *volatile g_string_factories[16];
static volatile i32 g_nstring_factories;

static mg_dvm_method *string_factory_known(const char *sig)
{
    i32 n = g_nstring_factories, i;
    if (n > (i32)MG_COUNT(g_string_factories)) n = (i32)MG_COUNT(g_string_factories);
    for (i = 0; i < n; i++) {
        string_factory *sf = g_string_factories[i];
        if (sf && !strcmp(sf->sig, sig)) return sf->m;
    }
    return NULL;
}

static void string_factory_keep(const char *sig, mg_dvm_method *m)
{
    string_factory *sf;
    i32 k;
    if (strlen(sig) >= sizeof(sf->sig) || g_nstring_factories >= (i32)MG_COUNT(g_string_factories)) return;
    sf = (string_factory *)mg_alloc(sizeof(*sf));
    mg_strlcpy(sf->sig, sig, sizeof(sf->sig));
    sf->m = m;
    k = mg_atomic_add(&g_nstring_factories, 1) - 1;
    if (k < (i32)MG_COUNT(g_string_factories)) mg_atomic_cas_ptr((void *volatile *)&g_string_factories[k], NULL, sf);
    else free(sf);
}

bool mg_dvm_string_init(const char *sig, const mg_jvalue *args, mg_jobj **out)
{
    const char *factory, *close = strchr(sig, ')');
    mg_dvm_method *m;
    mg_jvalue r;
    char *fsig;
    *out = NULL;
    if (!g_dvm.c_string_factory) return mg_dvm_boot_string_init(sig, args, out);
    if ((m = string_factory_known(sig)) != NULL) {
        if (!mg_dvm_ensure_init(g_dvm.c_string_factory) || !mg_dvm_invoke(m, NULL, args, &r)) return false;
        *out = r.l;
        return true;
    }
    /*
     * libcore's String has no constructors that work: Android's runtime turns each into the method of
     * java.lang.StringFactory with the same parameters, named for what the string is made from.
     */
    if (!strcmp(sig, "()V")) factory = "newEmptyString";
    else if (!strncmp(sig, "([B", 3)) factory = "newStringFromBytes";
    else if (!strncmp(sig, "([C", 3) || !strcmp(sig, "(II[C)V")) factory = "newStringFromChars";
    else if (!strcmp(sig, "([III)V")) factory = "newStringFromCodePoints";
    else if (!strcmp(sig, "(Ljava/lang/String;)V")) factory = "newStringFromString";
    else if (!strcmp(sig, "(Ljava/lang/StringBuffer;)V")) factory = "newStringFromStringBuffer";
    else if (!strcmp(sig, "(Ljava/lang/StringBuilder;)V")) factory = "newStringFromStringBuilder";
    else return mg_dvm_throw("java/lang/NoSuchMethodError", "java/lang/String.<init>%s", sig);
    fsig = mg_sprintf("%.*s)Ljava/lang/String;", (int)(close ? close - sig : 0), sig);
    m = mg_dvm_find_method(g_dvm.c_string_factory, factory, fsig, true);
    free(fsig);
    if (!m) return mg_dvm_throw("java/lang/NoSuchMethodError", "java/lang/StringFactory.%s for String%s", factory, sig);
    string_factory_keep(sig, m);
    if (!mg_dvm_ensure_init(g_dvm.c_string_factory) || !mg_dvm_invoke(m, NULL, args, &r)) return false;
    *out = r.l;
    return true;
}

bool mg_dvm_call_static(const char *cls, const char *name, const char *sig, const mg_jvalue *args, mg_jvalue *ret)
{
    MG_ART_ROUTE(mg_artvm_call_static(cls, name, sig, args, ret));
    mg_dvm_class *c = mg_dvm_find_class(cls);
    mg_dvm_method *m;
    if (!c) return false;
    m = mg_dvm_find_method(c, name, sig, true);
    if (!m) return mg_dvm_throw("java/lang/NoSuchMethodError", "%s.%s%s", cls, name, sig);
    /* The class that declares it, which may be above the one named. */
    if (!mg_dvm_ensure_init(m->cls)) return false;
    return mg_dvm_invoke(m, NULL, args, ret);
}

bool mg_dvm_call_virtual(mg_jobj *self, const char *name, const char *sig, const mg_jvalue *args, mg_jvalue *ret)
{
    MG_ART_ROUTE(mg_artvm_call_virtual(self, name, sig, args, ret));
    mg_dvm_class *c;
    mg_dvm_method *m;
    if (!self || !self->dvm) return mg_dvm_throw("java/lang/NullPointerException", "Attempt to invoke virtual method '%s%s' on a null object reference", name, sig);
    c = mg_dvm_class_of(self);
    m = mg_dvm_find_virtual(c, mg_dvm_intern(name), mg_dvm_intern(sig));
    if (!m) m = mg_dvm_find_method(c, name, sig, false);        /* a private one */
    if (!m) return mg_dvm_throw("java/lang/NoSuchMethodError", "%s.%s%s", c->name, name, sig);
    return mg_dvm_invoke(m, self, args, ret);
}

mg_jobj *mg_dvm_new(const char *cls, const char *ctor_sig, const mg_jvalue *args)
{
    MG_ART_ROUTE(mg_artvm_new(cls, ctor_sig, args));
    mg_dvm_class *c = mg_dvm_find_class(cls);
    mg_dvm_method *ctor;
    mg_jobj *o;
    if (!c || !mg_dvm_ensure_init(c)) return NULL;
    if (c == g_dvm.c_string) return mg_dvm_string_init(ctor_sig, args, &o) ? o : NULL;
    ctor = mg_dvm_find_method(c, "<init>", ctor_sig, false);
    if (!ctor) {
        mg_dvm_throw("java/lang/NoSuchMethodError", "%s.<init>%s", cls, ctor_sig);
        return NULL;
    }
    o = mg_dvm_alloc_object(c);
    if (!o || !mg_dvm_invoke(ctor, o, args, NULL)) return NULL;
    return o;
}

mg_jobj *mg_dvm_class_object(const char *cls)
{
    MG_ART_ROUTE(mg_artvm_class_object(cls));
    mg_dvm_class *c = mg_dvm_find_class(cls);
    return c ? mg_dvm_mirror(c) : NULL;
}

const char *mg_dvm_class_name(const mg_jobj *o) { return !o ? "null" : o->dvm ? mg_dvm_class_of(o)->name : mg_jni_class_name(o); }

bool mg_dvm_instance_of(mg_jobj *o, const char *cls)
{
    MG_ART_ROUTE(mg_artvm_instance_of(o, cls));
    mg_dvm_class *c;
    if (!o || !o->dvm || !mg_dvm_class_exists(cls)) return false;
    c = mg_dvm_find_class(cls);
    if (!c) {
        mg_dvm_clear_pending();
        return false;
    }
    return mg_dvm_is_instance(o, c);
}

static mg_jvalue *static_slot(const char *cls, const char *name)
{
    mg_dvm_class *c = mg_dvm_find_class(cls);
    mg_dvm_field *f = c ? mg_dvm_find_field(c, name, true) : NULL;
    if (!f || !mg_dvm_ensure_init(f->cls)) return NULL;
    return &f->cls->statics[f->slot];
}

bool mg_dvm_get_static(const char *cls, const char *name, mg_jvalue *out)
{
    MG_ART_ROUTE(mg_artvm_get_static(cls, name, out));
    mg_jvalue *slot = static_slot(cls, name);
    if (slot) *out = *slot;
    return slot != NULL;
}

bool mg_dvm_set_static(const char *cls, const char *name, mg_jvalue v)
{
    MG_ART_ROUTE(mg_artvm_set_static(cls, name, v));
    mg_jvalue *slot = static_slot(cls, name);
    if (slot) *slot = v;
    return slot != NULL;
}

static mg_jvalue *instance_slot(mg_jobj *o, const char *name)
{
    mg_dvm_field *f = o && o->dvm ? mg_dvm_find_field(mg_dvm_class_of(o), name, false) : NULL;
    if (!f || f->slot >= mg_dvm_class_of(o)->nslots) return NULL;
    return &mg_dvm_slots(o)[f->slot];
}

bool mg_dvm_get_field(mg_jobj *o, const char *name, mg_jvalue *out)
{
    MG_ART_ROUTE(mg_artvm_get_field(o, name, out));
    mg_jvalue *slot = instance_slot(o, name);
    if (slot) *out = *slot;
    return slot != NULL;
}

bool mg_dvm_set_field(mg_jobj *o, const char *name, mg_jvalue v)
{
    MG_ART_ROUTE(mg_artvm_set_field(o, name, v));
    mg_jvalue *slot = instance_slot(o, name);
    if (slot) *slot = v;
    return slot != NULL;
}
